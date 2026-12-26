#!/usr/bin/env python3
"""
Generic MCP Host (Client Aggregator) for CustomVoCat Local Realtime Server.

Reads a Claude-Desktop-compatible `mcp_servers.json` supporting:
  - Streamable HTTP (`type: "http"`, `url`, optional `headers`)
  - Legacy SSE      (`type: "sse"`,  `url`, optional `headers`)
  - Local stdio     (`type: "stdio"`, `command`, `args`, optional `env`)

Discovers tools via `tools/list`, registers them under collision-free names,
and dispatches `tools/call` cleanly for the hybrid Realtime tool loop.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import re
from contextlib import AsyncExitStack
from dataclasses import dataclass
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

import httpx
from mcp import ClientSession, StdioServerParameters
from mcp.client.sse import sse_client
from mcp.client.stdio import stdio_client

try:
    from mcp.client.streamable_http import streamablehttp_client
except ImportError:  # pragma: no cover - newer mcp SDK alias
    from mcp.client.streamable_http import streamable_http_client as streamablehttp_client  # type: ignore

log = logging.getLogger("vocat_mcp_host")

MAX_TOOL_RESULT_CHARS = int(os.environ.get("MCP_MAX_RESULT_CHARS", "4500"))


def _expand_env(val: Any) -> Any:
    """Expand ${VAR} placeholders in strings/dicts/lists from process env."""
    if isinstance(val, str):
        return re.sub(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}", lambda m: os.environ.get(m.group(1), ""), val)
    if isinstance(val, dict):
        return {k: _expand_env(v) for k, v in val.items()}
    if isinstance(val, list):
        return [_expand_env(v) for v in val]
    return val


@dataclass
class RegisteredMCPTool:
    public_name: str
    server_id: str
    remote_name: str
    description: str
    input_schema: dict[str, Any]

    def to_openai_tool(self) -> dict[str, Any]:
        schema = self.input_schema or {"type": "object", "properties": {}}
        if not isinstance(schema, dict) or schema.get("type") != "object":
            schema = {"type": "object", "properties": {}}
        return {
            "type": "function",
            "function": {
                "name": self.public_name,
                "description": self.description or f"MCP tool {self.remote_name} ({self.server_id})",
                "parameters": schema,
            },
        }


@dataclass
class _ServerHandle:
    """Owns a single MCP server's AsyncExitStack inside one dedicated asyncio.Task.

    AnyIO's streamablehttp_client / sse_client / stdio_client create internal
    TaskGroups & CancelScopes that MUST be entered and exited in the exact same
    asyncio Task. Keeping each server in its own owner task guarantees that
    reconnects triggered from tool-call tasks or shutdowns never violate AnyIO
    cancel-scope affinity or cancel FastAPI's lifespan task.
    """

    server_id: str
    stop_event: asyncio.Event
    ready_event: asyncio.Event
    task: asyncio.Task[None] | None = None
    connected: bool = False
    error: Exception | None = None


class MCPHostManager:
    def __init__(self, config_path: str | Path) -> None:
        self.config_path = Path(config_path)
        self._handles: dict[str, _ServerHandle] = {}
        self._sessions: dict[str, ClientSession] = {}
        self._server_configs: dict[str, dict[str, Any]] = {}
        self._tools: dict[str, RegisteredMCPTool] = {}
        self._server_status: dict[str, dict[str, Any]] = {}
        self._call_locks: dict[str, asyncio.Lock] = {}
        self._conn_gen: dict[str, int] = {}

    async def start(self) -> None:
        if not self.config_path.exists():
            log.info("No MCP config found at %s (running without server-side MCPs).", self.config_path)
            return

        try:
            raw = json.loads(self.config_path.read_text(encoding="utf-8"))
        except Exception as exc:
            log.error("Failed to parse MCP config %s: %s", self.config_path, exc)
            return

        servers = raw.get("mcpServers") or {}
        if not isinstance(servers, dict) or not servers:
            log.info("MCP config %s has no mcpServers entries.", self.config_path)
            return

        for server_id, cfg in servers.items():
            if not isinstance(cfg, dict) or cfg.get("enabled", True) is False:
                continue
            exp_cfg = _expand_env(cfg)
            self._server_configs[server_id] = exp_cfg
            self._call_locks.setdefault(server_id, asyncio.Lock())
            await self._connect_server(server_id, exp_cfg)

    async def _stop_handle(self, handle: _ServerHandle) -> None:
        handle.stop_event.set()
        task = handle.task
        if task is None or task.done():
            return
        try:
            await asyncio.wait_for(asyncio.shield(task), timeout=5.0)
        except asyncio.TimeoutError:
            log.debug("MCP server '%s' close timed out; cancelling owner task.", handle.server_id)
            task.cancel()
            try:
                await asyncio.wait_for(task, timeout=3.0)
            except BaseException:
                pass
        except BaseException:
            pass

    async def _reconnect_server(self, server_id: str) -> bool:
        cfg = self._server_configs.get(server_id)
        if not cfg:
            return False
        old_handle = self._handles.pop(server_id, None)
        self._sessions.pop(server_id, None)
        if old_handle is not None:
            await self._stop_handle(old_handle)
        log.info("Reconnecting stale MCP server '%s'...", server_id)
        await self._connect_server(server_id, cfg)
        return server_id in self._sessions

    def _register_server_tools(
        self,
        server_id: str,
        cfg: dict[str, Any],
        transport: str,
        tools: list[Any],
    ) -> list[str]:
        allow_tools = cfg.get("allow_tools")
        allow_set = set(allow_tools) if isinstance(allow_tools, list) and allow_tools else None
        prefix_always = bool(cfg.get("prefix_tools", False))

        # Remove previous tool registrations belonging ONLY to this server
        for pub_name in [k for k, v in self._tools.items() if v.server_id == server_id]:
            del self._tools[pub_name]

        added_names: list[str] = []
        for t in tools:
            if allow_set is not None and t.name not in allow_set:
                continue
            existing = self._tools.get(t.name)
            collide = existing is not None and existing.server_id != server_id
            pub_name = f"{server_id}__{t.name}" if (prefix_always or collide) else t.name
            schema = getattr(t, "input_schema", None) or getattr(t, "inputSchema", None) or {}
            self._tools[pub_name] = RegisteredMCPTool(
                public_name=pub_name,
                server_id=server_id,
                remote_name=t.name,
                description=t.description or "",
                input_schema=schema if isinstance(schema, dict) else {},
            )
            added_names.append(pub_name)

        self._server_status[server_id] = {
            "connected": True,
            "transport": transport,
            "tools": added_names,
        }
        return added_names

    async def _run_server_task(self, server_id: str, cfg: dict[str, Any], handle: _ServerHandle) -> None:
        transport = (cfg.get("type") or "").lower()
        if not transport:
            transport = "http" if cfg.get("url") else "stdio"

        try:
            if transport in ("http", "streamable-http", "streamable_http", "sse"):
                url = (cfg.get("url") or "").strip()
                if not url:
                    self._server_status[server_id] = {
                        "connected": False,
                        "transport": transport,
                        "error": "disabled (empty URL)",
                        "tools": [],
                    }
                    handle.ready_event.set()
                    return
                # Fast TCP reachability probe so an offline optional MCP server doesn't
                # trigger AnyIO TaskGroup teardown errors inside streamablehttp_client.
                parsed = urlparse(url)
                host = parsed.hostname
                port = parsed.port or (443 if parsed.scheme == "https" else 80)
                if host:
                    reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), timeout=2.0)
                    writer.close()
                    try:
                        await writer.wait_closed()
                    except Exception:
                        pass

            stack = AsyncExitStack()
            try:
                if transport in ("http", "streamable-http", "streamable_http"):
                    url = cfg["url"]
                    headers = cfg.get("headers") or {}
                    log.info("Connecting MCP server '%s' via Streamable HTTP: %s", server_id, url)
                    http_client = None
                    if headers:
                        http_client = await stack.enter_async_context(
                            httpx.AsyncClient(headers=headers, timeout=30.0)
                        )
                    ctx = await stack.enter_async_context(
                        streamablehttp_client(url, http_client=http_client)
                    )
                    read_stream, write_stream = ctx[0], ctx[1]
                elif transport == "sse":
                    url = cfg["url"]
                    headers = cfg.get("headers") or {}
                    log.info("Connecting MCP server '%s' via SSE: %s", server_id, url)
                    read_stream, write_stream = await stack.enter_async_context(
                        sse_client(url, headers=headers or None, timeout=30)
                    )
                elif transport == "stdio":
                    cmd = cfg["command"]
                    args = cfg.get("args") or []
                    env = {**os.environ, **(cfg.get("env") or {})}
                    log.info("Starting MCP server '%s' via stdio: %s %s", server_id, cmd, " ".join(args))
                    params = StdioServerParameters(command=cmd, args=args, env=env)
                    read_stream, write_stream = await stack.enter_async_context(stdio_client(params))
                else:
                    raise ValueError(f"Unsupported MCP transport: {transport}")

                session = await stack.enter_async_context(ClientSession(read_stream, write_stream))
                await asyncio.wait_for(session.initialize(), timeout=20.0)
                listed = await asyncio.wait_for(session.list_tools(), timeout=20.0)

                self._sessions[server_id] = session
                self._conn_gen[server_id] = self._conn_gen.get(server_id, 0) + 1
                self._call_locks.setdefault(server_id, asyncio.Lock())
                added_names = self._register_server_tools(server_id, cfg, transport, listed.tools)
                handle.connected = True
                handle.ready_event.set()
                log.info("MCP server '%s' ready (%d tools: %s)", server_id, len(added_names), ", ".join(added_names))

                # Keep stack alive in THIS exact task until stop_event is signalled
                await handle.stop_event.wait()
            finally:
                # Clear active session before closing so no new calls land on a closing transport
                if self._handles.get(server_id) is handle:
                    self._sessions.pop(server_id, None)
                try:
                    await stack.aclose()
                except BaseException as close_exc:
                    log.debug("MCP server '%s' stack close note: %s", server_id, close_exc)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            handle.error = exc
            if not handle.connected:
                log.warning("MCP server '%s' unavailable (%s) — continuing without it.", server_id, exc)
                self._server_status[server_id] = {
                    "connected": False,
                    "transport": transport,
                    "error": str(exc),
                    "tools": self._server_status.get(server_id, {}).get("tools", []),
                }
            else:
                log.debug("MCP server '%s' owner task ended with %s", server_id, exc)
        finally:
            if self._handles.get(server_id) is handle:
                self._sessions.pop(server_id, None)
                if self._server_status.get(server_id, {}).get("connected"):
                    self._server_status[server_id]["connected"] = False
            handle.ready_event.set()

    async def _connect_server(self, server_id: str, cfg: dict[str, Any]) -> None:
        handle = _ServerHandle(
            server_id=server_id,
            stop_event=asyncio.Event(),
            ready_event=asyncio.Event(),
        )
        self._handles[server_id] = handle
        handle.task = asyncio.create_task(
            self._run_server_task(server_id, cfg, handle),
            name=f"mcp-owner-{server_id}",
        )
        await handle.ready_event.wait()
        if not handle.connected and self._handles.get(server_id) is handle:
            self._handles.pop(server_id, None)

    async def close(self) -> None:
        handles = list(self._handles.values())
        self._handles.clear()
        self._sessions.clear()
        if handles:
            await asyncio.gather(*(self._stop_handle(h) for h in handles), return_exceptions=True)
        self._tools.clear()

    def has_tool(self, name: str) -> bool:
        return name in self._tools

    def get_openai_tools(self) -> list[dict[str, Any]]:
        return [t.to_openai_tool() for t in self._tools.values()]

    def status_summary(self) -> dict[str, Any]:
        return {
            "servers": self._server_status,
            "tools": list(self._tools.keys()),
        }

    async def call_tool(self, public_name: str, arguments: dict[str, Any]) -> str:
        reg = self._tools.get(public_name)
        if not reg:
            return json.dumps({"error": f"Unknown MCP tool: {public_name}"})

        lock = self._call_locks.setdefault(reg.server_id, asyncio.Lock())
        res = None
        last_exc: Exception | None = None
        for attempt in range(2):
            gen_before = self._conn_gen.get(reg.server_id, 0)
            try:
                async with lock:
                    session = self._sessions.get(reg.server_id)
                    if not session:
                        if attempt == 0 and await self._reconnect_server(reg.server_id):
                            session = self._sessions.get(reg.server_id)
                    if not session:
                        raise RuntimeError(f"MCP server '{reg.server_id}' not connected")
                    gen_before = self._conn_gen.get(reg.server_id, 0)
                    res = await asyncio.wait_for(
                        session.call_tool(reg.remote_name, arguments=arguments or {}),
                        timeout=35.0,
                    )
                last_exc = None
                break
            except Exception as exc:
                last_exc = exc
                if attempt == 0:
                    log.warning("MCP tool %s (%s.%s) error (%s) -> reconnecting & retrying once...",
                                public_name, reg.server_id, reg.remote_name, exc)
                    async with lock:
                        if self._conn_gen.get(reg.server_id, 0) == gen_before:
                            reconnected = await self._reconnect_server(reg.server_id)
                        else:
                            reconnected = reg.server_id in self._sessions
                    if reconnected:
                        continue
                break

        if last_exc is not None or res is None:
            log.error("MCP tool %s (%s.%s) failed: %s", public_name, reg.server_id, reg.remote_name, last_exc)
            return json.dumps({"error": f"MCP call failed: {last_exc}"})

        parts: list[str] = []
        for item in getattr(res, "content", []) or []:
            text = getattr(item, "text", None)
            if text:
                parts.append(text)
            elif hasattr(item, "model_dump"):
                parts.append(json.dumps(item.model_dump(), ensure_ascii=False))
            else:
                parts.append(str(item))

        out = "\n".join(parts).strip()
        structured = getattr(res, "structured_content", None) or getattr(res, "structuredContent", None)
        if not out and structured is not None:
            out = json.dumps(structured, ensure_ascii=False)
        if not out:
            out = '{"ok": true}'

        if len(out) > MAX_TOOL_RESULT_CHARS:
            out = out[:MAX_TOOL_RESULT_CHARS] + "\n...[truncated for voice context]"
        return out
