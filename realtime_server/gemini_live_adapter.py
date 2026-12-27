#!/usr/bin/env python3
"""
Google Gemini Live API (BidiGenerateContent) <-> OpenAI Realtime API WebSocket Adapter.

Allows ESP-VoCat (speaking standard OpenAI Realtime JSON + 24 kHz PCM16) to talk
natively to Google Gemini Live models while preserving ALL CustomVoCat features:
  - Server-side LAN MCP tools (UPnP/DLNA, yt-dlp audio, Internet Radio, image_search, SearMCP, Playwright)
  - ESP32 client tools (media_play_url with UPnP playlist + /yt-audio proxy, display_show_image with
    /image-proxy, timers/alarms, device_status, volume/brightness, end_session)
  - Full-duplex barge-in & scheduled wakeups
  - Automatic 24 kHz -> 16 kHz PCM16 uplink resampling and 24 kHz smooth chunked downlink pacing
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import re
import time
import urllib.parse
import uuid
from typing import Any, Awaitable, Callable

import numpy as np
import websockets
from fastapi import WebSocket, WebSocketDisconnect

log = logging.getLogger("vocat_gemini_live")

GEMINI_API_KEY = os.environ.get("GEMINI_API_KEY", "").strip() or os.environ.get("GOOGLE_API_KEY", "").strip()
GEMINI_LIVE_MODEL = os.environ.get("GEMINI_LIVE_MODEL", "gemini-2.5-flash-native-audio-preview-12-2025").strip()
GEMINI_LIVE_VOICE = os.environ.get("GEMINI_LIVE_VOICE", "Aoede").strip()
GEMINI_LIVE_ENDPOINT = os.environ.get(
    "GEMINI_LIVE_ENDPOINT",
    "wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent",
).strip()

_GEMINI_VOICES: dict[str, str] = {
    v.lower(): v
    for v in (
        "Aoede", "Charon", "Fenrir", "Kore", "Puck", "Leda", "Orus", "Zephyr",
        "Achernar", "Achird", "Algenib", "Algieba", "Alnilam", "Autonoe",
        "Callirrhoe", "Despina", "Enceladus", "Erinome", "Fola", "Gacrux",
        "Iapetus", "Laomedeia", "Pulcherrima", "Rasalgethi", "Sadachbia",
        "Sadaltager", "Schedar", "Sulafat", "Umbriel", "Vindemiatrix", "Zubenelgenubi",
    )
}

_GEMINI_TYPE_MAP = {
    "object": "OBJECT",
    "string": "STRING",
    "integer": "INTEGER",
    "number": "NUMBER",
    "boolean": "BOOLEAN",
    "array": "ARRAY",
}


def resolve_gemini_model(requested_model: str) -> str:
    """Resolve model name: honor explicit gemini-* names, map empty or gpt-* to GEMINI_LIVE_MODEL."""
    m = (requested_model or "").strip()
    if not m or m.lower().startswith(("gpt-", "o1", "o3", "qwen", "auto")):
        m = GEMINI_LIVE_MODEL
    if not m.startswith("models/"):
        m = f"models/{m}"
    return m


def resolve_gemini_voice(requested_voice: str) -> str:
    """Map requested voice to a valid Gemini prebuilt voice (gracefully replacing OpenAI voice names)."""
    v = (requested_voice or "").strip().lower()
    if v in _GEMINI_VOICES:
        return _GEMINI_VOICES[v]
    return _GEMINI_VOICES.get(GEMINI_LIVE_VOICE.lower(), GEMINI_LIVE_VOICE or "Aoede")


def sanitize_schema_for_gemini(schema: Any) -> dict[str, Any]:
    """Convert OpenAI / JSON-Schema parameter definitions into strict Gemini Schema objects."""
    if not isinstance(schema, dict):
        return {"type": "OBJECT", "properties": {}}

    raw_type = schema.get("type", "object")
    nullable = False
    if isinstance(raw_type, list):
        non_null = [t for t in raw_type if str(t).lower() != "null"]
        nullable = len(non_null) < len(raw_type)
        raw_type = non_null[0] if non_null else "string"

    gtype = _GEMINI_TYPE_MAP.get(str(raw_type).lower(), "STRING")
    out: dict[str, Any] = {"type": gtype}
    if nullable:
        out["nullable"] = True

    desc = schema.get("description")
    if isinstance(desc, str) and desc.strip():
        out["description"] = desc.strip()[:512]

    if gtype == "STRING":
        enum_vals = schema.get("enum")
        if isinstance(enum_vals, list) and enum_vals:
            out["enum"] = [str(x) for x in enum_vals]

    elif gtype == "OBJECT":
        props = schema.get("properties")
        clean_props: dict[str, Any] = {}
        if isinstance(props, dict):
            for k, v in props.items():
                clean_props[str(k)] = sanitize_schema_for_gemini(v)
        out["properties"] = clean_props
        req = schema.get("required")
        if isinstance(req, list):
            clean_req = [str(r) for r in req if str(r) in clean_props]
            if clean_req:
                out["required"] = clean_req

    elif gtype == "ARRAY":
        items = schema.get("items")
        out["items"] = sanitize_schema_for_gemini(items) if isinstance(items, dict) else {"type": "STRING"}

    return out


def convert_tools_to_gemini(openai_rt_tools: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Convert flat OpenAI Realtime tool definitions into Gemini functionDeclarations."""
    decls: list[dict[str, Any]] = []
    seen: set[str] = set()
    for t in openai_rt_tools or []:
        if not isinstance(t, dict):
            continue
        name = str(t.get("name") or "").strip()
        if not name or name in seen:
            continue
        seen.add(name)
        desc = str(t.get("description") or f"Tool {name}").strip()[:1024]
        params = sanitize_schema_for_gemini(t.get("parameters") or {"type": "object", "properties": {}})
        decl: dict[str, Any] = {
            "name": name,
            "description": desc,
        }
        # Gemini accepts empty properties on OBJECT or omitted parameters for 0-arg functions
        if params.get("properties"):
            decl["parameters"] = params
        decls.append(decl)
    return decls


def resample_pcm16_bytes(pcm_bytes: bytes, src_rate: int, dst_rate: int) -> bytes:
    if src_rate == dst_rate or len(pcm_bytes) < 2:
        return pcm_bytes
    # Ensure even byte length
    n_bytes = len(pcm_bytes) & ~1
    samples = np.frombuffer(pcm_bytes[:n_bytes], dtype=np.int16)
    if len(samples) == 0:
        return b""
    dst_len = max(1, int(round(len(samples) * dst_rate / src_rate)))
    x_old = np.linspace(0.0, 1.0, len(samples), endpoint=False)
    x_new = np.linspace(0.0, 1.0, dst_len, endpoint=False)
    out = np.interp(x_new, x_old, samples.astype(np.float32))
    return np.clip(out, -32768, 32767).astype(np.int16).tobytes()


def _parse_pcm_rate(mime_type: str, default_rate: int = 24000) -> int:
    m = re.search(r"rate=(\d+)", mime_type or "", flags=re.IGNORECASE)
    if m:
        try:
            r = int(m.group(1))
            if 8000 <= r <= 96000:
                return r
        except ValueError:
            pass
    return default_rate


def _parse_tool_output_for_gemini(raw_output: str) -> dict[str, Any]:
    """Gemini functionResponse.response must be a JSON object (Struct)."""
    s = (raw_output or "").strip()
    if not s:
        return {"result": "ok"}
    try:
        parsed = json.loads(s)
        if isinstance(parsed, dict):
            return parsed
        return {"result": parsed}
    except Exception:
        return {"result": s}


async def handle_gemini_live_proxy(
    ws: WebSocket,
    *,
    requested_model: str,
    mcp_host: Any,
    mcp_tools_provider: Callable[[], list[dict[str, Any]]],
    mcp_tool_guidance_prompt: str,
    enrich_upnp_media_args: Callable[[str, str], Awaitable[str]],
    rewrite_media_args_for_yt_proxy: Callable[[str, str], str],
    rewrite_image_args_for_proxy: Callable[[str, str], str],
    vocat_server_api_key: str = "",
    upstream_endpoint: str = "",
) -> None:
    """Bridge one VoCat OpenAI-Realtime WebSocket session to Google Gemini Live API."""
    sess_id = f"gem_{uuid.uuid4().hex[:12]}"
    client_send_lock = asyncio.Lock()
    upstream_send_lock = asyncio.Lock()

    async def send_client(obj: dict[str, Any]) -> None:
        async with client_send_lock:
            await ws.send_text(json.dumps(obj, ensure_ascii=False))

    # Resolve Google Gemini API key:
    # - If VOCAT_SERVER_API_KEY protects this server, always use GEMINI_API_KEY from env.
    # - Otherwise accept Bearer key from VoCat Web-UI, UNLESS it looks like an OpenAI 'sk-...' key
    #   and GEMINI_API_KEY is configured in .env (smooth switching between OpenAI & Gemini!).
    auth_hdr = ws.headers.get("authorization", "").strip()
    bearer = auth_hdr[7:].strip() if auth_hdr.lower().startswith("bearer ") else ""
    if vocat_server_api_key:
        api_key = GEMINI_API_KEY
    elif bearer and not (bearer.startswith("sk-") and GEMINI_API_KEY):
        api_key = bearer
    else:
        api_key = GEMINI_API_KEY or bearer

    if not api_key:
        log.warning("[%s] Missing GEMINI_API_KEY for Gemini Live adapter", sess_id)
        await send_client({
            "type": "error",
            "error": {
                "code": "invalid_api_key",
                "message": "Kein Google Gemini API-Key hinterlegt. Bitte in VoCat Web-UI oder GEMINI_API_KEY (.env) eintragen.",
            },
        })
        await ws.close(code=1008)
        return

    # Wait briefly for VoCat's initial session.update so we include its instructions, voice & client tools
    # inside Gemini's mandatory first `setup` message.
    init_session_cfg: dict[str, Any] = {}
    early_messages: list[dict[str, Any]] = []
    try:
        deadline = time.monotonic() + 2.5
        while time.monotonic() < deadline:
            rem = max(0.1, deadline - time.monotonic())
            raw = await asyncio.wait_for(ws.receive_text(), timeout=rem)
            try:
                m = json.loads(raw)
            except json.JSONDecodeError:
                continue
            if m.get("type") == "session.update":
                init_session_cfg = m.get("session") or {}
                break
            early_messages.append(m)
    except asyncio.TimeoutError:
        log.debug("[%s] No initial session.update within 2.5s; proceeding with defaults", sess_id)
    except WebSocketDisconnect:
        return

    eff_model = resolve_gemini_model(requested_model or str(init_session_cfg.get("model") or ""))
    eff_voice = resolve_gemini_voice(str(init_session_cfg.get("voice") or ""))

    # Merge ESP32 client tools + local LAN MCP tools
    merged_tools: list[dict[str, Any]] = list(init_session_cfg.get("tools") or [])
    seen_names = {t.get("name") for t in merged_tools if isinstance(t, dict)}
    mcp_tools = mcp_tools_provider()
    added_mcp = 0
    for mt in mcp_tools:
        if mt["name"] not in seen_names:
            merged_tools.append(mt)
            seen_names.add(mt["name"])
            added_mcp += 1

    gemini_decls = convert_tools_to_gemini(merged_tools)
    base_inst = str(init_session_cfg.get("instructions") or "Du bist VoCat, ein hilfreicher deutschsprachiger Sprachassistent.").strip()
    if "upnp_search_audio" not in base_inst:
        base_inst = (base_inst + mcp_tool_guidance_prompt).strip()

    endpoint = (upstream_endpoint or GEMINI_LIVE_ENDPOINT).strip()
    sep = "&" if "?" in endpoint else "?"
    upstream_url = f"{endpoint}{sep}key={urllib.parse.quote(api_key, safe='')}"

    log.info(
        "[%s] Connecting Gemini Live (%s, voice=%s, tools=%d [+%d MCP])",
        sess_id, eff_model, eff_voice, len(gemini_decls), added_mcp,
    )

    try:
        upstream_cm = websockets.connect(
            upstream_url,
            max_size=8 * 1024 * 1024,
            open_timeout=12,
            ping_interval=20,
            ping_timeout=20,
        )
        upstream = await upstream_cm.__aenter__()
    except websockets.exceptions.InvalidStatus as exc:
        sc = exc.response.status_code
        log.error("[%s] Gemini Live rejected handshake (HTTP %d)", sess_id, sc)
        if sc in (400, 401, 403):
            ecode, emsg = "invalid_api_key", f"Google Gemini API-Key ungültig oder nicht berechtigt (HTTP {sc})."
        elif sc == 404:
            ecode, emsg = "model_not_found", f"Gemini Live Modell '{eff_model}' nicht gefunden (HTTP 404)."
        elif sc == 429:
            ecode, emsg = "insufficient_quota", "Google Gemini Rate-Limit oder Quota erschöpft (HTTP 429)."
        else:
            ecode, emsg = f"upstream_http_{sc}", f"Google Gemini Live Fehler (HTTP {sc})."
        await send_client({"type": "error", "error": {"code": ecode, "message": emsg}})
        await ws.close(code=1011)
        return
    except Exception as exc:
        log.error("[%s] Gemini Live connect failed: %s", sess_id, exc)
        await send_client({
            "type": "error",
            "error": {"code": "llm_unreachable", "message": f"Google Gemini Live nicht erreichbar: {type(exc).__name__}"},
        })
        await ws.close(code=1011)
        return

    async def send_upstream(obj: dict[str, Any]) -> None:
        async with upstream_send_lock:
            await upstream.send(json.dumps(obj, ensure_ascii=False))

    # Send mandatory Gemini Live setup payload
    setup_payload: dict[str, Any] = {
        "setup": {
            "model": eff_model,
            "generationConfig": {
                "responseModalities": ["AUDIO"],
                "speechConfig": {
                    "voiceConfig": {
                        "prebuiltVoiceConfig": {
                            "voiceName": eff_voice,
                        }
                    }
                },
            },
            "systemInstruction": {
                "parts": [{"text": base_inst}],
            },
            "outputAudioTranscription": {},
            "inputAudioTranscription": {},
        }
    }
    if gemini_decls:
        setup_payload["setup"]["tools"] = [{"functionDeclarations": gemini_decls}]

    try:
        await send_upstream(setup_payload)
        first_raw = await asyncio.wait_for(upstream.recv(), timeout=12.0)
        first_msg = json.loads(first_raw.decode("utf-8") if isinstance(first_raw, bytes) else first_raw)
        if "setupComplete" not in first_msg:
            log.warning("[%s] Unexpected first Gemini frame: %s", sess_id, str(first_msg)[:240])
    except websockets.exceptions.ConnectionClosed as exc:
        reason = (exc.reason or "").strip()
        log.error("[%s] Gemini closed during setup (code=%s, reason=%r)", sess_id, exc.code, reason)
        low = reason.lower()
        if "api key" in low or "permission" in low or "unauthenticated" in low or exc.code == 1008:
            ecode = "invalid_api_key"
            emsg = f"Gemini Setup abgelehnt ({reason or f'WS {exc.code}'}). API-Key/Modell prüfen."
        elif "not found" in low or "model" in low:
            ecode = "model_not_found"
            emsg = f"Gemini Live Modell '{eff_model}' nicht verfügbar: {reason}"
        else:
            ecode = "gemini_setup_failed"
            emsg = f"Gemini Live Setup fehlgeschlagen ({reason or f'WS {exc.code}'})."
        await send_client({"type": "error", "error": {"code": ecode, "message": emsg}})
        try:
            await upstream_cm.__aexit__(None, None, None)
        except Exception:
            pass
        await ws.close(code=1011)
        return
    except Exception as exc:
        log.error("[%s] Gemini setup timeout/error: %s", sess_id, exc)
        await send_client({
            "type": "error",
            "error": {"code": "llm_unreachable", "message": f"Gemini Live Setup Timeout: {type(exc).__name__}"},
        })
        try:
            await upstream_cm.__aexit__(None, None, None)
        except Exception:
            pass
        await ws.close(code=1011)
        return

    log.info("[%s] Gemini Live setupComplete! Session ready.", sess_id)
    await send_client({"type": "session.created", "session": {"id": sess_id, "model": eff_model}})
    await send_client({"type": "session.updated", "session": {"id": sess_id, "model": eff_model, "voice": eff_voice}})

    # Per-session tool & turn coordination state
    turn_active = False
    turn_transcript_parts: list[str] = []
    suppress_audio_until = 0.0
    tool_lock = asyncio.Lock()
    # Map call_id -> {"name": str, "response": dict | None}
    pending_tool_calls: dict[str, dict[str, Any]] = {}
    server_tool_tasks: dict[str, asyncio.Task[None]] = {}

    async def _maybe_flush_tool_responses() -> None:
        async with tool_lock:
            if not pending_tool_calls:
                return
            if any(entry["response"] is None for entry in pending_tool_calls.values()):
                return
            fn_resps = [
                {
                    "id": cid,
                    "name": entry["name"],
                    "response": entry["response"],
                }
                for cid, entry in pending_tool_calls.items()
            ]
            pending_tool_calls.clear()
        log.info("[%s] Sending %d toolResponse(s) to Gemini Live", sess_id, len(fn_resps))
        await send_upstream({"toolResponse": {"functionResponses": fn_resps}})

    async def _run_server_mcp_tool(call_id: str, name: str, args: dict[str, Any]) -> None:
        t0 = time.monotonic()
        log.info("[%s] Gemini MCP call -> %s(%s)", sess_id, name, json.dumps(args, ensure_ascii=False)[:200])
        try:
            res_str = await mcp_host.call_tool(name, args) if mcp_host else '{"error":"mcp_host unavailable"}'
        except asyncio.CancelledError:
            return
        except Exception as exc:
            res_str = json.dumps({"error": str(exc)})
        log.info("[%s] Gemini MCP %s returned %d chars in %.0f ms",
                 sess_id, name, len(res_str), (time.monotonic() - t0) * 1000.0)
        async with tool_lock:
            if call_id in pending_tool_calls:
                pending_tool_calls[call_id]["response"] = _parse_tool_output_for_gemini(res_str)
        await _maybe_flush_tool_responses()

    async def _handle_client_msg(msg: dict[str, Any]) -> None:
        nonlocal suppress_audio_until
        mtype = msg.get("type", "")

        if mtype == "input_audio_buffer.append":
            b64 = msg.get("audio") or ""
            if not b64:
                return
            try:
                pcm24 = base64.b64decode(b64)
                pcm16 = resample_pcm16_bytes(pcm24, 24000, 16000)
                if not pcm16:
                    return
                await send_upstream({
                    "realtimeInput": {
                        "audio": {
                            "mimeType": "audio/pcm;rate=16000",
                            "data": base64.b64encode(pcm16).decode("ascii"),
                        }
                    }
                })
            except Exception as exc:
                log.debug("[%s] Audio uplink error: %s", sess_id, exc)

        elif mtype == "conversation.item.create":
            item = msg.get("item") or {}
            itype = item.get("type")
            if itype == "function_call_output":
                call_id = str(item.get("call_id") or "")
                output_str = str(item.get("output") or "")
                matched = False
                async with tool_lock:
                    if call_id in pending_tool_calls:
                        pending_tool_calls[call_id]["response"] = _parse_tool_output_for_gemini(output_str)
                        matched = True
                if matched:
                    await _maybe_flush_tool_responses()
            elif itype == "message":
                parts = item.get("content") or []
                texts = [
                    str(p.get("text") or "")
                    for p in parts
                    if isinstance(p, dict) and p.get("text")
                ]
                prompt_text = " ".join(texts).strip()
                if prompt_text:
                    log.info("[%s] Forwarding user text/wakeup to Gemini Live: %r", sess_id, prompt_text[:160])
                    await send_upstream({
                        "clientContent": {
                            "turns": [{"role": "user", "parts": [{"text": prompt_text}]}],
                            "turnComplete": True,
                        }
                    })

        elif mtype == "response.cancel":
            # VoCat triggered local barge-in: drop in-flight chunks & cancel pending MCP tasks
            suppress_audio_until = time.monotonic() + 0.6
            for t in list(server_tool_tasks.values()):
                t.cancel()
            server_tool_tasks.clear()
            log.info("[%s] VoCat barge-in response.cancel (suppressing stale Gemini audio)", sess_id)

        elif mtype in ("response.create", "session.update", "input_audio_buffer.commit", "input_audio_buffer.clear"):
            # Gemini Live handles turn detection & post-tool continuation natively
            pass

    # Replay any buffered early messages (e.g. scheduled wakeup prompt)
    for em in early_messages:
        await _handle_client_msg(em)

    async def client_to_upstream() -> None:
        while True:
            raw = await ws.receive_text()
            try:
                msg = json.loads(raw)
            except json.JSONDecodeError:
                continue
            await _handle_client_msg(msg)

    async def upstream_to_client() -> None:
        nonlocal turn_active, suppress_audio_until
        async for raw in upstream:
            try:
                msg = json.loads(raw.decode("utf-8") if isinstance(raw, bytes) else raw)
            except Exception:
                continue

            # 1. Server content (audio chunks, transcriptions, interruption, turnComplete)
            sc = msg.get("serverContent")
            if isinstance(sc, dict):
                if sc.get("interrupted"):
                    log.info("[%s] Gemini Live interrupted by user speech", sess_id)
                    turn_transcript_parts.clear()
                    await send_client({"type": "input_audio_buffer.speech_started"})
                    if turn_active:
                        turn_active = False
                        await send_client({"type": "response.done", "response": {"status": "cancelled"}})
                    continue

                in_tr = sc.get("inputTranscription")
                if isinstance(in_tr, dict) and in_tr.get("text"):
                    log.debug("[%s] User (Gemini ASR): %s", sess_id, in_tr["text"])

                out_tr = sc.get("outputTranscription")
                if isinstance(out_tr, dict) and out_tr.get("text"):
                    turn_transcript_parts.append(str(out_tr["text"]))

                mt = sc.get("modelTurn")
                if isinstance(mt, dict):
                    for part in mt.get("parts") or []:
                        if not isinstance(part, dict):
                            continue
                        inline = part.get("inlineData")
                        if isinstance(inline, dict) and inline.get("data"):
                            mime = str(inline.get("mimeType") or "audio/pcm;rate=24000")
                            if not mime.lower().startswith("audio/pcm"):
                                continue
                            if time.monotonic() < suppress_audio_until:
                                continue
                            if not turn_active:
                                turn_active = True
                                await send_client({"type": "response.created", "response": {"id": f"resp_{uuid.uuid4().hex[:8]}"}})
                            pcm_raw = base64.b64decode(inline["data"])
                            in_rate = _parse_pcm_rate(mime, default_rate=24000)
                            pcm24 = resample_pcm16_bytes(pcm_raw, in_rate, 24000)
                            # Slice into smooth 50 ms frames (2400 B @ 24 kHz PCM16) for 0-drop ESP32 streaming
                            for off in range(0, len(pcm24), 2400):
                                chunk = pcm24[off:off + 2400]
                                if not chunk:
                                    continue
                                await send_client({
                                    "type": "response.output_audio.delta",
                                    "delta": base64.b64encode(chunk).decode("ascii"),
                                })
                                if len(pcm24) > 2400:
                                    await asyncio.sleep(0.008)

                if sc.get("turnComplete"):
                    suppress_audio_until = 0.0
                    full_tr = "".join(turn_transcript_parts).strip()
                    turn_transcript_parts.clear()
                    if full_tr:
                        log.info("[%s] Gemini transcript: %r", sess_id, full_tr)
                        await send_client({
                            "type": "response.output_audio_transcript.done",
                            "transcript": full_tr,
                        })
                    if turn_active:
                        turn_active = False
                        await send_client({"type": "response.output_audio.done"})
                        await send_client({"type": "response.done", "response": {"status": "completed"}})

            # 2. Tool calls from Gemini
            tc = msg.get("toolCall")
            if isinstance(tc, dict):
                fcalls = tc.get("functionCalls") or []
                client_calls: list[tuple[str, str, str]] = []
                server_calls: list[tuple[str, str, dict[str, Any]]] = []

                async with tool_lock:
                    for fc in fcalls:
                        if not isinstance(fc, dict):
                            continue
                        cid = str(fc.get("id") or f"call_{uuid.uuid4().hex[:10]}")
                        name = str(fc.get("name") or "")
                        args = fc.get("args") if isinstance(fc.get("args"), dict) else {}
                        if not name:
                            continue
                        pending_tool_calls[cid] = {"name": name, "response": None}
                        if mcp_host and mcp_host.has_tool(name):
                            server_calls.append((cid, name, args))
                        else:
                            args_str = json.dumps(args, ensure_ascii=False)
                            client_calls.append((cid, name, args_str))

                for cid, name, args in server_calls:
                    task = asyncio.create_task(_run_server_mcp_tool(cid, name, args))
                    server_tool_tasks[cid] = task

                ws_host = ws.headers.get("host", "")
                for cid, name, args_str in client_calls:
                    if name == "media_play_url":
                        args_enriched = await enrich_upnp_media_args(args_str, sess_id)
                        args_str = rewrite_media_args_for_yt_proxy(args_enriched, ws_host)
                    elif name == "display_show_image":
                        args_str = rewrite_image_args_for_proxy(args_str, ws_host)
                    log.info("[%s] Gemini forwarding client tool -> %s(%s)", sess_id, name, args_str[:200])
                    await send_client({
                        "type": "response.function_call_arguments.done",
                        "call_id": cid,
                        "name": name,
                        "arguments": args_str,
                    })
                if client_calls:
                    # Match OpenAI Realtime wire cadence so VoCat clears s_pending_response_create cleanly
                    turn_active = False
                    await send_client({"type": "response.done", "response": {"status": "completed"}})

            # 3. Tool call cancellation (user spoke during a slow tool call)
            tcc = msg.get("toolCallCancellation")
            if isinstance(tcc, dict):
                cancel_ids = set(str(i) for i in (tcc.get("ids") or []))
                log.info("[%s] Gemini cancelled %d tool call(s)", sess_id, len(cancel_ids))
                async with tool_lock:
                    for cid in cancel_ids:
                        pending_tool_calls.pop(cid, None)
                        t = server_tool_tasks.pop(cid, None)
                        if t:
                            t.cancel()

    t_up = asyncio.create_task(client_to_upstream())
    t_dn = asyncio.create_task(upstream_to_client())
    try:
        done, pending = await asyncio.wait({t_up, t_dn}, return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        for d in done:
            exc = d.exception()
            if exc and not isinstance(exc, (WebSocketDisconnect, websockets.exceptions.ConnectionClosed, asyncio.CancelledError)):
                log.warning("[%s] Gemini Live stream ended with %s: %s", sess_id, type(exc).__name__, exc)
    finally:
        for t in server_tool_tasks.values():
            t.cancel()
        try:
            await upstream_cm.__aexit__(None, None, None)
        except Exception:
            pass
        log.info("[%s] Gemini Live session closed", sess_id)
