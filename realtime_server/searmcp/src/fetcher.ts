import crypto from "node:crypto";
import { extractRelevantPassages, type RankedPassage } from "./bm25.js";
import { CoalescingTtlCache } from "./cache.js";
import type { SearMcpConfig } from "./config.js";
import {
  extractDocumentContent,
  type DocumentLink,
  type DocumentOutlineItem,
} from "./extractor.js";
import { parseRetryAfterMs, PerHostRateLimiter } from "./rate-limiter.js";
import { assertSafeUrl, cleanUrl, UnsafeUrlError } from "./url.js";

export type FetchMode = "extract" | "outline" | "raw";

export interface CachedDocument {
  doc_id: string;
  requested_url: string;
  final_url: string;
  redirected: boolean;
  status: number;
  content_type: string;
  title: string;
  published_date: string | null;
  updated_date: string | null;
  fetched_at: string;
  extractor: "readability" | "html-fallback" | "pdf" | "plain" | "json";
  lines: string[];
  raw_lines: string[];
  outline: DocumentOutlineItem[];
  outline_truncated: boolean;
  links: DocumentLink[];
  total_chars: number;
}

export interface FetchRequest {
  url?: string;
  refId?: string;
  docId?: string;
  linkId?: number;
  mode?: FetchMode;
  startLine?: number;
  maxChars?: number;
  focusQuery?: string;
  includeLinks?: boolean;
  bypassCache?: boolean;
}

export interface FetchResponse {
  doc_id: string;
  title: string;
  url: string;
  final_url: string;
  redirected: boolean;
  status: number;
  content_type: string;
  extractor: string;
  published_date: string | null;
  updated_date: string | null;
  fetched_at: string;
  cache_hit: boolean;
  mode: FetchMode;
  total_lines: number;
  total_chars: number;
  returned_chars: number;
  max_chars: number;
  start_line: number | null;
  end_line: number | null;
  truncated: boolean;
  next_start_line: number | null;
  outline: DocumentOutlineItem[];
  content: string;
  passages?: RankedPassage[];
  links?: DocumentLink[];
  links_total: number;
}

export class FetchError extends Error {
  constructor(
    message: string,
    public readonly code: string,
    public readonly retryable: boolean,
    public readonly status?: number,
    public readonly url?: string,
  ) {
    super(message);
    this.name = "FetchError";
  }
}

function makeDocId(finalUrl: string): string {
  const hash = crypto.createHash("sha256").update(finalUrl).digest("hex").slice(0, 8);
  return `d_${hash}`;
}

function detectBotProtection(status: number, headers: Headers, bodyPreview: string): string | null {
  const lower = bodyPreview.toLowerCase();
  const cfMitigated = headers.get("cf-mitigated");
  if (cfMitigated?.toLowerCase() === "challenge") {
    return "Cloudflare bot challenge detected";
  }
  if (status === 403 || status === 503 || status === 429) {
    if (
      lower.includes("just a moment...") ||
      lower.includes("cf-browser-verification") ||
      lower.includes("attention required! | cloudflare") ||
      lower.includes("enable javascript and cookies to continue") ||
      lower.includes("captcha") ||
      lower.includes("verify you are human")
    ) {
      return "Site returned an anti-bot / CAPTCHA challenge page";
    }
  }
  return null;
}

async function readBodyWithLimit(res: Response, maxBytes: number): Promise<Buffer> {
  const contentLength = res.headers.get("content-length");
  if (contentLength) {
    const declared = Number.parseInt(contentLength, 10);
    if (Number.isFinite(declared) && declared > maxBytes) {
      throw new FetchError(
        `Response body (${declared} bytes) exceeds limit (${maxBytes} bytes)`,
        "response_too_large",
        false,
        res.status,
      );
    }
  }

  if (!res.body) {
    return Buffer.alloc(0);
  }

  const reader = res.body.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;

  try {
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      if (value) {
        total += value.byteLength;
        if (total > maxBytes) {
          await reader.cancel();
          throw new FetchError(
            `Response body exceeded maximum allowed size (${maxBytes} bytes)`,
            "response_too_large",
            false,
            res.status,
          );
        }
        chunks.push(value);
      }
    }
  } finally {
    reader.releaseLock();
  }

  return Buffer.concat(chunks);
}

export function formatNumberedLines(
  lines: string[],
  startLine1Based: number,
  maxChars: number,
): { text: string; startLine: number; endLine: number; truncated: boolean; nextStartLine: number | null } {
  if (lines.length === 0) {
    return { text: "", startLine: 1, endLine: 0, truncated: false, nextStartLine: null };
  }

  const start = Math.min(Math.max(1, startLine1Based), lines.length);
  const out: string[] = [];
  let used = 0;
  let end = start - 1;
  let truncated = false;

  for (let i = start - 1; i < lines.length; i++) {
    const lineNo = i + 1;
    const formatted = `L${lineNo}: ${lines[i] ?? ""}`;
    if (out.length > 0 && used + formatted.length + 1 > maxChars) {
      truncated = true;
      break;
    }
    if (out.length === 0 && formatted.length > maxChars) {
      out.push(`${formatted.slice(0, Math.max(40, maxChars - 1))}…`);
      end = lineNo;
      truncated = lineNo < lines.length || formatted.length > maxChars;
      break;
    }
    out.push(formatted);
    used += formatted.length + 1;
    end = lineNo;
  }

  if (end < lines.length) {
    truncated = true;
  }

  return {
    text: out.join("\n"),
    startLine: start,
    endLine: Math.max(start, end),
    truncated,
    nextStartLine: truncated && end < lines.length ? end + 1 : null,
  };
}

export class WebFetcher {
  private readonly urlCache: CoalescingTtlCache<CachedDocument>;
  private readonly docById = new Map<string, CachedDocument>();
  private readonly limiter: PerHostRateLimiter;

  constructor(
    private readonly config: SearMcpConfig,
    private readonly resolveRef: (refId: string) => string | undefined,
  ) {
    this.urlCache = new CoalescingTtlCache(config.docCacheTtlMs, config.maxCacheEntries);
    this.limiter = new PerHostRateLimiter(
      config.fetchPerHostMinIntervalMs,
      config.fetchPerHostMaxConcurrency,
      config.fetchGlobalMaxConcurrency,
    );
  }

  getCachedByDocId(docId: string): CachedDocument | undefined {
    const doc = this.docById.get(docId);
    if (!doc) return undefined;
    // Verify it is still live in TTL cache
    const live = this.urlCache.get(doc.requested_url) ?? this.urlCache.get(doc.final_url);
    if (!live) {
      this.docById.delete(docId);
      return undefined;
    }
    return live.value;
  }

  async resolveAndLoadDocument(input: {
    url?: string;
    refId?: string;
    docId?: string;
    linkId?: number;
    bypassCache?: boolean;
  }): Promise<{ doc: CachedDocument; cacheHit: boolean }> {
    // Case 1: Scrolling / inspecting an already cached doc_id (without link_id)
    if (input.docId && input.linkId === undefined) {
      const existing = this.getCachedByDocId(input.docId);
      if (!existing) {
        throw new FetchError(
          `Document "${input.docId}" was not found in cache (may have expired). Pass its URL to re-fetch.`,
          "doc_not_found",
          false,
        );
      }
      if (!input.bypassCache) {
        return { doc: existing, cacheHit: true };
      }
      return this.loadUrl(existing.final_url, true);
    }

    // Case 2: Following a numbered link_id inside a cached doc_id (GPT `click`)
    if (input.docId && input.linkId !== undefined) {
      const existing = this.getCachedByDocId(input.docId);
      if (!existing) {
        throw new FetchError(
          `Document "${input.docId}" was not found in cache. Re-fetch the source page first.`,
          "doc_not_found",
          false,
        );
      }
      const link = existing.links.find((l) => l.id === input.linkId);
      if (!link) {
        throw new FetchError(
          `Link [${input.linkId}] does not exist in "${input.docId}" (available: 1..${existing.links.length}).`,
          "link_not_found",
          false,
        );
      }
      return this.loadUrl(link.url, Boolean(input.bypassCache));
    }

    // Case 3: Search result ref_id (e.g. `r1`)
    if (input.refId) {
      const targetUrl = this.resolveRef(input.refId);
      if (!targetUrl) {
        throw new FetchError(
          `Reference "${input.refId}" not found. Run web_search again or pass the full URL.`,
          "ref_not_found",
          false,
        );
      }
      return this.loadUrl(targetUrl, Boolean(input.bypassCache));
    }

    // Case 4: Direct URL
    if (input.url) {
      return this.loadUrl(input.url, Boolean(input.bypassCache));
    }

    throw new FetchError(
      "Provide one of `url`, `ref_id`, or `doc_id`.",
      "invalid_input",
      false,
    );
  }

  async loadUrl(
    rawUrl: string,
    bypassCache = false,
  ): Promise<{ doc: CachedDocument; cacheHit: boolean }> {
    const normalized = cleanUrl(rawUrl.trim());
    // Validate SSRF before checking cache
    try {
      await assertSafeUrl(normalized, { allowPrivateNetwork: this.config.allowPrivateNetwork });
    } catch (err) {
      if (err instanceof UnsafeUrlError) {
        throw new FetchError(err.message, err.code, false, undefined, normalized);
      }
      throw err;
    }

    const { value, cacheHit } = await this.urlCache.getOrLoad(
      normalized,
      () => this.downloadAndExtract(normalized),
      { bypassCache },
    );

    this.docById.set(value.doc_id, value);
    if (value.final_url !== normalized) {
      this.urlCache.set(value.final_url, value);
    }

    return { doc: value, cacheHit };
  }

  async fetch(req: FetchRequest): Promise<FetchResponse> {
    const mode: FetchMode = req.mode ?? "extract";
    const maxChars = Math.min(Math.max(req.maxChars ?? 6_000, 400), 25_000);
    const startLine = Math.max(1, req.startLine ?? 1);

    const { doc, cacheHit } = await this.resolveAndLoadDocument({
      url: req.url,
      refId: req.refId,
      docId: req.docId,
      linkId: req.linkId,
      bypassCache: req.bypassCache,
    });

    const activeLines = mode === "raw" ? doc.raw_lines : doc.lines;
    const linksToReturn = req.includeLinks ? doc.links.slice(0, 50) : undefined;

    // Outline-only mode: ultra-compact TOC + metadata (no misleading line-viewport truncation)
    if (mode === "outline") {
      const outlineLines =
        doc.outline.length > 0
          ? doc.outline.map((h) => `L${h.line}: ${"#".repeat(h.level)} ${h.text}`).join("\n")
          : "(No headings detected; use mode='extract' or web_find to inspect text)";
      return {
        doc_id: doc.doc_id,
        title: doc.title,
        url: doc.requested_url,
        final_url: doc.final_url,
        redirected: doc.redirected,
        status: doc.status,
        content_type: doc.content_type,
        extractor: doc.extractor,
        published_date: doc.published_date,
        updated_date: doc.updated_date,
        fetched_at: doc.fetched_at,
        cache_hit: cacheHit,
        mode,
        total_lines: activeLines.length,
        total_chars: doc.total_chars,
        returned_chars: outlineLines.length,
        max_chars: maxChars,
        start_line: null,
        end_line: null,
        truncated: doc.outline_truncated,
        next_start_line: null,
        outline: doc.outline,
        content: outlineLines,
        links: linksToReturn ?? doc.links.slice(0, 20),
        links_total: doc.links.length,
      };
    }

    // Focused BM25 extraction mode (extracts exact relevant passages within strict max_chars)
    if (req.focusQuery && req.focusQuery.trim().length > 0) {
      // On small documents that fit completely within maxChars, return the clean full document directly
      // rather than chopping a tiny page into fragments.
      const fullSlice = formatNumberedLines(activeLines, 1, maxChars);
      if (!fullSlice.truncated && doc.total_chars <= 3_000) {
        return {
          doc_id: doc.doc_id,
          title: doc.title,
          url: doc.requested_url,
          final_url: doc.final_url,
          redirected: doc.redirected,
          status: doc.status,
          content_type: doc.content_type,
          extractor: doc.extractor,
          published_date: doc.published_date,
          updated_date: doc.updated_date,
          fetched_at: doc.fetched_at,
          cache_hit: cacheHit,
          mode,
          total_lines: activeLines.length,
          total_chars: doc.total_chars,
          returned_chars: fullSlice.text.length,
          max_chars: maxChars,
          start_line: fullSlice.startLine,
          end_line: fullSlice.endLine,
          truncated: false,
          next_start_line: null,
          outline: doc.outline.slice(0, 25),
          content: fullSlice.text,
          links: linksToReturn,
          links_total: doc.links.length,
        };
      }

      const { passages, formatted, truncated } = extractRelevantPassages(
        activeLines,
        req.focusQuery,
        maxChars,
        6,
      );
      const content = formatted || "(No passages matched focus_query)";

      return {
        doc_id: doc.doc_id,
        title: doc.title,
        url: doc.requested_url,
        final_url: doc.final_url,
        redirected: doc.redirected,
        status: doc.status,
        content_type: doc.content_type,
        extractor: doc.extractor,
        published_date: doc.published_date,
        updated_date: doc.updated_date,
        fetched_at: doc.fetched_at,
        cache_hit: cacheHit,
        mode,
        total_lines: activeLines.length,
        total_chars: doc.total_chars,
        returned_chars: content.length,
        max_chars: maxChars,
        start_line: passages[0]?.start_line ?? null,
        end_line: passages[passages.length - 1]?.end_line ?? null,
        truncated,
        next_start_line: null,
        outline: doc.outline.slice(0, 25),
        content,
        passages,
        links: linksToReturn,
        links_total: doc.links.length,
      };
    }

    // Standard bounded line-numbered viewport
    const slice = formatNumberedLines(activeLines, startLine, maxChars);

    return {
      doc_id: doc.doc_id,
      title: doc.title,
      url: doc.requested_url,
      final_url: doc.final_url,
      redirected: doc.redirected,
      status: doc.status,
      content_type: doc.content_type,
      extractor: doc.extractor,
      published_date: doc.published_date,
      updated_date: doc.updated_date,
      fetched_at: doc.fetched_at,
      cache_hit: cacheHit,
      mode,
      total_lines: activeLines.length,
      total_chars: doc.total_chars,
      returned_chars: slice.text.length,
      max_chars: maxChars,
      start_line: slice.startLine,
      end_line: slice.endLine,
      truncated: slice.truncated,
      next_start_line: slice.nextStartLine,
      outline: startLine === 1 ? doc.outline.slice(0, 25) : [],
      content: slice.text,
      links: linksToReturn,
      links_total: doc.links.length,
    };
  }

  private async downloadAndExtract(requestedUrl: string): Promise<CachedDocument> {
    let currentUrl = requestedUrl;
    let redirects = 0;

    while (true) {
      const parsed = await assertSafeUrl(currentUrl, {
        allowPrivateNetwork: this.config.allowPrivateNetwork,
      });

      const response = await this.limiter.schedule(parsed.hostname, async () => {
        const controller = new AbortController();
        const timer = setTimeout(() => controller.abort(), this.config.fetchTimeoutMs);
        try {
          return await fetch(currentUrl, {
            method: "GET",
            redirect: "manual",
            headers: {
              "User-Agent": this.config.userAgent,
              Accept:
                "text/markdown, text/html;q=0.95, application/xhtml+xml;q=0.9, application/pdf;q=0.85, text/plain;q=0.8, application/json;q=0.8, */*;q=0.1",
              "Accept-Language": "en-US,en;q=0.9,de;q=0.8",
            },
            signal: controller.signal,
          });
        } catch (err) {
          if (err instanceof Error && err.name === "AbortError") {
            throw new FetchError(
              `Timed out fetching ${currentUrl} after ${this.config.fetchTimeoutMs}ms`,
              "timeout",
              true,
              undefined,
              currentUrl,
            );
          }
          throw new FetchError(
            `Network error fetching ${currentUrl}: ${err instanceof Error ? err.message : String(err)}`,
            "network_error",
            true,
            undefined,
            currentUrl,
          );
        } finally {
          clearTimeout(timer);
        }
      });

      // Handle redirects manually so EVERY hop is SSRF-validated
      if (response.status >= 300 && response.status < 400) {
        const location = response.headers.get("location");
        if (!location) {
          throw new FetchError(
            `HTTP ${response.status} redirect without Location header`,
            "invalid_redirect",
            false,
            response.status,
            currentUrl,
          );
        }
        redirects += 1;
        if (redirects > this.config.maxRedirects) {
          throw new FetchError(
            `Too many redirects (>${this.config.maxRedirects}) for ${requestedUrl}`,
            "too_many_redirects",
            false,
            response.status,
            currentUrl,
          );
        }
        // Drain body if any to free socket
        await response.body?.cancel().catch(() => {});
        currentUrl = new URL(location, currentUrl).toString();
        continue;
      }

      if (response.status === 429) {
        const retryMs = parseRetryAfterMs(response.headers.get("retry-after")) ?? 10_000;
        this.limiter.backoffHost(parsed.hostname, retryMs);
        await response.body?.cancel().catch(() => {});
        throw new FetchError(
          `Remote host ${parsed.hostname} returned HTTP 429 (rate limited). Backed off for ${Math.round(retryMs / 1000)}s; choose another source.`,
          "rate_limited",
          false,
          429,
          currentUrl,
        );
      }

      const contentType = response.headers.get("content-type") || "application/octet-stream";
      const buffer = await readBodyWithLimit(response, this.config.maxFetchBytes);
      const preview = buffer.subarray(0, 4096).toString("utf-8");

      const botReason = detectBotProtection(response.status, response.headers, preview);
      if (botReason) {
        throw new FetchError(
          `${botReason} on ${parsed.hostname} (HTTP ${response.status}). Do not retry this site; use another source.`,
          "bot_protection",
          false,
          response.status,
          currentUrl,
        );
      }

      if (response.status === 401 || response.status === 403) {
        throw new FetchError(
          `Access denied (HTTP ${response.status}) for ${currentUrl}. The page may require authentication or block automated requests.`,
          `http_${response.status}`,
          false,
          response.status,
          currentUrl,
        );
      }

      if (response.status >= 400) {
        throw new FetchError(
          `HTTP ${response.status} fetching ${currentUrl}`,
          `http_${response.status}`,
          response.status >= 500,
          response.status,
          currentUrl,
        );
      }

      const mime = contentType.split(";")[0]?.trim().toLowerCase() || "";
      const isSupportedBinary = mime === "application/pdf" || currentUrl.toLowerCase().endsWith(".pdf");
      const isSupportedText =
        mime.startsWith("text/") ||
        mime.includes("json") ||
        mime.includes("xml") ||
        mime.includes("javascript") ||
        mime === "";

      if (!isSupportedText && !isSupportedBinary) {
        throw new FetchError(
          `Unsupported binary content type "${mime}" at ${currentUrl} (supported: HTML, Markdown, plain text, JSON, PDF).`,
          "unsupported_content_type",
          false,
          response.status,
          currentUrl,
        );
      }

      const extracted = await extractDocumentContent(buffer, contentType, currentUrl);
      const finalUrl = cleanUrl(currentUrl);

      return {
        doc_id: makeDocId(finalUrl),
        requested_url: requestedUrl,
        final_url: finalUrl,
        redirected: finalUrl !== requestedUrl,
        status: response.status,
        content_type: mime || contentType,
        title: extracted.title,
        published_date: extracted.published_date,
        updated_date: extracted.updated_date,
        fetched_at: new Date().toISOString(),
        extractor: extracted.extractor,
        lines: extracted.lines,
        raw_lines: extracted.raw_lines,
        outline: extracted.outline,
        outline_truncated: extracted.outline_truncated,
        links: extracted.links,
        total_chars: extracted.total_chars,
      };
    }
  }
}
