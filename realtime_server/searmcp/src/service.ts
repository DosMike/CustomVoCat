import type { SearMcpConfig } from "./config.js";
import { WebFetcher } from "./fetcher.js";
import { findInDocument, type FindRequest, type FindResponse } from "./finder.js";
import { runResearch, type ResearchRequest, type ResearchResponse } from "./research.js";
import { SearxngClient, type SearchParams, type SearchResponse } from "./searxng.js";
import type { FetchRequest, FetchResponse } from "./fetcher.js";

/**
 * Shared stateful service holding caches, rate limiters, and short ref_id -> URL mappings
 * across MCP sessions so repeated lookups stay fast and polite to upstream remotes.
 */
export class SearchService {
  readonly searxng: SearxngClient;
  readonly fetcher: WebFetcher;

  private refSeq = 0;
  private readonly refToUrl = new Map<string, string>();
  private readonly urlToRef = new Map<string, string>();
  private readonly maxRefs = 2_000;

  constructor(public readonly config: SearMcpConfig) {
    this.searxng = new SearxngClient(config, (url) => this.registerRef(url));
    this.fetcher = new WebFetcher(config, (refId) => this.refToUrl.get(refId));
  }

  registerRef(url: string): string {
    const existing = this.urlToRef.get(url);
    if (existing) return existing;

    if (this.refToUrl.size >= this.maxRefs) {
      const oldestRef = this.refToUrl.keys().next().value;
      if (oldestRef) {
        const oldUrl = this.refToUrl.get(oldestRef);
        this.refToUrl.delete(oldestRef);
        if (oldUrl) this.urlToRef.delete(oldUrl);
      }
    }

    this.refSeq += 1;
    const refId = `r${this.refSeq}`;
    this.refToUrl.set(refId, url);
    this.urlToRef.set(url, refId);
    return refId;
  }

  search(params: SearchParams): Promise<SearchResponse> {
    return this.searxng.search(params);
  }

  fetch(params: FetchRequest): Promise<FetchResponse> {
    return this.fetcher.fetch(params);
  }

  find(params: FindRequest): Promise<FindResponse> {
    return findInDocument(this.fetcher, params);
  }

  research(params: ResearchRequest): Promise<ResearchResponse> {
    return runResearch(this.searxng, this.fetcher, params);
  }
}
