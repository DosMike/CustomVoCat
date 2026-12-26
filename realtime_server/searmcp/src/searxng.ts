import { CoalescingTtlCache } from "./cache.js";
import type { SearMcpConfig } from "./config.js";
import { PoliteLimiter } from "./rate-limiter.js";
import {
  canonicalDedupeKey,
  cleanUrl,
  extractDomain,
  matchesDomainFilters,
  normalizeDomainRule,
} from "./url.js";

export type TimeRange = "day" | "week" | "month" | "year";
export type SafeSearchLevel = "off" | "moderate" | "strict";

export interface SearchParams {
  query: string;
  limit?: number;
  page?: number;
  categories?: string[];
  engines?: string[];
  language?: string;
  timeRange?: TimeRange;
  safesearch?: SafeSearchLevel;
  includeDomains?: string[];
  excludeDomains?: string[];
  snippetChars?: number;
  bypassCache?: boolean;
}

export interface SearchResultItem {
  ref_id: string;
  rank: number;
  title: string;
  url: string;
  domain: string;
  snippet: string;
  published_date: string | null;
  engines: string[];
  category: string;
  score: number;
}

export interface SearchResponse {
  query: string;
  effective_query: string;
  page: number;
  returned_count: number;
  deduplicated_count: number;
  has_more: boolean;
  cache_hit: boolean;
  fetched_at: string;
  warnings: string[];
  results: SearchResultItem[];
}

interface RawSearxngResult {
  url?: string;
  title?: string;
  content?: string;
  publishedDate?: string | null;
  pubdate?: string | null;
  engine?: string;
  engines?: string[];
  category?: string;
  score?: number;
}

interface RawSearxngPayload {
  query?: string;
  number_of_results?: number;
  results?: RawSearxngResult[];
  unresponsive_engines?: Array<[string, string] | string>;
  suggestions?: string[];
}

export class SearxngError extends Error {
  constructor(
    message: string,
    public readonly code: string,
    public readonly retryable: boolean,
    public readonly status?: number,
  ) {
    super(message);
    this.name = "SearxngError";
  }
}

/**
 * Improves junk titles like "> ## Documentation Index" or bare domain names
 * (a weakness observed in Claude's WebSearch reference).
 */
export function sanitizeTitle(rawTitle: string | undefined, url: string): string {
  const cleaned = (rawTitle || "")
    .replace(/\s+/g, " ")
    .replace(/^[>#*\-\s]+/, "")
    .trim();

  const domain = extractDomain(url);
  const looksLikeBareDomain =
    cleaned.length > 0 &&
    (cleaned.toLowerCase() === domain || cleaned.toLowerCase() === `www.${domain}`);

  const looksLikeJunkMarkdown =
    cleaned.length === 0 ||
    /^documentation index$/i.test(cleaned) ||
    /^index$/i.test(cleaned) ||
    looksLikeBareDomain;

  if (!looksLikeJunkMarkdown) {
    return cleaned.length > 160 ? `${cleaned.slice(0, 157)}...` : cleaned;
  }

  // Fallback: derive readable title from URL path + domain
  try {
    const parsed = new URL(url);
    const segments = parsed.pathname
      .split("/")
      .filter(Boolean)
      .map((s) => decodeURIComponent(s).replace(/\.(html?|md|php|aspx?)$/i, "").replace(/[-_]+/g, " "))
      .filter(Boolean);

    if (segments.length > 0) {
      const tail = segments.slice(-2).join(" / ");
      return `${tail} (${domain})`;
    }
  } catch {
    // ignore
  }

  return cleaned || domain || url;
}

export function cleanSnippet(rawSnippet: string | undefined, maxChars: number): string {
  const normalized = (rawSnippet || "")
    .replace(/<[^>]+>/g, " ")
    .replace(/\s+/g, " ")
    .trim();
  if (!normalized) return "";
  if (normalized.length <= maxChars) return normalized;
  const cut = normalized.slice(0, Math.max(20, maxChars - 1));
  const lastSpace = cut.lastIndexOf(" ");
  return `${(lastSpace > maxChars * 0.6 ? cut.slice(0, lastSpace) : cut).trim()}…`;
}

function normalizeDate(raw: string | null | undefined): string | null {
  if (!raw || typeof raw !== "string") return null;
  const trimmed = raw.trim();
  if (!trimmed) return null;
  const parsed = Date.parse(trimmed);
  if (Number.isFinite(parsed)) {
    return new Date(parsed).toISOString().slice(0, 10);
  }
  return trimmed.slice(0, 32);
}

function buildEffectiveQuery(
  query: string,
  includeDomains?: string[],
  excludeDomains?: string[],
): string {
  const parts = [query.trim()];
  const hasSiteOperator = /\bsite:/i.test(query);

  if (!hasSiteOperator && includeDomains && includeDomains.length > 0) {
    const clean = includeDomains.map(normalizeDomainRule).filter(Boolean).slice(0, 5);
    if (clean.length === 1) {
      parts.push(`site:${clean[0]}`);
    } else if (clean.length > 1) {
      parts.push(`(${clean.map((d) => `site:${d}`).join(" OR ")})`);
    }
  }

  if (excludeDomains && excludeDomains.length > 0) {
    const clean = excludeDomains.map(normalizeDomainRule).filter(Boolean).slice(0, 5);
    for (const d of clean) {
      parts.push(`-site:${d}`);
    }
  }

  return parts.join(" ");
}

function safeSearchToCode(level?: SafeSearchLevel): string {
  if (level === "strict") return "2";
  if (level === "moderate") return "1";
  return "0";
}

export class SearxngClient {
  private readonly cache: CoalescingTtlCache<{
    payload: RawSearxngPayload;
    effectiveQuery: string;
    fetchedAt: string;
  }>;
  private readonly limiter: PoliteLimiter;

  constructor(
    private readonly config: SearMcpConfig,
    private readonly registerRef: (url: string) => string,
  ) {
    this.cache = new CoalescingTtlCache(config.searchCacheTtlMs, config.maxCacheEntries);
    this.limiter = new PoliteLimiter(config.searxngMinIntervalMs, config.searxngMaxConcurrency);
  }

  async search(params: SearchParams): Promise<SearchResponse> {
    const query = params.query.trim();
    if (query.length < 2) {
      throw new SearxngError("Query must be at least 2 characters", "invalid_query", false);
    }

    const limit = Math.min(Math.max(params.limit ?? 8, 1), 20);
    const page = Math.max(params.page ?? 1, 1);
    const snippetChars = Math.min(Math.max(params.snippetChars ?? 240, 60), 600);
    const effectiveQuery = buildEffectiveQuery(
      query,
      params.includeDomains,
      params.excludeDomains,
    );

    const searchParams = new URLSearchParams({
      q: effectiveQuery,
      format: "json",
      pageno: String(page),
      safesearch: safeSearchToCode(params.safesearch),
    });

    if (params.categories && params.categories.length > 0) {
      searchParams.set("categories", params.categories.join(","));
    }
    if (params.engines && params.engines.length > 0) {
      searchParams.set("engines", params.engines.join(","));
    }
    if (params.language && params.language.trim() !== "") {
      searchParams.set("language", params.language.trim());
    }
    if (params.timeRange) {
      searchParams.set("time_range", params.timeRange);
    }

    const cacheKey = searchParams.toString();

    const { value, cacheHit } = await this.cache.getOrLoad(
      cacheKey,
      async () => {
        const payload = await this.limiter.schedule(() => this.fetchJson(searchParams));
        return {
          payload,
          effectiveQuery,
          fetchedAt: new Date().toISOString(),
        };
      },
      { bypassCache: params.bypassCache },
    );

    const rawResults = value.payload.results ?? [];
    const merged = new Map<
      string,
      {
        title: string;
        url: string;
        domain: string;
        snippet: string;
        published_date: string | null;
        engines: Set<string>;
        category: string;
        score: number;
        isMarkdownMirror: boolean;
      }
    >();

    let deduplicatedCount = 0;

    for (const raw of rawResults) {
      if (!raw.url) continue;
      const cleaned = cleanUrl(raw.url);

      if (!matchesDomainFilters(cleaned, params.includeDomains, params.excludeDomains)) {
        continue;
      }

      const key = canonicalDedupeKey(cleaned);
      const isMdMirror = cleaned.toLowerCase().endsWith(".md");
      const title = sanitizeTitle(raw.title, cleaned);
      const snippet = cleanSnippet(raw.content, snippetChars);
      const date = normalizeDate(raw.publishedDate ?? raw.pubdate);
      const engines = new Set<string>(
        Array.isArray(raw.engines) && raw.engines.length > 0
          ? raw.engines
          : raw.engine
            ? [raw.engine]
            : [],
      );
      const score = typeof raw.score === "number" && Number.isFinite(raw.score) ? raw.score : 0;

      const existing = merged.get(key);
      if (existing) {
        deduplicatedCount += 1;
        for (const e of engines) existing.engines.add(e);
        existing.score = Math.max(existing.score, score);
        // Prefer canonical HTML page over `.md` mirror when both exist
        if (existing.isMarkdownMirror && !isMdMirror) {
          existing.url = cleaned;
          existing.title = title;
          existing.isMarkdownMirror = false;
        } else if (title.length > existing.title.length && !existing.title.includes(" / ")) {
          existing.title = title;
        }
        if (snippet.length > existing.snippet.length) {
          existing.snippet = snippet;
        }
        if (!existing.published_date && date) {
          existing.published_date = date;
        }
        continue;
      }

      merged.set(key, {
        title,
        url: cleaned,
        domain: extractDomain(cleaned),
        snippet,
        published_date: date,
        engines,
        category: raw.category || "general",
        score,
        isMarkdownMirror: isMdMirror,
      });
    }

    const wantsDraft = /\bdraft\b/i.test(query);
    const rankingBonus = (url: string): number => {
      if (wantsDraft) return 0;
      try {
        const p = new URL(url).pathname.toLowerCase();
        if (/\/(latest|stable)(\/|$)/.test(p)) return 0.35;
        if (/\/draft(\/|$)/.test(p)) return -0.35;
      } catch {
        // ignore
      }
      return 0;
    };

    const sorted = Array.from(merged.values()).sort((a, b) => {
      const scoreA = a.score + rankingBonus(a.url);
      const scoreB = b.score + rankingBonus(b.url);
      if (scoreB !== scoreA) return scoreB - scoreA;
      return b.engines.size - a.engines.size;
    });

    const sliced = sorted.slice(0, limit);
    const results: SearchResultItem[] = sliced.map((item, idx) => ({
      ref_id: this.registerRef(item.url),
      rank: idx + 1,
      title: item.title,
      url: item.url,
      domain: item.domain,
      snippet: item.snippet,
      published_date: item.published_date,
      engines: Array.from(item.engines).sort(),
      category: item.category,
      score: Math.round(item.score * 100) / 100,
    }));

    const warnings: string[] = [];
    const unresponsive = value.payload.unresponsive_engines;
    if (Array.isArray(unresponsive) && unresponsive.length > 0) {
      const names = unresponsive
        .slice(0, 5)
        .map((e) => (Array.isArray(e) ? `${e[0]} (${e[1]})` : String(e)));
      warnings.push(`Unresponsive engines: ${names.join(", ")}`);
    }

    return {
      query,
      effective_query: value.effectiveQuery,
      page,
      returned_count: results.length,
      deduplicated_count: deduplicatedCount,
      has_more: sorted.length > limit || rawResults.length >= 10,
      cache_hit: cacheHit,
      fetched_at: value.fetchedAt,
      warnings,
      results,
    };
  }

  async checkHealth(): Promise<{ ok: boolean; status?: number; error?: string }> {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 3_000);
    try {
      const res = await fetch(`${this.config.searxngUrl}/healthz`, {
        method: "GET",
        signal: controller.signal,
      });
      if (res.ok) return { ok: true, status: res.status };
      // Fallback to root if /healthz is disabled
      const root = await fetch(`${this.config.searxngUrl}/`, {
        method: "HEAD",
        signal: controller.signal,
      });
      return { ok: root.ok, status: root.status };
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : String(err) };
    } finally {
      clearTimeout(timer);
    }
  }

  private async fetchJson(searchParams: URLSearchParams): Promise<RawSearxngPayload> {
    const url = `${this.config.searxngUrl}/search?${searchParams.toString()}`;
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), this.config.searchTimeoutMs);

    try {
      const res = await fetch(url, {
        method: "GET",
        headers: {
          Accept: "application/json",
          "User-Agent": this.config.userAgent,
        },
        signal: controller.signal,
      });

      if (res.status === 429) {
        this.limiter.backoff(5_000);
        throw new SearxngError(
          "SearXNG returned HTTP 429 (rate limited). Please wait before retrying.",
          "rate_limited",
          true,
          429,
        );
      }

      if (res.status === 403) {
        throw new SearxngError(
          "SearXNG returned HTTP 403. Ensure `formats: [html, json]` is enabled in searxng/settings.yml.",
          "searxng_forbidden",
          false,
          403,
        );
      }

      if (!res.ok) {
        throw new SearxngError(
          `SearXNG request failed with HTTP ${res.status}`,
          "searxng_http_error",
          res.status >= 500,
          res.status,
        );
      }

      return (await res.json()) as RawSearxngPayload;
    } catch (err) {
      if (err instanceof SearxngError) throw err;
      if (err instanceof Error && err.name === "AbortError") {
        throw new SearxngError(
          `SearXNG request timed out after ${this.config.searchTimeoutMs}ms`,
          "timeout",
          true,
        );
      }
      throw new SearxngError(
        `Failed to reach SearXNG at ${this.config.searxngUrl}: ${err instanceof Error ? err.message : String(err)}`,
        "searxng_unreachable",
        true,
      );
    } finally {
      clearTimeout(timer);
    }
  }
}
