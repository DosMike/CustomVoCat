#!/usr/bin/env node
import { randomUUID } from "node:crypto";
import http, { type IncomingMessage, type ServerResponse } from "node:http";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { StreamableHTTPServerTransport } from "@modelcontextprotocol/sdk/server/streamableHttp.js";
import { isInitializeRequest } from "@modelcontextprotocol/sdk/types.js";
import { loadConfig, type SearMcpConfig } from "./config.js";
import { createSearMcpServer } from "./server.js";
import { SearchService } from "./service.js";

async function readJsonBody(req: IncomingMessage, maxBytes = 1_048_576): Promise<unknown> {
  const chunks: Buffer[] = [];
  let total = 0;
  for await (const chunk of req) {
    const buf = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
    total += buf.byteLength;
    if (total > maxBytes) {
      throw new Error("Request body too large");
    }
    chunks.push(buf);
  }
  const raw = Buffer.concat(chunks).toString("utf-8").trim();
  if (!raw) return undefined;
  return JSON.parse(raw);
}

interface HttpSession {
  transport: StreamableHTTPServerTransport;
  lastActiveAt: number;
}

export function startHttpServer(service: SearchService, config: SearMcpConfig): http.Server {
  const sessions = new Map<string, HttpSession>();
  const sessionIdleTtlMs = 60 * 60_000;

  const cleanupTimer = setInterval(() => {
    const cutoff = Date.now() - sessionIdleTtlMs;
    for (const [id, session] of sessions) {
      if (session.lastActiveAt < cutoff) {
        sessions.delete(id);
        void session.transport.close().catch(() => {});
      }
    }
  }, 5 * 60_000);
  cleanupTimer.unref();

  const sendJson = (res: ServerResponse, status: number, payload: unknown) => {
    res.writeHead(status, { "Content-Type": "application/json" });
    res.end(JSON.stringify(payload));
  };

  const server = http.createServer(async (req, res) => {
    try {
      const url = new URL(req.url || "/", `http://${req.headers.host || "localhost"}`);

      if (url.pathname === "/health" && req.method === "GET") {
        const searxngHealth = await service.searxng.checkHealth();
        sendJson(res, searxngHealth.ok ? 200 : 503, {
          status: searxngHealth.ok ? "ok" : "degraded",
          service: "searmcp",
          searxng: searxngHealth,
          active_sessions: sessions.size,
        });
        return;
      }

      if (url.pathname !== "/mcp") {
        sendJson(res, 404, {
          error: "Not Found",
          endpoints: { mcp: "/mcp", health: "/health" },
        });
        return;
      }

      const sessionHeader = req.headers["mcp-session-id"];
      const sessionId = Array.isArray(sessionHeader) ? sessionHeader[0] : sessionHeader;

      if (req.method === "POST") {
        let body: unknown;
        try {
          body = await readJsonBody(req);
        } catch (err) {
          sendJson(res, 400, {
            jsonrpc: "2.0",
            error: {
              code: -32700,
              message: `Parse error: ${err instanceof Error ? err.message : String(err)}`,
            },
            id: null,
          });
          return;
        }

        // Reuse existing session if valid
        if (sessionId && sessions.has(sessionId)) {
          const entry = sessions.get(sessionId)!;
          entry.lastActiveAt = Date.now();
          await entry.transport.handleRequest(req, res, body);
          return;
        }

        // Create a new session on initialize request
        if (!sessionId && isInitializeRequest(body)) {
          const transport = new StreamableHTTPServerTransport({
            sessionIdGenerator: () => randomUUID(),
            onsessioninitialized: (newId) => {
              sessions.set(newId, { transport, lastActiveAt: Date.now() });
            },
          });

          transport.onclose = () => {
            if (transport.sessionId) {
              sessions.delete(transport.sessionId);
            }
          };

          const mcpServer = createSearMcpServer(service);
          await mcpServer.connect(transport);
          await transport.handleRequest(req, res, body);
          return;
        }

        sendJson(res, sessionId ? 404 : 400, {
          jsonrpc: "2.0",
          error: {
            code: -32000,
            message: sessionId
              ? "Session not found or expired. Re-initialize MCP connection."
              : "Bad Request: missing mcp-session-id for non-initialize request.",
          },
          id: null,
        });
        return;
      }

      if (req.method === "GET" || req.method === "DELETE") {
        if (!sessionId || !sessions.has(sessionId)) {
          sendJson(res, 400, {
            jsonrpc: "2.0",
            error: { code: -32000, message: "Invalid or missing mcp-session-id" },
            id: null,
          });
          return;
        }
        const entry = sessions.get(sessionId)!;
        entry.lastActiveAt = Date.now();
        await entry.transport.handleRequest(req, res);
        return;
      }

      res.writeHead(405, { Allow: "GET, POST, DELETE" });
      res.end("Method Not Allowed");
    } catch (err) {
      console.error("[searmcp] HTTP handler error:", err);
      if (!res.headersSent) {
        sendJson(res, 500, {
          jsonrpc: "2.0",
          error: { code: -32603, message: "Internal server error" },
          id: null,
        });
      }
    }
  });

  server.on("close", () => {
    clearInterval(cleanupTimer);
    for (const [, session] of sessions) {
      void session.transport.close().catch(() => {});
    }
    sessions.clear();
  });

  server.listen(config.port, config.host, () => {
    console.error(
      `[searmcp] Streamable HTTP listening on http://${config.host}:${config.port}/mcp (SearXNG: ${config.searxngUrl})`,
    );
  });

  return server;
}

async function main(): Promise<void> {
  const config = loadConfig();
  const service = new SearchService(config);

  if (config.transport === "stdio") {
    const mcpServer = createSearMcpServer(service);
    const transport = new StdioServerTransport();
    await mcpServer.connect(transport);
    console.error(`[searmcp] stdio transport ready (SearXNG: ${config.searxngUrl})`);
    return;
  }

  const httpServer = startHttpServer(service, config);

  const shutdown = () => {
    console.error("[searmcp] Shutting down...");
    httpServer.close(() => process.exit(0));
    setTimeout(() => process.exit(0), 3_000).unref();
  };
  process.on("SIGINT", shutdown);
  process.on("SIGTERM", shutdown);
}

// Run when executed directly
const isDirectRun =
  process.argv[1] &&
  (process.argv[1].endsWith("/index.js") ||
    process.argv[1].endsWith("/index.ts") ||
    process.argv[1].endsWith("\\index.js") ||
    process.argv[1].endsWith("\\index.ts"));

if (isDirectRun) {
  main().catch((err) => {
    console.error("[searmcp] Fatal startup error:", err);
    process.exit(1);
  });
}
