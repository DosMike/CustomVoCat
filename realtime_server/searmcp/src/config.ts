export interface SearMcpConfig {
  searxngUrl: string;
  host: string;
  port: number;
  transport: "http" | "stdio";
  userAgent: string;
  searchTimeoutMs: number;
  fetchTimeoutMs: number;
  maxFetchBytes: number;
  maxRedirects: number;
  searchCacheTtlMs: number;
  docCacheTtlMs: number;
  maxCacheEntries: number;
  /** Minimum delay between SearXNG requests to protect upstream search engines */
  searxngMinIntervalMs: number;
  searxngMaxConcurrency: number;
  /** Minimum delay between requests to the same remote host */
  fetchPerHostMinIntervalMs: number;
  fetchPerHostMaxConcurrency: number;
  fetchGlobalMaxConcurrency: number;
  /** Emit MCP structuredContent + outputSchema alongside text (false by default to avoid 2x context duplication in clients that serialize both) */
  structuredOutput: boolean;
  /** Only intended for local mock-server tests; defaults to false (strict SSRF protection) */
  allowPrivateNetwork: boolean;
}

function intEnv(name: string, fallback: number, min = 0): number {
  const raw = process.env[name];
  if (raw === undefined || raw.trim() === "") return fallback;
  const parsed = Number.parseInt(raw, 10);
  if (!Number.isFinite(parsed) || parsed < min) return fallback;
  return parsed;
}

function boolEnv(name: string, fallback: boolean): boolean {
  const raw = process.env[name]?.trim().toLowerCase();
  if (!raw) return fallback;
  if (raw === "true" || raw === "1" || raw === "yes") return true;
  if (raw === "false" || raw === "0" || raw === "no") return false;
  return fallback;
}

export function loadConfig(argv: string[] = process.argv.slice(2)): SearMcpConfig {
  const isStdioFlag = argv.includes("--stdio");
  const envTransport = process.env.MCP_TRANSPORT?.trim().toLowerCase();
  const transport: "http" | "stdio" =
    isStdioFlag || envTransport === "stdio" ? "stdio" : "http";

  return {
    searxngUrl: (process.env.SEARXNG_URL || "http://searxng:8080").replace(/\/+$/, ""),
    host: process.env.MCP_HOST || "0.0.0.0",
    port: intEnv("MCP_PORT", 8787, 1),
    transport,
    userAgent:
      process.env.SEARMCP_USER_AGENT ||
      "SearMCP/0.1 (+https://github.com/local/searmcp; polite-mcp-research-bot)",
    searchTimeoutMs: intEnv("SEARMCP_SEARCH_TIMEOUT_MS", 12_000, 1_000),
    fetchTimeoutMs: intEnv("SEARMCP_FETCH_TIMEOUT_MS", 15_000, 1_000),
    maxFetchBytes: intEnv("SEARMCP_MAX_FETCH_BYTES", 5 * 1024 * 1024, 65_536),
    maxRedirects: intEnv("SEARMCP_MAX_REDIRECTS", 5, 0),
    searchCacheTtlMs: intEnv("SEARMCP_SEARCH_CACHE_TTL_MS", 10 * 60_000, 0),
    docCacheTtlMs: intEnv("SEARMCP_DOC_CACHE_TTL_MS", 15 * 60_000, 0),
    maxCacheEntries: intEnv("SEARMCP_MAX_CACHE_ENTRIES", 200, 10),
    searxngMinIntervalMs: intEnv("SEARMCP_SEARXNG_MIN_INTERVAL_MS", 1_000, 0),
    searxngMaxConcurrency: intEnv("SEARMCP_SEARXNG_MAX_CONCURRENCY", 2, 1),
    fetchPerHostMinIntervalMs: intEnv("SEARMCP_FETCH_PER_HOST_INTERVAL_MS", 1_000, 0),
    fetchPerHostMaxConcurrency: intEnv("SEARMCP_FETCH_PER_HOST_CONCURRENCY", 2, 1),
    fetchGlobalMaxConcurrency: intEnv("SEARMCP_FETCH_GLOBAL_CONCURRENCY", 6, 1),
    structuredOutput: boolEnv("SEARMCP_STRUCTURED_OUTPUT", false),
    allowPrivateNetwork: boolEnv("SEARMCP_ALLOW_PRIVATE_NETWORK", false),
  };
}
