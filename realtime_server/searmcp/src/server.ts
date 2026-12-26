import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { z } from "zod";
import { FetchError, type FetchResponse } from "./fetcher.js";
import type { FindResponse } from "./finder.js";
import type { ResearchResponse } from "./research.js";
import { SearxngError, type SearchResponse } from "./searxng.js";
import type { SearchService } from "./service.js";

const READ_ONLY_ANNOTATIONS = {
  readOnlyHint: true,
  destructiveHint: false,
  idempotentHint: true,
  openWorldHint: true,
} as const;

const outlineItemSchema = z.object({
  level: z.number(),
  text: z.string(),
  line: z.number(),
});

const passageSchema = z.object({
  start_line: z.number(),
  end_line: z.number(),
  heading: z.string().nullable(),
  score: z.number(),
  text: z.string(),
});

const linkSchema = z.object({
  id: z.number(),
  text: z.string(),
  url: z.string(),
});

function formatErrorResult(err: unknown) {
  if (err instanceof SearxngError || err instanceof FetchError) {
    return {
      isError: true as const,
      content: [
        {
          type: "text" as const,
          text: `Error [${err.code}] (retryable=${err.retryable}): ${err.message}`,
        },
      ],
    };
  }
  const msg = err instanceof Error ? err.message : String(err);
  return {
    isError: true as const,
    content: [{ type: "text" as const, text: `Error [internal_error] (retryable=false): ${msg}` }],
  };
}

function detectUrlVersionHint(url: string): string | null {
  try {
    const p = new URL(url).pathname.toLowerCase();
    if (/\/draft(\/|$)/.test(p)) return "draft";
    const dated = p.match(/\/(20\d{2}-\d{2}-\d{2})(\/|$)/);
    if (dated) return `spec:${dated[1]}`;
  } catch {
    // ignore
  }
  return null;
}

function formatSearchText(res: SearchResponse): string {
  const header = [
    `Search: "${res.query}" (page ${res.page}, ${res.returned_count} results${res.deduplicated_count ? `, ${res.deduplicated_count} deduped` : ""}${res.cache_hit ? ", cached" : ""})`,
  ];
  if (res.warnings.length > 0) {
    header.push(`Warnings: ${res.warnings.join("; ")}`);
  }

  if (res.results.length === 0) {
    header.push("No results found. Try broader keywords or removing domain/time filters.");
    return header.join("\n");
  }

  const items = res.results.map((r) => {
    const metaParts = [r.ref_id, r.domain];
    const verHint = detectUrlVersionHint(r.url);
    if (verHint) metaParts.push(verHint);
    if (r.published_date) metaParts.push(r.published_date);
    if (r.engines.length > 0) metaParts.push(r.engines.join("+"));
    const snippetLine = r.snippet ? `\n   ${r.snippet}` : "";
    return `${r.rank}. [${metaParts.join(" | ")}] ${r.title}\n   ${r.url}${snippetLine}`;
  });

  const footer = res.has_more
    ? `\nNext: web_fetch(ref_id="r1") to read a page, or page=${res.page + 1}.`
    : `\nNext: web_fetch(ref_id="r1") to read a page.`;

  return `${header.join("\n")}\n\n${items.join("\n\n")}${footer}`;
}

function formatFetchText(res: FetchResponse): string {
  const lines: string[] = [];
  const meta = [
    `doc_id=${res.doc_id}`,
    `status=${res.status}`,
    res.content_type,
    res.extractor,
    `lines=${res.total_lines}`,
    `content=${res.returned_chars}/${res.max_chars} chars (doc=${res.total_chars})`,
  ];
  if (res.published_date) meta.push(`published=${res.published_date}`);
  if (res.updated_date) meta.push(`updated=${res.updated_date}`);
  if (res.cache_hit) meta.push("cached");
  if (res.mode === "outline") meta.push("mode=outline");
  else if (res.truncated) meta.push("truncated");

  lines.push(`# ${res.title}`);
  lines.push(`URL: ${res.final_url}${res.redirected ? ` (redirected from ${res.url})` : ""}`);
  lines.push(`Meta: ${meta.join(" | ")}`);

  if (res.mode !== "outline" && res.outline.length > 0) {
    const toc = res.outline
      .slice(0, 12)
      .map((h) => `L${h.line}:${h.text}`)
      .join(" ; ");
    lines.push(`Outline: ${toc}${res.outline.length > 12 ? " …" : ""}`);
  }

  lines.push("");
  lines.push(res.content);

  if (res.links && res.links.length > 0) {
    lines.push("");
    lines.push(
      `Links (${res.links.length}/${res.links_total}):\n` +
        res.links.map((l) => `[${l.id}] ${l.text} -> ${l.url}`).join("\n"),
    );
  }

  const hints: string[] = [];
  if (res.mode === "outline" && res.total_lines > 0) {
    if (res.total_chars <= 3_000) {
      hints.push(
        `Small page (${res.total_chars} chars) — read full page directly: web_fetch(doc_id="${res.doc_id}", start_line=1)`,
      );
    } else {
      hints.push(`Read section: web_fetch(doc_id="${res.doc_id}", start_line=1) or focus_query="..."`);
    }
  } else if (res.next_start_line !== null) {
    hints.push(`Continue: web_fetch(doc_id="${res.doc_id}", start_line=${res.next_start_line})`);
  }
  if (res.total_lines > 40) {
    hints.push(`Search page: web_find(doc_id="${res.doc_id}", pattern="...")`);
  }
  if (res.links_total > 0 && !res.links) {
    hints.push(`Follow [N]: web_fetch(doc_id="${res.doc_id}", link_id=N)`);
  }
  if (hints.length > 0) {
    lines.push("");
    lines.push(`Next: ${hints.join(" | ")}`);
  }

  return lines.join("\n");
}

function formatFindText(res: FindResponse): string {
  const header = `Find "${res.pattern}" in ${res.title} (${res.doc_id}, ${res.final_url}) — ${res.total_matches} total hits, showing ${res.returned_matches}${res.cache_hit ? " (cached)" : ""}`;
  if (res.matches.length === 0) {
    return `${header}\nNo matches found across ${res.total_lines} lines.`;
  }
  const body = res.matches
    .map((m, idx) => {
      const clipNote = m.line_truncated ? " [line windowed with …]" : "";
      return `Match ${idx + 1} (L${m.start_line}-L${m.end_line}${clipNote}):\n${m.excerpt}`;
    })
    .join("\n\n");
  const note = res.any_line_truncated
    ? `\n\nNote: Long lines were windowed around the match (marked with …). Use web_fetch(doc_id="${res.doc_id}", start_line=N) or higher max_line_chars to read full lines.`
    : "";
  return `${header}\n\n${body}${note}`;
}

function formatResearchText(res: ResearchResponse): string {
  const lines: string[] = [
    `Research: "${res.query}" (focus: "${res.focus_query}", ${res.sources.length} sources, ${res.total_chars_returned} content chars${res.search_cache_hit ? ", search cached" : ""})`,
  ];
  if (res.warnings.length > 0) {
    lines.push(`Warnings: ${res.warnings.join("; ")}`);
  }

  if (res.sources.length === 0) {
    lines.push("No readable sources could be extracted.");
  }

  for (const src of res.sources) {
    const meta = [src.doc_id, src.domain];
    const verHint = detectUrlVersionHint(src.url);
    if (verHint) meta.push(verHint);
    if (src.published_date) meta.push(`published=${src.published_date}`);
    if (src.updated_date) meta.push(`updated=${src.updated_date}`);
    if (src.cache_hit) meta.push("cached");
    lines.push("");
    lines.push(`## [${src.rank}] ${src.title}`);
    lines.push(`Source: ${src.url} (${meta.join(" | ")}, ${src.total_lines} lines)`);
    for (const p of src.passages) {
      const heading = p.heading ? ` — ${p.heading}` : "";
      lines.push(`[L${p.start_line}-L${p.end_line}${heading}]`);
      lines.push(p.text);
    }
  }

  if (res.skipped.length > 0) {
    lines.push("");
    lines.push(
      `Skipped (${res.skipped.length}): ` +
        res.skipped.map((s) => `${s.domain} (${s.reason})`).join("; "),
    );
  }

  return lines.join("\n");
}

export function createSearMcpServer(service: SearchService): McpServer {
  const structured = service.config.structuredOutput;

  const server = new McpServer(
    {
      name: "searmcp",
      version: "0.2.0",
    },
    {
      capabilities: {
        tools: {},
      },
    },
  );

  // 1. web_search
  server.registerTool(
    "web_search",
    {
      title: "Web Search (SearXNG)",
      description:
        "Fast, low-token web search via self-hosted SearXNG. Start here before fetching full pages. " +
        "Use short keyword queries. Deduplicates URLs, strips tracking params, and returns short `ref_id`s (`r1`, `r2`…) for `web_fetch`. " +
        "Supports `limit`, `page`, `language`, `time_range`, `categories`, and `include_domains`/`exclude_domains`. Cached 10 min.",
      annotations: READ_ONLY_ANNOTATIONS,
      inputSchema: {
        query: z.string().min(2).max(400).describe("Keyword search query"),
        limit: z
          .number()
          .int()
          .min(1)
          .max(20)
          .optional()
          .describe("Max results to return (default 8; keep small to save context)"),
        page: z.number().int().min(1).max(10).optional().describe("Result page number (default 1)"),
        categories: z
          .array(z.string().min(1).max(32))
          .max(5)
          .optional()
          .describe("SearXNG categories, e.g. ['general'], ['it'], ['news'], ['science'], ['files']"),
        language: z
          .string()
          .min(2)
          .max(16)
          .optional()
          .describe("Language/locale code, e.g. 'en', 'de', 'de-DE', 'all'"),
        time_range: z
          .enum(["day", "week", "month", "year"])
          .optional()
          .describe("Recency filter"),
        include_domains: z
          .array(z.string().min(1).max(120))
          .max(10)
          .optional()
          .describe("Only include results from these domains (e.g. ['docs.python.org'])"),
        exclude_domains: z
          .array(z.string().min(1).max(120))
          .max(10)
          .optional()
          .describe("Exclude results from these domains"),
        engines: z
          .array(z.string().min(1).max(40))
          .max(8)
          .optional()
          .describe("Optional explicit SearXNG engine names"),
        safesearch: z
          .enum(["off", "moderate", "strict"])
          .optional()
          .describe("SafeSearch filter (default 'off')"),
        snippet_chars: z
          .number()
          .int()
          .min(60)
          .max(600)
          .optional()
          .describe("Max characters per result snippet (default 240)"),
      },
      ...(structured
        ? {
            outputSchema: {
              query: z.string(),
              effective_query: z.string(),
              page: z.number(),
              returned_count: z.number(),
              deduplicated_count: z.number(),
              has_more: z.boolean(),
              cache_hit: z.boolean(),
              fetched_at: z.string(),
              warnings: z.array(z.string()),
              results: z.array(
                z.object({
                  ref_id: z.string(),
                  rank: z.number(),
                  title: z.string(),
                  url: z.string(),
                  domain: z.string(),
                  snippet: z.string(),
                  published_date: z.string().nullable(),
                  engines: z.array(z.string()),
                  category: z.string(),
                  score: z.number(),
                }),
              ),
            },
          }
        : {}),
    },
    async (args) => {
      try {
        const res = await service.search({
          query: args.query,
          limit: args.limit,
          page: args.page,
          categories: args.categories,
          language: args.language,
          timeRange: args.time_range,
          includeDomains: args.include_domains,
          excludeDomains: args.exclude_domains,
          engines: args.engines,
          safesearch: args.safesearch,
          snippetChars: args.snippet_chars,
        });
        return {
          content: [{ type: "text", text: formatSearchText(res) }],
          ...(structured ? { structuredContent: { ...res } } : {}),
        };
      } catch (err) {
        return formatErrorResult(err);
      }
    },
  );

  // 2. web_fetch
  server.registerTool(
    "web_fetch",
    {
      title: "Web Fetch & Page Reader",
      description:
        "Fetch and read a web page, Markdown/JSON file, or PDF with strict content budgeting and 15-min caching. " +
        "Strips nav/footer boilerplate (Readability), replaces verbose URLs with `[Label][N]` link markers, and caches under `doc_id`. " +
        "Context-saving options: `focus_query` (local BM25 verbatim passages, strictly capped by `max_chars`), `mode='outline'` (TOC + links only), `start_line` (scroll cached `doc_id`), or `link_id` (follow link `[N]`). " +
        "`max_chars` strictly caps the extracted content body (metadata header adds ~150-250 chars). Public pages only; do not retry bot_protection/403.",
      annotations: READ_ONLY_ANNOTATIONS,
      inputSchema: {
        url: z.url().optional().describe("Full http(s) URL to fetch"),
        ref_id: z.string().optional().describe("Short reference ID from web_search (e.g. 'r1')"),
        doc_id: z
          .string()
          .optional()
          .describe("Cached document ID from an earlier web_fetch/web_research"),
        link_id: z
          .number()
          .int()
          .min(1)
          .optional()
          .describe("Follow numbered link [N] inside cached `doc_id`"),
        mode: z
          .enum(["extract", "outline", "raw"])
          .optional()
          .describe("'extract' (default clean Markdown), 'outline' (TOC + links only), or 'raw'"),
        focus_query: z
          .string()
          .min(2)
          .max(300)
          .optional()
          .describe("Extract only top BM25-matching verbatim passages (strictly capped by max_chars)"),
        start_line: z
          .number()
          .int()
          .min(1)
          .optional()
          .describe("1-based line number to start reading from (default 1)"),
        max_chars: z
          .number()
          .int()
          .min(400)
          .max(25000)
          .optional()
          .describe("Strict character budget for the returned content body (default 6000)"),
        include_links: z
          .boolean()
          .optional()
          .describe("Include numbered link table (default false except in outline mode)"),
      },
      ...(structured
        ? {
            outputSchema: {
              doc_id: z.string(),
              title: z.string(),
              url: z.string(),
              final_url: z.string(),
              redirected: z.boolean(),
              status: z.number(),
              content_type: z.string(),
              extractor: z.string(),
              published_date: z.string().nullable(),
              updated_date: z.string().nullable(),
              fetched_at: z.string(),
              cache_hit: z.boolean(),
              mode: z.enum(["extract", "outline", "raw"]),
              total_lines: z.number(),
              total_chars: z.number(),
              returned_chars: z.number(),
              max_chars: z.number(),
              start_line: z.number().nullable(),
              end_line: z.number().nullable(),
              truncated: z.boolean(),
              next_start_line: z.number().nullable(),
              outline: z.array(outlineItemSchema),
              content: z.string(),
              links: z.array(linkSchema).optional(),
              links_total: z.number(),
            },
          }
        : {}),
    },
    async (args) => {
      try {
        const res = await service.fetch({
          url: args.url,
          refId: args.ref_id,
          docId: args.doc_id,
          linkId: args.link_id,
          mode: args.mode,
          focusQuery: args.focus_query,
          startLine: args.start_line,
          maxChars: args.max_chars,
          includeLinks: args.include_links,
        });
        // Omit redundant `passages` array in structuredContent so passage text isn't duplicated twice
        const { passages: _omitPassages, ...structuredRes } = res;
        return {
          content: [{ type: "text", text: formatFetchText(res) }],
          ...(structured ? { structuredContent: structuredRes } : {}),
        };
      } catch (err) {
        return formatErrorResult(err);
      }
    },
  );

  // 3. web_find
  server.registerTool(
    "web_find",
    {
      title: "Find Text Inside Web Page",
      description:
        "Grep/regex search inside a cached `doc_id` (or `url`/`ref_id`) returning matching lines with surrounding context. " +
        "Long lines are centered around the match and marked with `…` if windowed. Smallest possible token footprint for locating flags, APIs, or versions.",
      annotations: READ_ONLY_ANNOTATIONS,
      inputSchema: {
        doc_id: z.string().optional().describe("Cached document ID from web_fetch or web_research"),
        url: z.url().optional().describe("URL to fetch (if not already cached) and search"),
        ref_id: z.string().optional().describe("Search result ref_id to fetch and search"),
        pattern: z.string().min(1).max(200).describe("Substring or regex pattern to match"),
        regex: z.boolean().optional().describe("Interpret pattern as regular expression (default false)"),
        case_sensitive: z.boolean().optional().describe("Case-sensitive match (default false)"),
        context_lines: z
          .number()
          .int()
          .min(0)
          .max(8)
          .optional()
          .describe("Surrounding lines before/after each match (default 2)"),
        max_matches: z
          .number()
          .int()
          .min(1)
          .max(30)
          .optional()
          .describe("Max matches to return (default 10)"),
        max_line_chars: z
          .number()
          .int()
          .min(80)
          .max(1200)
          .optional()
          .describe("Max characters shown per line, centered on the match (default 320)"),
        raw: z.boolean().optional().describe("Search raw source instead of extracted Markdown (default false)"),
      },
      ...(structured
        ? {
            outputSchema: {
              doc_id: z.string(),
              title: z.string(),
              final_url: z.string(),
              pattern: z.string(),
              total_matches: z.number(),
              returned_matches: z.number(),
              total_lines: z.number(),
              any_line_truncated: z.boolean(),
              cache_hit: z.boolean(),
              matches: z.array(
                z.object({
                  line: z.number(),
                  start_line: z.number(),
                  end_line: z.number(),
                  line_truncated: z.boolean(),
                  excerpt: z.string(),
                }),
              ),
            },
          }
        : {}),
    },
    async (args) => {
      try {
        const res = await service.find({
          docId: args.doc_id,
          url: args.url,
          refId: args.ref_id,
          pattern: args.pattern,
          regex: args.regex,
          caseSensitive: args.case_sensitive,
          contextLines: args.context_lines,
          maxMatches: args.max_matches,
          maxLineChars: args.max_line_chars,
          raw: args.raw,
        });
        return {
          content: [{ type: "text", text: formatFindText(res) }],
          ...(structured ? { structuredContent: { ...res } } : {}),
        };
      } catch (err) {
        return formatErrorResult(err);
      }
    },
  );

  // 4. web_research
  server.registerTool(
    "web_research",
    {
      title: "One-Shot Web Research (Search + Attributed Extracts)",
      description:
        "Single-roundtrip research: searches SearXNG, selects diverse top domains, fetches them politely in parallel, and extracts relevant verbatim passages via local BM25 under a strict `max_total_chars` content budget. " +
        "Every passage carries its exact URL, `doc_id`, and line range so you can cite accurately or drill down with `web_find`/`web_fetch`. " +
        "Use `web_search` first for simple lookups; use `web_research` when you need content from multiple sources at once.",
      annotations: READ_ONLY_ANNOTATIONS,
      inputSchema: {
        query: z.string().min(2).max(400).describe("Search query"),
        focus_query: z
          .string()
          .min(2)
          .max(300)
          .optional()
          .describe("Optional specific terms for BM25 passage ranking (defaults to `query`)"),
        max_sources: z
          .number()
          .int()
          .min(1)
          .max(6)
          .optional()
          .describe("Number of diverse sources to fetch and extract (default 3)"),
        max_total_chars: z
          .number()
          .int()
          .min(1500)
          .max(24000)
          .optional()
          .describe("Hard total character budget for all extracted passage content (default 8000)"),
        categories: z.array(z.string().min(1).max(32)).max(5).optional(),
        language: z.string().min(2).max(16).optional(),
        time_range: z.enum(["day", "week", "month", "year"]).optional(),
        include_domains: z.array(z.string().min(1).max(120)).max(10).optional(),
        exclude_domains: z.array(z.string().min(1).max(120)).max(10).optional(),
      },
      ...(structured
        ? {
            outputSchema: {
              query: z.string(),
              focus_query: z.string(),
              fetched_at: z.string(),
              search_cache_hit: z.boolean(),
              total_chars_returned: z.number(),
              sources: z.array(
                z.object({
                  doc_id: z.string(),
                  rank: z.number(),
                  title: z.string(),
                  url: z.string(),
                  domain: z.string(),
                  published_date: z.string().nullable(),
                  updated_date: z.string().nullable(),
                  cache_hit: z.boolean(),
                  total_lines: z.number(),
                  passages: z.array(passageSchema),
                }),
              ),
              skipped: z.array(
                z.object({
                  url: z.string(),
                  domain: z.string(),
                  reason: z.string(),
                }),
              ),
              warnings: z.array(z.string()),
            },
          }
        : {}),
    },
    async (args) => {
      try {
        const res = await service.research({
          query: args.query,
          focusQuery: args.focus_query,
          maxSources: args.max_sources,
          maxTotalChars: args.max_total_chars,
          categories: args.categories,
          language: args.language,
          timeRange: args.time_range,
          includeDomains: args.include_domains,
          excludeDomains: args.exclude_domains,
        });
        return {
          content: [{ type: "text", text: formatResearchText(res) }],
          ...(structured ? { structuredContent: { ...res } } : {}),
        };
      } catch (err) {
        return formatErrorResult(err);
      }
    },
  );

  return server;
}
