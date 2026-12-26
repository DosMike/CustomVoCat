import assert from "node:assert/strict";
import http from "node:http";
import type { AddressInfo } from "node:net";
import test from "node:test";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StreamableHTTPClientTransport } from "@modelcontextprotocol/sdk/client/streamableHttp.js";
import { extractRelevantPassages } from "../src/bm25.js";
import { CoalescingTtlCache } from "../src/cache.js";
import type { SearMcpConfig } from "../src/config.js";
import { extractDocumentContent } from "../src/extractor.js";
import { startHttpServer } from "../src/index.js";
import { PoliteLimiter } from "../src/rate-limiter.js";
import { sanitizeTitle } from "../src/searxng.js";
import { SearchService } from "../src/service.js";
import {
  assertSafeUrl,
  canonicalDedupeKey,
  cleanUrl,
  matchesDomainFilters,
  UnsafeUrlError,
} from "../src/url.js";

test("URL cleaning strips tracking params but keeps content params", () => {
  const input =
    "https://www.iana.org/help/example-domains?utm_source=x&trk=public_post&v=2&page=3#section";
  const cleaned = cleanUrl(input);
  assert.equal(cleaned, "https://www.iana.org/help/example-domains?v=2&page=3");
});

test("Canonical dedupe merges http/https, www, trailing slash, and .md mirrors", () => {
  const k1 = canonicalDedupeKey("https://modelcontextprotocol.io/specification/latest/server/tools");
  const k2 = canonicalDedupeKey(
    "https://www.modelcontextprotocol.io/specification/latest/server/tools.md?utm_medium=social",
  );
  const k3 = canonicalDedupeKey(
    "http://modelcontextprotocol.io/specification/latest/server/tools/",
  );
  assert.equal(k1, k2);
  assert.equal(k1, k3);

  // Content-bearing query params stay distinct
  const q1 = canonicalDedupeKey("https://example.com/search?q=alpha");
  const q2 = canonicalDedupeKey("https://example.com/search?q=beta");
  assert.notEqual(q1, q2);
});

test("Domain filters match apex and subdomains accurately", () => {
  assert.equal(
    matchesDomainFilters("https://docs.python.org/3/library/", ["python.org"], undefined),
    true,
  );
  assert.equal(
    matchesDomainFilters("https://notpython.org/3/", ["python.org"], undefined),
    false,
  );
  assert.equal(
    matchesDomainFilters("https://spam.example.com/x", undefined, ["example.com"]),
    false,
  );
});

test("Title sanitizer replaces junk markdown index and bare domain titles", () => {
  assert.equal(
    sanitizeTitle("> ## Documentation Index", "https://modelcontextprotocol.io/specification/latest/server/tools.md"),
    "server / tools (modelcontextprotocol.io)",
  );
  assert.equal(
    sanitizeTitle("modelcontextprotocol.io", "https://modelcontextprotocol.io/docs/getting-started"),
    "docs / getting started (modelcontextprotocol.io)",
  );
  assert.equal(
    sanitizeTitle("MCP Server Tools Specification", "https://modelcontextprotocol.io/tools"),
    "MCP Server Tools Specification",
  );
});

test("SSRF guard blocks private IPs, metadata endpoints, internal hostnames, and non-http schemes", async () => {
  const blocked = [
    "http://127.0.0.1:8080/search",
    "http://169.254.169.254/latest/meta-data/",
    "http://10.0.0.5/admin",
    "http://192.168.1.1/",
    "http://[::1]:8080/",
    "http://searxng:8080/search",
    "http://localhost/secret",
    "file:///etc/passwd",
    "https://user:pass@example.com/",
  ];

  for (const url of blocked) {
    await assert.rejects(() => assertSafeUrl(url), UnsafeUrlError, `Expected SSRF block for ${url}`);
  }
});

test("CoalescingTtlCache deduplicates concurrent in-flight loads and caches results", async () => {
  const cache = new CoalescingTtlCache<string>(10_000, 10);
  let loads = 0;
  const loader = async () => {
    loads += 1;
    await new Promise((r) => setTimeout(r, 30));
    return "payload";
  };

  const results = await Promise.all([
    cache.getOrLoad("k1", loader),
    cache.getOrLoad("k1", loader),
    cache.getOrLoad("k1", loader),
  ]);
  assert.equal(loads, 1);
  assert.ok(results.every((r) => r.value === "payload"));

  const cached = await cache.getOrLoad("k1", loader);
  assert.equal(loads, 1);
  assert.equal(cached.cacheHit, true);
});

test("PoliteLimiter spaces out calls by minIntervalMs", async () => {
  const limiter = new PoliteLimiter(40, 2);
  const starts: number[] = [];
  await Promise.all([
    limiter.schedule(async () => {
      starts.push(Date.now());
    }),
    limiter.schedule(async () => {
      starts.push(Date.now());
    }),
    limiter.schedule(async () => {
      starts.push(Date.now());
    }),
  ]);
  assert.equal(starts.length, 3);
  assert.ok(starts[2] - starts[0] >= 70, `Expected >=70ms spacing, got ${starts[2] - starts[0]}ms`);
});

test("BM25 passage extraction selects only matching paragraph and enforces strict maxChars incl. headers", () => {
  const lines = [
    "# Server Guide",
    "",
    "Welcome to the general server introduction covering basic concepts and history for newcomers.",
    "This paragraph intentionally has more than one hundred and forty characters so it forms its own distinct chunk.",
    "",
    "Configure SEARMCP_SEARXNG_MIN_INTERVAL_MS to throttle upstream queries politely.",
    "Per-host backoff respects Retry-After headers on HTTP 429 responses.",
    "",
    "Cooking recipes and gardening notes that have nothing to do with HTTP throttling.",
  ];

  const { passages, formatted } = extractRelevantPassages(lines, "HTTP 429 Retry-After", 260);
  assert.equal(passages.length, 1);
  assert.ok(passages[0].text.includes("Retry-After"));
  assert.ok(!passages[0].text.includes("Cooking recipes"));
  assert.ok(!passages[0].text.includes("general server introduction"));
  assert.ok(formatted.length <= 260, `Expected formatted <= 260 chars, got ${formatted.length}`);
});

test("End-to-end MCP Streamable HTTP workflow (search, fetch, outline, focus, click, find, research)", async () => {
  let searxngHits = 0;
  let articleHits = 0;

  // Local mock server serving both mock SearXNG API and mock web pages
  const mockRemote = http.createServer((req, res) => {
    const url = new URL(req.url || "/", "http://127.0.0.1");

    if (url.pathname === "/healthz") {
      res.writeHead(200);
      res.end("OK");
      return;
    }

    if (url.pathname === "/search") {
      searxngHits += 1;
      const base = `http://127.0.0.1:${(mockRemote.address() as AddressInfo).port}`;
      res.writeHead(200, { "Content-Type": "application/json" });
      res.end(
        JSON.stringify({
          query: url.searchParams.get("q"),
          results: [
            {
              url: `${base}/docs/tools.md?utm_source=test`,
              title: "> ## Documentation Index",
              content: "Short markdown mirror snippet",
              engine: "duckduckgo",
              score: 1.5,
            },
            {
              url: `${base}/docs/tools`,
              title: "MCP Tools Reference",
              content: "Official guide to Model Context Protocol tools, schemas, and structured outputs.",
              publishedDate: "2026-11-15T12:00:00Z",
              engines: ["brave", "duckduckgo"],
              score: 2.0,
            },
            {
              url: `${base}/blocked`,
              title: "Protected Site",
              content: "Behind anti-bot wall",
              engine: "brave",
              score: 1.0,
            },
            {
              url: `${base}/secondary`,
              title: "Context Budgeting Guide",
              content: "How to keep agent context lean with outlines and BM25 excerpts.",
              engine: "wikipedia",
              score: 1.2,
            },
          ],
          unresponsive_engines: [],
        }),
      );
      return;
    }

    if (url.pathname === "/docs/tools") {
      articleHits += 1;
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      res.end(`<!doctype html>
        <html lang="en">
          <head>
            <title>MCP Tools Reference</title>
            <meta property="article:published_time" content="2026-11-15T00:00:00Z" />
          </head>
          <body>
            <nav><a href="/home">Nav Home</a><a href="/pricing">Nav Pricing</a></nav>
            <main>
              <article>
                <h1>MCP Tools Reference</h1>
                <p>Model Context Protocol lets servers expose callable tools with strict JSON Schemas and structured outputs.</p>
                <h2>Discovery</h2>
                <p>Clients discover tools via tools/list and invoke them with tools/call. Read the <a href="/secondary">Context Budgeting Guide</a> for details.</p>
                <h2>Structured Output</h2>
                <p>Returning both structuredContent and a concise text block avoids context bloat while giving clients typed fields. The special flag --strict-budget caps output reliably.</p>
                <p>${"Filler words before the needle to exceed three hundred characters easily. ".repeat(6)}TARGET_NEEDLE_TOKEN_42 is right in the middle of a very long paragraph so web_find must center the window around it cleanly. ${"Trailing words after the needle to keep extending past the window boundary. ".repeat(5)}</p>
                <p>Last revised <time datetime="2026-11-28">2026-11-28</time></p>
              </article>
            </main>
            <footer>Copyright 2026 Noise Footer</footer>
          </body>
        </html>`);
      return;
    }

    if (url.pathname === "/secondary") {
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      res.end(`<!doctype html>
        <html>
          <head><title>Context Budgeting Guide</title></head>
          <body>
            <article>
              <h1>Context Budgeting Guide</h1>
              <p>Context windows are precious. Prefer outlines, BM25 focus queries, and grep-style web_find over dumping full HTML documents into prompts.</p>
              <h2>Best Practices</h2>
              <p>Cap snippets at 240 chars and set max_chars to 6000 for initial reads.</p>
            </article>
          </body>
        </html>`);
      return;
    }

    if (url.pathname === "/redirect-me") {
      res.writeHead(302, { Location: "/secondary" });
      res.end();
      return;
    }

    if (url.pathname === "/blocked") {
      res.writeHead(403, { "Content-Type": "text/html", "cf-mitigated": "challenge" });
      res.end("<html><title>Just a moment...</title><body>Verify you are human</body></html>");
      return;
    }

    res.writeHead(404);
    res.end("Not found");
  });

  await new Promise<void>((resolve) => mockRemote.listen(0, "127.0.0.1", resolve));
  const remotePort = (mockRemote.address() as AddressInfo).port;
  const remoteBase = `http://127.0.0.1:${remotePort}`;

  const config: SearMcpConfig = {
    searxngUrl: remoteBase,
    host: "127.0.0.1",
    port: 0,
    transport: "http",
    userAgent: "SearMCP-Test/0.1",
    searchTimeoutMs: 5_000,
    fetchTimeoutMs: 5_000,
    maxFetchBytes: 1_000_000,
    maxRedirects: 5,
    searchCacheTtlMs: 60_000,
    docCacheTtlMs: 60_000,
    maxCacheEntries: 50,
    searxngMinIntervalMs: 0,
    searxngMaxConcurrency: 2,
    fetchPerHostMinIntervalMs: 0,
    fetchPerHostMaxConcurrency: 4,
    fetchGlobalMaxConcurrency: 6,
    structuredOutput: true,
    allowPrivateNetwork: true,
  };

  const service = new SearchService(config);
  const mcpHttpServer = startHttpServer(service, config);
  await new Promise<void>((resolve) => {
    if (mcpHttpServer.listening) return resolve();
    mcpHttpServer.once("listening", resolve);
  });
  const mcpPort = (mcpHttpServer.address() as AddressInfo).port;

  const client = new Client({ name: "test-client", version: "0.1.0" });
  const transport = new StreamableHTTPClientTransport(new URL(`http://127.0.0.1:${mcpPort}/mcp`));

  try {
    // 0. Health endpoint
    const healthRes = await fetch(`http://127.0.0.1:${mcpPort}/health`);
    assert.equal(healthRes.status, 200);
    const healthJson = (await healthRes.json()) as { status: string };
    assert.equal(healthJson.status, "ok");

    // 1. Connect MCP client & list tools
    await client.connect(transport);
    const listed = await client.listTools();
    const names = listed.tools.map((t) => t.name).sort();
    assert.deepEqual(names, ["web_fetch", "web_find", "web_research", "web_search"]);
    for (const tool of listed.tools) {
      assert.ok(tool.outputSchema, `Tool ${tool.name} should declare outputSchema`);
    }

    // 2. web_search: deduplicates .md mirror and merges engines
    const searchCall = await client.callTool({
      name: "web_search",
      arguments: { query: "MCP tools specification", limit: 5 },
    });
    assert.equal(searchCall.isError, undefined);
    const searchData = searchCall.structuredContent as {
      returned_count: number;
      deduplicated_count: number;
      cache_hit: boolean;
      results: Array<{ ref_id: string; url: string; title: string; published_date: string | null }>;
    };
    assert.equal(searchData.deduplicated_count, 1);
    assert.equal(searchData.returned_count, 3);
    assert.equal(searchData.results[0].url, `${remoteBase}/docs/tools`);
    assert.equal(searchData.results[0].published_date, "2026-11-15");
    assert.equal(searxngHits, 1);

    // Repeat identical search hits cache (0 extra SearXNG requests)
    const searchCached = await client.callTool({
      name: "web_search",
      arguments: { query: "MCP tools specification", limit: 5 },
    });
    assert.equal((searchCached.structuredContent as { cache_hit: boolean }).cache_hit, true);
    assert.equal(searxngHits, 1);

    // 3. web_fetch via ref_id: extracts main content, strips nav/footer, compacts links
    const firstRefId = searchData.results[0].ref_id;
    const fetchCall = await client.callTool({
      name: "web_fetch",
      arguments: { ref_id: firstRefId, include_links: true },
    });
    const fetchData = fetchCall.structuredContent as {
      doc_id: string;
      title: string;
      content: string;
      outline: Array<{ text: string; line: number }>;
      links: Array<{ id: number; url: string }>;
      cache_hit: boolean;
    };
    assert.equal(fetchData.title, "MCP Tools Reference");
    assert.ok(fetchData.content.includes("Structured Output"));
    assert.ok(!fetchData.content.includes("Noise Footer"), "Footer boilerplate should be stripped");
    assert.ok(fetchData.outline.some((h) => h.text === "Structured Output"));
    assert.ok(fetchData.links.some((l) => l.url === `${remoteBase}/secondary`));
    assert.equal(articleHits, 1);

    // 4. web_fetch outline mode & focus_query hit cache (still 1 HTTP request!)
    const outlineCall = await client.callTool({
      name: "web_fetch",
      arguments: { doc_id: fetchData.doc_id, mode: "outline" },
    });
    const outlineData = outlineCall.structuredContent as {
      cache_hit: boolean;
      start_line: number | null;
      end_line: number | null;
      truncated: boolean;
      published_date: string | null;
      updated_date: string | null;
    };
    assert.equal(outlineData.cache_hit, true);
    assert.equal(outlineData.start_line, null);
    assert.equal(outlineData.end_line, null);
    assert.equal(outlineData.truncated, false);
    assert.equal(outlineData.published_date, "2026-11-15");
    assert.equal(outlineData.updated_date, "2026-11-28");
    assert.equal(articleHits, 1);

    const focusCall = await client.callTool({
      name: "web_fetch",
      arguments: {
        doc_id: fetchData.doc_id,
        focus_query: "strict-budget structuredContent",
        max_chars: 400,
      },
    });
    const focusData = focusCall.structuredContent as {
      content: string;
      returned_chars: number;
      cache_hit: boolean;
      passages?: unknown;
    };
    assert.equal(focusData.cache_hit, true);
    assert.ok(focusData.content.includes("--strict-budget"));
    assert.ok(
      focusData.content.length <= 400,
      `Expected focus_query content <= 400 chars, got ${focusData.content.length}`,
    );
    assert.equal(focusData.returned_chars, focusData.content.length);
    assert.equal(focusData.passages, undefined, "structuredContent must not duplicate passages");

    // 5. web_find greps cached doc_id without re-fetching & windows long lines cleanly with ellipsis
    const findCall = await client.callTool({
      name: "web_find",
      arguments: {
        doc_id: fetchData.doc_id,
        pattern: "TARGET_NEEDLE_TOKEN_42",
        context_lines: 0,
        max_line_chars: 140,
      },
    });
    const findData = findCall.structuredContent as {
      total_matches: number;
      any_line_truncated: boolean;
      cache_hit: boolean;
      matches: Array<{ line_truncated: boolean; excerpt: string }>;
    };
    assert.equal(findData.total_matches, 1);
    assert.equal(findData.cache_hit, true);
    assert.equal(findData.any_line_truncated, true);
    assert.equal(findData.matches[0].line_truncated, true);
    assert.ok(findData.matches[0].excerpt.includes("TARGET_NEEDLE_TOKEN_42"));
    assert.ok(findData.matches[0].excerpt.includes("…"));
    assert.equal(articleHits, 1);

    // 6. Follow numbered link_id from cached doc_id (GPT click!)
    const secondaryLink = fetchData.links.find((l) => l.url === `${remoteBase}/secondary`)!;
    const clickCall = await client.callTool({
      name: "web_fetch",
      arguments: { doc_id: fetchData.doc_id, link_id: secondaryLink.id },
    });
    const clickData = clickCall.structuredContent as { title: string; final_url: string };
    assert.equal(clickData.title, "Context Budgeting Guide");
    assert.equal(clickData.final_url, `${remoteBase}/secondary`);

    // 7. Redirect transparency
    const redirectCall = await client.callTool({
      name: "web_fetch",
      arguments: { url: `${remoteBase}/redirect-me` },
    });
    const redirectData = redirectCall.structuredContent as { redirected: boolean; final_url: string };
    assert.equal(redirectData.redirected, true);
    assert.equal(redirectData.final_url, `${remoteBase}/secondary`);

    // 8. Bot protection detection reports structured non-retryable error
    const blockedCall = await client.callTool({
      name: "web_fetch",
      arguments: { url: `${remoteBase}/blocked` },
    });
    assert.equal(blockedCall.isError, true);
    const blockedText = (blockedCall.content as Array<{ text: string }>)[0].text;
    assert.ok(blockedText.includes("bot_protection"));
    assert.ok(blockedText.includes("retryable=false"));

    // 9. web_research returns attributed extracts and skips blocked site gracefully
    const researchCall = await client.callTool({
      name: "web_research",
      arguments: {
        query: "MCP tools specification",
        focus_query: "context budgeting structuredContent",
        max_sources: 3,
        max_total_chars: 3000,
      },
    });
    assert.equal(researchCall.isError, undefined);
    const researchData = researchCall.structuredContent as {
      total_chars_returned: number;
      sources: Array<{ url: string; passages: Array<{ text: string }> }>;
      skipped: Array<{ url: string }>;
    };
    assert.ok(researchData.sources.length >= 1);
    assert.ok(researchData.total_chars_returned <= 3000);
    assert.ok(researchData.skipped.some((s) => s.url.endsWith("/blocked")));
  } finally {
    await client.close();
    await new Promise<void>((resolve) => mcpHttpServer.close(() => resolve()));
    await new Promise<void>((resolve) => mockRemote.close(() => resolve()));
  }
});

test("Default lean mode omits structuredContent to avoid 2x context duplication", async () => {
  const mockRemote = http.createServer((req, res) => {
    const url = new URL(req.url || "/", "http://127.0.0.1");
    if (url.pathname === "/search") {
      res.writeHead(200, { "Content-Type": "application/json" });
      res.end(
        JSON.stringify({
          query: "lean",
          results: [
            {
              url: "https://modelcontextprotocol.io/specification/draft/basic/transports",
              title: "Transports",
              content: "Streamable HTTP spec",
              engine: "duckduckgo",
              score: 1,
            },
          ],
        }),
      );
      return;
    }
    res.writeHead(200);
    res.end("OK");
  });

  await new Promise<void>((resolve) => mockRemote.listen(0, "127.0.0.1", resolve));
  const remotePort = (mockRemote.address() as AddressInfo).port;
  const config: SearMcpConfig = {
    searxngUrl: `http://127.0.0.1:${remotePort}`,
    host: "127.0.0.1",
    port: 0,
    transport: "http",
    userAgent: "SearMCP-Test/0.2",
    searchTimeoutMs: 5_000,
    fetchTimeoutMs: 5_000,
    maxFetchBytes: 1_000_000,
    maxRedirects: 5,
    searchCacheTtlMs: 60_000,
    docCacheTtlMs: 60_000,
    maxCacheEntries: 20,
    searxngMinIntervalMs: 0,
    searxngMaxConcurrency: 2,
    fetchPerHostMinIntervalMs: 0,
    fetchPerHostMaxConcurrency: 2,
    fetchGlobalMaxConcurrency: 4,
    structuredOutput: false,
    allowPrivateNetwork: true,
  };

  const service = new SearchService(config);
  const mcpHttpServer = startHttpServer(service, config);
  await new Promise<void>((resolve) => {
    if (mcpHttpServer.listening) return resolve();
    mcpHttpServer.once("listening", resolve);
  });
  const mcpPort = (mcpHttpServer.address() as AddressInfo).port;
  const client = new Client({ name: "lean-client", version: "0.2.0" });
  const transport = new StreamableHTTPClientTransport(new URL(`http://127.0.0.1:${mcpPort}/mcp`));

  try {
    await client.connect(transport);
    const listed = await client.listTools();
    assert.equal(listed.tools[0].outputSchema, undefined);
    const call = await client.callTool({ name: "web_search", arguments: { query: "lean" } });
    assert.equal(call.structuredContent, undefined);
    const text = (call.content as Array<{ text: string }>)[0].text;
    assert.ok(text.includes("draft"), "Should highlight draft spec path");
  } finally {
    await client.close();
    await new Promise<void>((resolve) => mcpHttpServer.close(() => resolve()));
    await new Promise<void>((resolve) => mockRemote.close(() => resolve()));
  }
});

test("Sphinx <pre> without <code> stays verbatim fenced and <dl>/<dt>/<dd> stays atomic in BM25", async () => {
  const html = `<!doctype html>
    <html>
      <head><title>SearXNG Search API</title></head>
      <body>
        <main>
          <article>
            <h1>Search API</h1>
            <p>Query SearXNG programmatically using standard HTTP requests and documented query parameters.</p>
            <h2>Parameters</h2>
            <dl>
              <dt><code>q</code><span>required</span></dt>
              <dd>
                <p>The search query string sent to SearXNG engines. This first paragraph is intentionally longer than one hundred forty characters to verify multi-paragraph definitions stay atomic.</p>
                <p>See more at <a href="/user/syntax.html">Search syntax</a> for operators.</p>
              </dd>
              <dt>format</dt>
              <dd><p>Output format of results. One of <code>json</code>, <code>csv</code>, or <code>rss</code>. Requires enabling in settings.yml or returns HTTP 403.</p></dd>
              <dt>pageno</dt>
              <dd><p>Search page number starting at 1. Used for pagination across search results.</p></dd>
              <dt>time_range</dt>
              <dd><p>Filter results by recency: day, month, or year.</p></dd>
            </dl>
            <h2>Examples</h2>
            <div class="highlight-bash">
              <div class="highlight">
                <pre><span></span>curl -X POST http://localhost:8080/search -d 'q=test&amp;format=json' -H 'Accept: application/json'</pre>
              </div>
            </div>
          </article>
        </main>
      </body>
    </html>`;

  const extracted = await extractDocumentContent(
    Buffer.from(html, "utf-8"),
    "text/html",
    "https://docs.searxng.org/dev/search_api.html",
  );
  const fullMd = extracted.lines.join("\n");

  // 1. Verbatim fenced code block without backslash escapes
  assert.ok(fullMd.includes("```bash"), `Expected fenced bash block in:\n${fullMd}`);
  assert.ok(
    fullMd.includes("curl -X POST http://localhost:8080/search -d 'q=test&format=json'"),
    `Expected unescaped curl command in:\n${fullMd}`,
  );
  assert.ok(!fullMd.includes("curl \\-X"), "Code block must not contain Markdown escapes");

  // 2. Definition term stays bound to its description (including multi-paragraph <dd>)
  assert.ok(fullMd.includes("**`q` required**"), `Expected spaced term in:\n${fullMd}`);
  const syntaxRes = extractRelevantPassages(extracted.lines, "Search syntax operators", 500);
  const qPassage = syntaxRes.passages.find((p) => p.text.includes("Search syntax"));
  assert.ok(qPassage, "Expected passage matching second paragraph of q");
  assert.ok(
    qPassage.text.includes("**`q` required**"),
    `Multi-paragraph <dd> must stay bound to its <dt>, got:\n${qPassage.text}`,
  );

  const { passages } = extractRelevantPassages(extracted.lines, "format json 403 settings", 400);
  assert.ok(passages.length >= 1);
  const formatPassage = passages.find((p) => p.text.includes("HTTP 403"));
  assert.ok(formatPassage, "Expected passage containing HTTP 403");
  assert.ok(
    formatPassage.text.includes("**format**"),
    `Expected dt **format** bound to its dd in same chunk, got:\n${formatPassage.text}`,
  );
});
