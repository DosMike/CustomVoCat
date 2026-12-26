import { extractRelevantPassages, type RankedPassage } from "./bm25.js";
import type { WebFetcher } from "./fetcher.js";
import type { SafeSearchLevel, SearxngClient, TimeRange } from "./searxng.js";

export interface ResearchRequest {
  query: string;
  focusQuery?: string;
  maxSources?: number;
  maxTotalChars?: number;
  categories?: string[];
  language?: string;
  timeRange?: TimeRange;
  safesearch?: SafeSearchLevel;
  includeDomains?: string[];
  excludeDomains?: string[];
}

export interface ResearchSourceExtract {
  doc_id: string;
  rank: number;
  title: string;
  url: string;
  domain: string;
  published_date: string | null;
  updated_date: string | null;
  cache_hit: boolean;
  total_lines: number;
  passages: RankedPassage[];
}

export interface ResearchSkippedSource {
  url: string;
  domain: string;
  reason: string;
}

export interface ResearchResponse {
  query: string;
  focus_query: string;
  fetched_at: string;
  search_cache_hit: boolean;
  total_chars_returned: number;
  sources: ResearchSourceExtract[];
  skipped: ResearchSkippedSource[];
  warnings: string[];
}

/**
 * One-shot search + domain-diverse parallel fetch + local BM25 passage extraction
 * under a strict total character budget. Every passage stays verbatim and URL-attributed.
 */
export async function runResearch(
  searxng: SearxngClient,
  fetcher: WebFetcher,
  req: ResearchRequest,
): Promise<ResearchResponse> {
  const maxSources = Math.min(Math.max(req.maxSources ?? 3, 1), 6);
  const maxTotalChars = Math.min(Math.max(req.maxTotalChars ?? 8_000, 1_500), 24_000);
  const focus = (req.focusQuery?.trim() || req.query).trim();

  const searchRes = await searxng.search({
    query: req.query,
    limit: Math.min(20, maxSources * 3 + 4),
    categories: req.categories,
    language: req.language,
    timeRange: req.timeRange,
    safesearch: req.safesearch,
    includeDomains: req.includeDomains,
    excludeDomains: req.excludeDomains,
  });

  // Select diverse candidate URLs (prefer 1 result per domain first so one site doesn't dominate)
  const candidates: typeof searchRes.results = [];
  const seenDomains = new Set<string>();
  const overflow: typeof searchRes.results = [];

  for (const r of searchRes.results) {
    if (!seenDomains.has(r.domain)) {
      seenDomains.add(r.domain);
      candidates.push(r);
    } else {
      overflow.push(r);
    }
  }
  const orderedCandidates = [...candidates, ...overflow].slice(0, maxSources + 2);

  const perSourceBudget = Math.max(800, Math.floor(maxTotalChars / maxSources));
  const sources: ResearchSourceExtract[] = [];
  const skipped: ResearchSkippedSource[] = [];

  // Fetch up to maxSources politely in parallel; if any fails (e.g. 403/bot block), try fallback candidates
  const primaryBatch = orderedCandidates.slice(0, maxSources);
  const fallbackBatch = orderedCandidates.slice(maxSources);

  const tryFetch = async (item: (typeof orderedCandidates)[number]) => {
    try {
      const { doc, cacheHit } = await fetcher.loadUrl(item.url);
      if (doc.lines.length === 0) {
        skipped.push({ url: item.url, domain: item.domain, reason: "Empty extracted content" });
        return null;
      }
      const { passages } = extractRelevantPassages(doc.lines, focus, perSourceBudget, 4);
      if (passages.length === 0) {
        skipped.push({ url: item.url, domain: item.domain, reason: "No relevant passages extracted" });
        return null;
      }
      return {
        doc_id: doc.doc_id,
        rank: item.rank,
        title: doc.title || item.title,
        url: doc.final_url,
        domain: item.domain,
        published_date: doc.published_date ?? item.published_date,
        updated_date: doc.updated_date,
        cache_hit: cacheHit,
        total_lines: doc.lines.length,
        passages,
      } satisfies ResearchSourceExtract;
    } catch (err) {
      skipped.push({
        url: item.url,
        domain: item.domain,
        reason: err instanceof Error ? err.message : String(err),
      });
      return null;
    }
  };

  const settled = await Promise.all(primaryBatch.map(tryFetch));
  for (const entry of settled) {
    if (entry) sources.push(entry);
  }

  // Fill in from fallback candidates if some primary fetches were blocked
  for (const fb of fallbackBatch) {
    if (sources.length >= maxSources) break;
    const entry = await tryFetch(fb);
    if (entry) sources.push(entry);
  }

  // Strictly enforce maxTotalChars across all returned passages
  let totalChars = 0;
  const budgetedSources: ResearchSourceExtract[] = [];

  for (const src of sources) {
    const keptPassages: RankedPassage[] = [];
    for (const p of src.passages) {
      const remaining = maxTotalChars - totalChars;
      if (remaining < 160) break;
      if (p.text.length <= remaining) {
        keptPassages.push(p);
        totalChars += p.text.length;
      } else {
        const trimmed = `${p.text.slice(0, Math.max(120, remaining - 1)).trimEnd()}…`;
        keptPassages.push({ ...p, text: trimmed });
        totalChars += trimmed.length;
        break;
      }
    }
    if (keptPassages.length > 0) {
      budgetedSources.push({ ...src, passages: keptPassages });
    }
  }

  return {
    query: req.query,
    focus_query: focus,
    fetched_at: new Date().toISOString(),
    search_cache_hit: searchRes.cache_hit,
    total_chars_returned: totalChars,
    sources: budgetedSources,
    skipped,
    warnings: searchRes.warnings,
  };
}
