# SearMCP

A self-hosted, context-disciplined **Search, Fetch, Find & Research MCP server** backed by an official **SearXNG** container.

Combines the strongest ideas from [Claude's WebSearch/WebFetch](docs/ref/claude/README.md), [GPT's `web.run`](docs/ref/gpt/README.md), and [Antigravity's `search_web`](docs/ref/agy/search_web.md) — designed specifically so AI agents get exact, source-attributed answers **without flooding the context window**. See [docs/DESIGN.md](docs/DESIGN.md) for the full design rationale.

## Tools (4 orthogonal tools)

| Tool | Purpose | Context Footprint |
|---|---|---|
| `web_search` | Fast keyword search via SearXNG (`limit`, `page`, `language`, `time_range`, `categories`, `include_domains`, `exclude_domains`). Deduplicates URLs (incl. tracking params & `.md` mirrors), fixes junk titles, returns short `ref_id`s (`r1`, `r2`…). | Tiny (~300–600 tokens) |
| `web_fetch` | Fetches HTML (Readability boilerplate removal + compact `[Label][1]` links), Markdown, JSON, or **PDF** (page-marked text). Caches for 15 min under `doc_id`. Supports `mode="outline"` (TOC only), `focus_query` (local BM25 verbatim extraction — zero LLM cost), `start_line` paging, and `link_id` following (`click`). | Strictly budgeted (`max_chars`, default 6000) |
| `web_find` | Grep/regex search inside a cached `doc_id` (or URL) with surrounding `context_lines`. | Minimal |
| `web_research` | 1-roundtrip search + domain-diverse top-N fetch + local BM25 passage extraction under a hard `max_total_chars` budget (default 8000). Every excerpt is verbatim and attributed with URL, `doc_id`, and line range. | Strictly budgeted |

By default, all 4 tools return a single compact, structured text block (avoiding 2x prompt duplication in MCP clients that serialize both `content` and `structuredContent`). Set `SEARMCP_STRUCTURED_OUTPUT=true` if a programmatic client needs MCP `outputSchema` / `structuredContent`.

## Quick Start (Docker Compose)

```bash
docker compose up -d --build
```

Verify health:

```bash
curl -s http://127.0.0.1:8787/health
```

- **SearXNG** runs on the internal `searmcp-net` network only (not exposed publicly on the host).
- **SearMCP** listens on `http://127.0.0.1:8787/mcp` (MCP Streamable HTTP).

### Optional: Custom SearXNG Secret

Set a strong secret in `.env` (gitignored):

```bash
SEARXNG_SECRET="$(openssl rand -hex 32)"
SEARMCP_PORT=8787
```

## Connecting MCP Clients

### Streamable HTTP (Recommended)

URL: `http://127.0.0.1:8787/mcp`

Example MCP JSON config:

```json
{
  "mcpServers": {
    "searmcp": {
      "type": "http",
      "url": "http://127.0.0.1:8787/mcp"
    }
  }
}
```

### Stdio Transport (Optional)

If a client only speaks `stdio`, you can invoke the running container directly:

```json
{
  "mcpServers": {
    "searmcp": {
      "command": "docker",
      "args": ["compose", "-f", "/path/to/SearMCP/docker-compose.yml", "exec", "-T", "searmcp", "node", "dist/index.js", "--stdio"]
    }
  }
}
```

## Rate Limiting, Caching & Safety

Built in by default to keep upstream search engines and remote sites happy:

- **SearXNG throttling**: min `1000ms` between search requests, max `2` concurrent searches, 10-minute result cache, and in-flight request coalescing.
- **Per-host fetch throttling**: min `1000ms` per hostname, max `2` concurrent requests per host, 15-minute document cache, respects `Retry-After` on HTTP 429, and flags Cloudflare/anti-bot 403/429 pages as `retryable=false`.
- **SSRF protection**: blocks loopback, RFC1918 private networks, link-local/cloud metadata (`169.254.169.254`), non-`http(s)` schemes, and internal Docker hostnames (including `searxng`) across every redirect hop.

Key environment variables (configurable in `docker-compose.yml`):

| Variable | Default | Description |
|---|---|---|
| `SEARXNG_URL` | `http://searxng:8080` | Internal SearXNG base URL |
| `MCP_PORT` | `8787` | HTTP port inside container |
| `SEARMCP_SEARXNG_MIN_INTERVAL_MS` | `1000` | Min spacing between SearXNG queries |
| `SEARMCP_SEARXNG_MAX_CONCURRENCY` | `2` | Max concurrent SearXNG queries |
| `SEARMCP_FETCH_PER_HOST_INTERVAL_MS` | `1000` | Min spacing per target hostname |
| `SEARMCP_SEARCH_CACHE_TTL_MS` | `600000` | Search cache TTL (10 min) |
| `SEARMCP_DOC_CACHE_TTL_MS` | `900000` | Fetched page cache TTL (15 min) |
| `SEARMCP_MAX_FETCH_BYTES` | `5242880` | Max download size per URL (5 MB) |

## Development & Tests

All unit and integration tests run offline against local mock servers (zero external network traffic):

```bash
npm install
npm run typecheck
npm test
npm run build
```
