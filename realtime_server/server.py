#!/usr/bin/env python3
"""
Local OpenAI-Realtime-API-compatible Voice Server for CustomVoCat.

Pipeline (Option A — 100% local on Linux laptop):
  VoCat (WS /v1/realtime, 24 kHz PCM16)
    -> Adaptive Energy VAD (with pre-roll & barge-in)
    -> faster-whisper (int8 on CPU)
    -> Qwen3.5 via llama-server (Vulkan GPU, streaming + native tool calling)
    -> Piper TTS (German, sentence-level streaming, resampled to 24 kHz PCM16)
    -> VoCat Speaker
"""

import asyncio
import base64
import io
import json
import logging
import os
import re
import time
import urllib.parse
import uuid
from collections import OrderedDict, deque
from pathlib import Path
from typing import Any

import httpx
import numpy as np
import websockets
from fastapi import FastAPI, HTTPException, Response, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, StreamingResponse
from faster_whisper import WhisperModel
from faster_whisper.vad import get_vad_model
from gemini_live_adapter import (
    GEMINI_LIVE_MODEL,
    GEMINI_LIVE_VOICE,
    handle_gemini_live_proxy,
)
from mcp_host import MCPHostManager
from PIL import Image, ImageOps
from piper.voice import PiperVoice
from yt_audio import (
    YT_AUDIO_BITRATE,
    cache_path_for_url,
    cache_stats,
    cleanup_yt_cache,
    format_ffmpeg_headers,
    get_valid_cached_mp3,
    is_ytdlp_url,
    normalize_yt_url,
    resolve_audio_stream,
)

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
log = logging.getLogger("vocat_local_rt")

# Configuration via environment variables
LLM_BASE_URL = os.environ.get("LLM_BASE_URL", "http://llama-server:8080/v1").rstrip("/")
LLM_MODEL = os.environ.get("LLM_MODEL", "qwen3.5").strip()
LLM_API_KEY = os.environ.get("LLM_API_KEY", "").strip()
LLM_DISABLE_THINKING = os.environ.get("LLM_DISABLE_THINKING", "true").strip().lower() in ("1", "true", "yes", "on")
REALTIME_UPSTREAM_URL = os.environ.get("REALTIME_UPSTREAM_URL", "").strip()
OPENAI_API_KEY = os.environ.get("OPENAI_API_KEY", "").strip()
OPENAI_REALTIME_MODEL = os.environ.get("OPENAI_REALTIME_MODEL", "gpt-realtime-1.5").strip()
SKIP_LOCAL_SPEECH = os.environ.get("SKIP_LOCAL_SPEECH", "false").strip().lower() in ("1", "true", "yes", "on")
VOCAT_SERVER_API_KEY = os.environ.get("VOCAT_SERVER_API_KEY", "").strip()
UPNP_MCP_URL = os.environ.get("UPNP_MCP_URL", "http://host.docker.internal:8932").rstrip("/")
MCP_CONFIG_PATH = os.environ.get("MCP_CONFIG_PATH", "/app/mcp_servers.json")
MAX_SERVER_TOOL_ROUNDS = int(os.environ.get("MAX_SERVER_TOOL_ROUNDS", "4"))
WHISPER_MODEL_NAME = os.environ.get("WHISPER_MODEL", "small").strip()
WHISPER_LANGUAGE = os.environ.get("WHISPER_LANGUAGE", "de").strip()  # empty string = auto-detect
WHISPER_DEVICE = os.environ.get("WHISPER_DEVICE", "cpu").strip()
WHISPER_COMPUTE_TYPE = os.environ.get("WHISPER_COMPUTE_TYPE", "int8").strip()
WHISPER_THREADS = int(os.environ.get("WHISPER_THREADS", "8"))
PIPER_VOICE = os.environ.get("PIPER_VOICE", "").strip()  # e.g. de_DE-thorsten-medium, de_DE-thorsten-high
PIPER_VOICE_PATH = os.environ.get("PIPER_VOICE_PATH", "/opt/voices/de_DE-thorsten-medium.onnx").strip()
VAD_SPEECH_PROB = float(os.environ.get("VAD_SPEECH_PROB", "0.48"))
VAD_SILENCE_PROB = float(os.environ.get("VAD_SILENCE_PROB", "0.32"))
MIN_SPEECH_MS = int(os.environ.get("MIN_SPEECH_MS", "280"))
MAX_SPEECH_MS = int(os.environ.get("MAX_SPEECH_MS", "18000"))

IN_RATE = 24000
OUT_RATE = 24000

app = FastAPI(title="CustomVoCat Local Realtime Server")

# Global singletons loaded once at startup
whisper_model: WhisperModel | None = None
piper_voice: PiperVoice | None = None
active_piper_voice_name: str = ""
vad_model: Any = None
mcp_host: MCPHostManager | None = None
_yt_cleanup_task: asyncio.Task[None] | None = None
_yt_last_cleanup_ts: float = 0.0
_resolved_llm_model: str = ""
_llm_supports_think_kwargs: bool = LLM_DISABLE_THINKING


def _llm_headers() -> dict[str, str]:
    headers = {"Content-Type": "application/json"}
    if LLM_API_KEY:
        headers["Authorization"] = f"Bearer {LLM_API_KEY}"
    return headers


def _resolve_or_download_piper_voice() -> Path:
    """Resolve PIPER_VOICE (name) or PIPER_VOICE_PATH, downloading from HuggingFace into cache if needed."""
    if not PIPER_VOICE:
        p = Path(PIPER_VOICE_PATH)
        if p.exists():
            return p
        raise RuntimeError(f"Piper voice model not found at {p}")

    # Direct file path given in PIPER_VOICE
    direct = Path(PIPER_VOICE)
    if direct.suffix == ".onnx" and direct.exists():
        return direct

    voice_id = PIPER_VOICE.removesuffix(".onnx")
    for base_dir in (Path("/opt/voices"), Path("/root/.cache/piper")):
        cand = base_dir / f"{voice_id}.onnx"
        if cand.exists() and (base_dir / f"{voice_id}.onnx.json").exists():
            return cand

    # Parse rhasspy/piper-voices convention: <lang_REGION>-<speaker>-<quality>
    parts = voice_id.split("-")
    if len(parts) < 3:
        raise RuntimeError(f"Invalid PIPER_VOICE '{PIPER_VOICE}' (expected e.g. de_DE-thorsten-medium)")
    locale = parts[0]
    quality = parts[-1]
    speaker = "-".join(parts[1:-1])
    lang = locale.split("_")[0]

    cache_dir = Path("/root/.cache/piper")
    cache_dir.mkdir(parents=True, exist_ok=True)
    onnx_dst = cache_dir / f"{voice_id}.onnx"
    json_dst = cache_dir / f"{voice_id}.onnx.json"
    base_url = f"https://huggingface.co/rhasspy/piper-voices/resolve/main/{lang}/{locale}/{speaker}/{quality}"

    log.info("Downloading Piper voice '%s' from %s ...", voice_id, base_url)
    with httpx.Client(timeout=120.0, follow_redirects=True) as c:
        for fname, dst in ((f"{voice_id}.onnx", onnx_dst), (f"{voice_id}.onnx.json", json_dst)):
            r = c.get(f"{base_url}/{fname}")
            r.raise_for_status()
            dst.write_bytes(r.content)
    log.info("Downloaded Piper voice '%s' to %s", voice_id, onnx_dst)
    return onnx_dst


async def _get_effective_llm_model(client: httpx.AsyncClient) -> str:
    global _resolved_llm_model
    if LLM_MODEL and LLM_MODEL.lower() != "auto":
        return LLM_MODEL
    if _resolved_llm_model:
        return _resolved_llm_model
    try:
        r = await client.get(f"{LLM_BASE_URL}/models", headers=_llm_headers(), timeout=4.0)
        if r.status_code == 200:
            data = r.json().get("data") or []
            if data and isinstance(data[0], dict) and data[0].get("id"):
                _resolved_llm_model = str(data[0]["id"])
                log.info("Auto-detected LLM model from %s/models: %s", LLM_BASE_URL, _resolved_llm_model)
                return _resolved_llm_model
    except Exception as exc:
        log.warning("Could not auto-detect LLM model from %s/models: %s", LLM_BASE_URL, exc)
    return "qwen3.5"


@app.on_event("startup")
async def startup_event() -> None:
    global whisper_model, piper_voice, active_piper_voice_name, vad_model, mcp_host
    if SKIP_LOCAL_SPEECH:
        log.info("SKIP_LOCAL_SPEECH=true: skipping Whisper/Piper load (OpenAI Realtime Proxy-only mode).")
    else:
        log.info("Loading faster-whisper model '%s' (device=%s, compute=%s, threads=%d)...",
                 WHISPER_MODEL_NAME, WHISPER_DEVICE, WHISPER_COMPUTE_TYPE, WHISPER_THREADS)
        whisper_model = await asyncio.to_thread(
            WhisperModel,
            WHISPER_MODEL_NAME,
            device=WHISPER_DEVICE,
            compute_type=WHISPER_COMPUTE_TYPE,
            cpu_threads=WHISPER_THREADS,
        )
        log.info("faster-whisper ready.")

        vad_model = await asyncio.to_thread(get_vad_model)
        log.info("Silero neural VAD ready.")

        voice_file = await asyncio.to_thread(_resolve_or_download_piper_voice)
        active_piper_voice_name = voice_file.name
        log.info("Loading Piper TTS voice: %s", voice_file.name)
        piper_voice = await asyncio.to_thread(PiperVoice.load, str(voice_file))
        log.info("Piper TTS ready (native rate=%d Hz).", piper_voice.config.sample_rate)

    mcp_host = MCPHostManager(MCP_CONFIG_PATH)
    await mcp_host.start()

    # Initial yt-dlp audio cache sweep + periodic 30-min sweeper (strictly enforces <= 24h TTL)
    global _yt_cleanup_task, _yt_last_cleanup_ts
    await asyncio.to_thread(cleanup_yt_cache)
    _yt_last_cleanup_ts = time.monotonic()

    async def _yt_cache_sweeper() -> None:
        while True:
            await asyncio.sleep(1800)
            try:
                await asyncio.to_thread(cleanup_yt_cache)
            except Exception as exc:
                log.debug("YT cache sweeper error: %s", exc)

    _yt_cleanup_task = asyncio.create_task(_yt_cache_sweeper(), name="yt-cache-sweeper")


@app.on_event("shutdown")
async def shutdown_event() -> None:
    global _yt_cleanup_task
    if _yt_cleanup_task is not None:
        _yt_cleanup_task.cancel()
        try:
            await _yt_cleanup_task
        except BaseException:
            pass
        _yt_cleanup_task = None
    if mcp_host is not None:
        await mcp_host.close()


@app.get("/health")
async def health() -> dict[str, Any]:
    llm_ok = False
    llm_models: list[str] = []
    if not REALTIME_UPSTREAM_URL:
        try:
            async with httpx.AsyncClient(timeout=2.5) as client:
                r = await client.get(f"{LLM_BASE_URL}/models", headers=_llm_headers())
                llm_ok = r.status_code == 200
                if llm_ok:
                    llm_models = [m.get("id", "") for m in (r.json().get("data") or []) if isinstance(m, dict)][:5]
        except Exception:
            pass
    return {
        "ok": True if SKIP_LOCAL_SPEECH else (whisper_model is not None and piper_voice is not None),
        "mode": "gemini" if ("gemini" in REALTIME_UPSTREAM_URL.lower() or "generativelanguage.googleapis.com" in REALTIME_UPSTREAM_URL.lower()) else ("proxy" if REALTIME_UPSTREAM_URL else "local"),
        "proxy_endpoint": "/v1/realtime/proxy",
        "gemini_endpoint": "/v1/realtime/gemini",
        "gemini_model": GEMINI_LIVE_MODEL,
        "gemini_voice": GEMINI_LIVE_VOICE,
        "upstream_url": REALTIME_UPSTREAM_URL or "wss://api.openai.com/v1/realtime",
        "whisper": None if SKIP_LOCAL_SPEECH else WHISPER_MODEL_NAME,
        "whisper_language": WHISPER_LANGUAGE or "auto",
        "piper_voice": None if SKIP_LOCAL_SPEECH else (active_piper_voice_name or Path(PIPER_VOICE_PATH).name),
        "llm_base_url": LLM_BASE_URL,
        "llm_model": LLM_MODEL or _resolved_llm_model or "auto",
        "llm_ready": llm_ok,
        "llm_models": llm_models,
        "auth_required": bool(VOCAT_SERVER_API_KEY),
        "mcp": mcp_host.status_summary() if mcp_host else {"servers": {}, "tools": []},
        "yt_cache": cache_stats(),
    }


_IMAGE_PROXY_CACHE: OrderedDict[str, bytes] = OrderedDict()
_IMAGE_PROXY_CACHE_MAX = 16


def _render_vocat_jpeg(raw_bytes: bytes) -> bytes:
    """Decode any image (JPEG/PNG/WebP/GIF) and center-fit to crisp 360x360 RGB JPEG for VoCat LCD."""
    with Image.open(io.BytesIO(raw_bytes)) as im:
        im = ImageOps.exif_transpose(im)
        if im.mode in ("RGBA", "LA") or (im.mode == "P" and "transparency" in im.info):
            bg = Image.new("RGB", im.size, (12, 16, 24))
            rgba = im.convert("RGBA")
            bg.paste(rgba, mask=rgba.split()[3])
            rgb = bg
        else:
            rgb = im.convert("RGB")
        fitted = ImageOps.fit(rgb, (360, 360), method=Image.Resampling.LANCZOS)
        out = io.BytesIO()
        fitted.save(out, format="JPEG", quality=86, optimize=True)
        return out.getvalue()


@app.get("/image-proxy")
async def image_proxy(url: str) -> Response:
    """Fetch any web image (following redirects & converting WebP/large files) -> crisp 360x360 JPEG."""
    u = (url or "").strip()
    if not (u.startswith("http://") or u.startswith("https://")):
        raise HTTPException(status_code=400, detail="Invalid image URL")
    cached = _IMAGE_PROXY_CACHE.get(u)
    if cached is not None:
        _IMAGE_PROXY_CACHE.move_to_end(u)
        return Response(content=cached, media_type="image/jpeg")

    try:
        async with httpx.AsyncClient(
            timeout=12.0,
            follow_redirects=True,
            headers={"User-Agent": "CustomVoCat/1.0 (https://github.com/CustomVoCat; voice-assistant)"},
        ) as client:
            r = await client.get(u)
            r.raise_for_status()
            jpeg = await asyncio.to_thread(_render_vocat_jpeg, r.content)
    except Exception as exc:
        log.warning("Image proxy failed for %s: %s", u[:120], exc)
        raise HTTPException(status_code=502, detail=f"Image fetch/convert failed: {exc}")

    _IMAGE_PROXY_CACHE[u] = jpeg
    while len(_IMAGE_PROXY_CACHE) > _IMAGE_PROXY_CACHE_MAX:
        _IMAGE_PROXY_CACHE.popitem(last=False)
    log.info("Image proxy served 360x360 JPEG (%d bytes) for %s", len(jpeg), u[:100])
    return Response(content=jpeg, media_type="image/jpeg")


def _rewrite_image_args_for_proxy(args_out: str, ws_host: str) -> str:
    """Rewrite display_show_image(url=...) through our fast local 360x360 JPEG /image-proxy."""
    if not ws_host:
        return args_out
    try:
        aobj = json.loads(args_out)
        u = (aobj.get("url") or "").strip()
        if (u.startswith("http://") or u.startswith("https://")) and "/image-proxy?" not in u:
            aobj["url"] = f"http://{ws_host}/image-proxy?url={urllib.parse.quote(u, safe='')}"
            return json.dumps(aobj, ensure_ascii=False)
    except Exception:
        pass
    return args_out


def _proxy_yt_url_if_needed(u: str, ws_host: str) -> str:
    if not ws_host or not is_ytdlp_url(u):
        return u
    clean = normalize_yt_url(u)
    return f"http://{ws_host}/yt-audio?url={urllib.parse.quote(clean, safe='')}"


def _rewrite_media_args_for_yt_proxy(args_out: str, ws_host: str) -> str:
    """Rewrite YouTube/SoundCloud/ARD Audiothek URLs in media_play_url to our /yt-audio MP3 proxy."""
    if not ws_host:
        return args_out
    try:
        aobj = json.loads(args_out)
        changed = False
        u = (aobj.get("url") or "").strip()
        if u and is_ytdlp_url(u):
            aobj["url"] = _proxy_yt_url_if_needed(u, ws_host)
            changed = True
        pl = aobj.get("playlist")
        if isinstance(pl, list):
            for item in pl:
                if isinstance(item, dict):
                    iu = (item.get("url") or "").strip()
                    if iu and is_ytdlp_url(iu):
                        item["url"] = _proxy_yt_url_if_needed(iu, ws_host)
                        changed = True
        if changed:
            return json.dumps(aobj, ensure_ascii=False)
    except Exception:
        pass
    return args_out


@app.get("/yt-audio")
async def yt_audio_proxy(url: str) -> Response:
    """Stream any yt-dlp supported URL (YouTube, SoundCloud, ARD Audiothek, ...) as 128 kbps MP3.

    Uses progressive streaming (tee to temp .part + atomic rename on full completion) with a
    strict <= 24h auto-expiring disk cache so cached files never accumulate.
    """
    global _yt_last_cleanup_ts
    norm = normalize_yt_url(url)
    if not norm.startswith(("http://", "https://")):
        raise HTTPException(status_code=400, detail="Invalid audio URL")

    # Opportunistic cleanup at most once every 5 minutes in addition to the 30-min background sweeper
    now_mono = time.monotonic()
    if now_mono - _yt_last_cleanup_ts > 300.0:
        _yt_last_cleanup_ts = now_mono
        await asyncio.to_thread(cleanup_yt_cache)

    cached = get_valid_cached_mp3(norm)
    if cached is not None:
        log.info("YT audio cache HIT (%s, %.1f KB) for %s", cached.name, cached.stat().st_size / 1024.0, norm[:100])
        return FileResponse(cached, media_type="audio/mpeg")

    try:
        meta = await asyncio.to_thread(resolve_audio_stream, norm)
    except Exception as exc:
        log.warning("YT audio resolve failed for %s: %s", norm[:120], exc)
        raise HTTPException(status_code=502, detail=f"Audio extraction failed: {exc}")

    stream_url = meta["stream_url"]
    is_live = bool(meta.get("is_live"))
    hdr_str = format_ffmpeg_headers(meta.get("headers") or {})

    cmd = [
        "ffmpeg",
        "-hide_banner",
        "-loglevel", "error",
        "-reconnect", "1",
        "-reconnect_streamed", "1",
        "-reconnect_delay_max", "5",
    ]
    if hdr_str:
        cmd += ["-headers", hdr_str]
    cmd += [
        "-i", stream_url,
        "-vn",
        "-ar", "44100",
        "-ac", "2",
        "-b:a", YT_AUDIO_BITRATE,
        "-f", "mp3",
        "pipe:1",
    ]

    log.info("YT audio streaming MP3 (%s, live=%s) for %s", YT_AUDIO_BITRATE, is_live, meta.get("title") or norm[:80])
    proc = await asyncio.create_subprocess_exec(
        *cmd,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )

    cache_dst = None if is_live else cache_path_for_url(norm)
    part_path = None if cache_dst is None else cache_dst.with_suffix(f".{uuid.uuid4().hex[:8]}.part")

    async def mp3_generator():
        part_fh = None
        written = 0
        completed = False
        try:
            if part_path is not None:
                part_fh = open(part_path, "wb")
            assert proc.stdout is not None
            while True:
                chunk = await proc.stdout.read(16384)
                if not chunk:
                    break
                if part_fh is not None:
                    part_fh.write(chunk)
                written += len(chunk)
                yield chunk
            rc = await proc.wait()
            completed = (rc == 0 and written >= 4096)
            if rc != 0 and proc.stderr is not None:
                err_txt = (await proc.stderr.read()).decode("utf-8", errors="ignore").strip()
                if err_txt:
                    log.warning("ffmpeg yt-audio exited rc=%d: %s", rc, err_txt[:300])
        finally:
            if proc.returncode is None:
                try:
                    proc.terminate()
                    await asyncio.wait_for(proc.wait(), timeout=2.0)
                except BaseException:
                    try:
                        proc.kill()
                    except BaseException:
                        pass
            if part_fh is not None:
                try:
                    part_fh.close()
                except Exception:
                    pass
            if part_path is not None and cache_dst is not None:
                if completed:
                    try:
                        os.replace(part_path, cache_dst)
                        log.info("YT audio cached (%s, %.1f KB, TTL<=24h)", cache_dst.name, written / 1024.0)
                    except OSError:
                        part_path.unlink(missing_ok=True)
                else:
                    # Aborted early or failed -> immediately remove partial file
                    part_path.unlink(missing_ok=True)

    return StreamingResponse(mp3_generator(), media_type="audio/mpeg")


def resample_pcm16(samples: np.ndarray, src_rate: int, dst_rate: int) -> np.ndarray:
    if src_rate == dst_rate or len(samples) == 0:
        return samples.astype(np.int16, copy=False)
    dst_len = max(1, int(round(len(samples) * dst_rate / src_rate)))
    x_old = np.linspace(0.0, 1.0, len(samples), endpoint=False)
    x_new = np.linspace(0.0, 1.0, dst_len, endpoint=False)
    out = np.interp(x_new, x_old, samples.astype(np.float32))
    return np.clip(out, -32768, 32767).astype(np.int16)


def transcribe_pcm24k(pcm24k: np.ndarray) -> str:
    assert whisper_model is not None
    # Resample 24 kHz int16 -> 16 kHz float32 in [-1, 1]
    pcm16k = resample_pcm16(pcm24k, IN_RATE, 16000)
    audio_f32 = pcm16k.astype(np.float32) / 32768.0
    lang = WHISPER_LANGUAGE if WHISPER_LANGUAGE else None
    segments, _info = whisper_model.transcribe(
        audio_f32,
        language=lang,
        beam_size=1,
        best_of=1,
        vad_filter=True,
        condition_on_previous_text=False,
    )
    text = " ".join(seg.text.strip() for seg in segments).strip()
    return text


def synthesize_piper_24k(text: str) -> bytes:
    """Synthesize text with Piper TTS and return 24 kHz mono PCM16 bytes."""
    assert piper_voice is not None
    cleaned = re.sub(r"[*_`#]+", "", text).strip()
    if not cleaned:
        return b""

    raw_chunks: list[bytes] = []
    native_rate = piper_voice.config.sample_rate

    # Support both piper-tts 1.2 (synthesize_stream_raw) and 1.3+ (synthesize -> AudioChunk)
    if hasattr(piper_voice, "synthesize_stream_raw"):
        for raw in piper_voice.synthesize_stream_raw(cleaned):
            raw_chunks.append(raw)
    else:
        for chunk in piper_voice.synthesize(cleaned):
            if hasattr(chunk, "audio_int16_bytes"):
                raw_chunks.append(chunk.audio_int16_bytes)
            elif hasattr(chunk, "audio_int16_array"):
                raw_chunks.append(chunk.audio_int16_array.tobytes())
            elif isinstance(chunk, (bytes, bytearray)):
                raw_chunks.append(bytes(chunk))
            if hasattr(chunk, "sample_rate") and chunk.sample_rate:
                native_rate = int(chunk.sample_rate)

    if not raw_chunks:
        return b""
    pcm_native = np.frombuffer(b"".join(raw_chunks), dtype=np.int16)
    pcm_24k = resample_pcm16(pcm_native, native_rate, OUT_RATE)
    return pcm_24k.tobytes()


_MEDIA_SHORTCUTS: dict[str, str] = {
    # Pause
    "pause": "pause",
    "pausieren": "pause",
    "anhalten": "pause",
    "kurz pause": "pause",
    "mach pause": "pause",
    "wiedergabe pausieren": "pause",
    # Resume / Play
    "weiter": "resume",
    "weiterspielen": "resume",
    "weiter spielen": "resume",
    "fortsetzen": "resume",
    "abspielen": "resume",
    "spiel weiter": "resume",
    "play": "resume",
    "resume": "resume",
    # Next track
    "naechster": "next",
    "naechste": "next",
    "naechstes": "next",
    "naechster titel": "next",
    "naechstes kapitel": "next",
    "naechste folge": "next",
    "naechstes lied": "next",
    "ueberspringen": "next",
    "vorspringen": "next",
    "skip": "next",
    "next": "next",
    # Previous track
    "zurueck": "prev",
    "vorheriger": "prev",
    "vorherige": "prev",
    "vorheriges": "prev",
    "vorheriger titel": "prev",
    "vorheriges kapitel": "prev",
    "vorherige folge": "prev",
    "letzter titel": "prev",
    "letztes kapitel": "prev",
    "nochmal": "prev",
    "von vorne": "prev",
    "prev": "prev",
    "previous": "prev",
    # Stop
    "stop": "stop",
    "stopp": "stop",
    "stoppen": "stop",
    "halt": "stop",
    "aus": "stop",
    "beenden": "stop",
    "musik aus": "stop",
    "hoerspiel aus": "stop",
    "hoerbuch aus": "stop",
    "wiedergabe stoppen": "stop",
    # Volume
    "lauter": "louder",
    "etwas lauter": "louder",
    "bisschen lauter": "louder",
    "mach lauter": "louder",
    "leiser": "quieter",
    "etwas leiser": "quieter",
    "bisschen leiser": "quieter",
    "mach leiser": "quieter",
}


def match_media_shortcut(text: str) -> str | None:
    """Match short German/English media control utterances for instant 0ms-LLM dispatch."""
    t = (text or "").strip().lower()
    t = t.replace("ä", "ae").replace("ö", "oe").replace("ü", "ue").replace("ß", "ss")
    t = re.sub(r"[^a-z0-9\s]+", " ", t)
    t = re.sub(r"\s+", " ", t).strip()
    # Optional polite filler prefix like "bitte pause" / "vocat stopp"
    for prefix in ("bitte ", "vocat ", "wokat ", "vokat ", "ok ", "okay ", "hey "):
        if t.startswith(prefix):
            t = t[len(prefix):].strip()
    for suffix in (" bitte",):
        if t.endswith(suffix):
            t = t[:-len(suffix)].strip()
    return _MEDIA_SHORTCUTS.get(t)


def convert_realtime_tools(rt_tools: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Convert OpenAI Realtime session.tools format -> OpenAI Chat Completions tools format."""
    out = []
    for t in rt_tools or []:
        if t.get("type") == "function" and "name" in t:
            out.append({
                "type": "function",
                "function": {
                    "name": t["name"],
                    "description": t.get("description", ""),
                    "parameters": t.get("parameters", {"type": "object", "properties": {}}),
                },
            })
        elif t.get("type") == "function" and "function" in t:
            out.append(t)
    return out


class RealtimeSession:
    def __init__(self, ws: WebSocket, model_hint: str) -> None:
        self.ws = ws
        self.session_id = f"sess_{uuid.uuid4().hex[:16]}"
        self.model = model_hint or LLM_MODEL
        self.instructions = (
            "Du bist VoCat, ein freundlicher, kurzer deutschsprachiger Sprachassistent. "
            "Antworte knapp in 1 bis 2 natuerlichen Saetzen ohne Markdown oder Emojis."
        )
        self.voice = "thorsten"
        self.tools: list[dict[str, Any]] = []
        self.silence_duration_ms = 750

        # Conversation history for llama-server /v1/chat/completions
        self.history: list[dict[str, Any]] = []

        # Streaming Silero neural VAD state (immune to DC offset & room noise)
        self.vad_h = np.zeros((1, 1, 128), dtype=np.float32)
        self.vad_c = np.zeros((1, 1, 128), dtype=np.float32)
        self.vad_ctx = np.zeros(64, dtype=np.float32)
        self.vad_16k_rem = np.zeros(0, dtype=np.float32)
        self.pre_roll: deque[np.ndarray] = deque(maxlen=5)  # ~480 ms pre-roll
        self.speech_buf: list[np.ndarray] = []
        self.in_speech = False
        self.speech_ms = 0.0
        self.silence_ms = 0.0
        self.ai_speaking_until = 0.0

        self.active_response_task: asyncio.Task | None = None
        self.send_lock = asyncio.Lock()

    async def send_event(self, event: dict[str, Any]) -> None:
        async with self.send_lock:
            await self.ws.send_text(json.dumps(event, ensure_ascii=False))

    def cancel_active_response(self) -> None:
        if self.active_response_task and not self.active_response_task.done():
            self.active_response_task.cancel()

    def _silero_chunk_prob(self, pcm24k_ac: np.ndarray) -> float:
        """Compute max Silero neural speech probability on a 24 kHz float32 chunk."""
        if vad_model is None or len(pcm24k_ac) == 0:
            return 0.0
        # Resample 24 kHz -> 16 kHz float32 for Silero VAD (512-sample frames = 32 ms)
        dst_len = max(1, int(round(len(pcm24k_ac) * 16000 / IN_RATE)))
        x_old = np.linspace(0.0, 1.0, len(pcm24k_ac), endpoint=False)
        x_new = np.linspace(0.0, 1.0, dst_len, endpoint=False)
        audio16 = np.interp(x_new, x_old, pcm24k_ac).astype(np.float32)
        buf = np.concatenate([self.vad_16k_rem, audio16]) if len(self.vad_16k_rem) else audio16

        max_prob = 0.0
        off = 0
        while off + 512 <= len(buf):
            frame = buf[off:off + 512]
            inp = np.concatenate([self.vad_ctx, frame])[None, :]
            out, self.vad_h, self.vad_c = vad_model.session.run(
                None, {"input": inp, "h": self.vad_h, "c": self.vad_c}
            )
            self.vad_ctx = frame[-64:].copy()
            p = float(out.reshape(-1)[0])
            if p > max_prob:
                max_prob = p
            off += 512
        self.vad_16k_rem = buf[off:]
        return max_prob

    async def handle_audio_append(self, b64_audio: str) -> None:
        raw = base64.b64decode(b64_audio)
        if len(raw) < 2:
            return
        samples = np.frombuffer(raw, dtype=np.int16)
        chunk_ms = (len(samples) / IN_RATE) * 1000.0

        # Strip DC offset before VAD & Whisper (protects against laptop DMIC bias)
        f32 = samples.astype(np.float32) / 32768.0
        f32_ac = f32 - float(np.mean(f32))
        ac_rms = float(np.sqrt(np.mean(f32_ac ** 2)))
        clean_i16 = np.clip(f32_ac * 32768.0, -32768, 32767).astype(np.int16)

        prob = self._silero_chunk_prob(f32_ac)
        now = time.monotonic()
        ai_playing = now < self.ai_speaking_until

        if not self.in_speech:
            self.pre_roll.append(clean_i16)
            # Require slightly stronger signal for barge-in while laptop speakers are playing
            start_thresh = 0.78 if ai_playing else VAD_SPEECH_PROB
            min_rms = 0.035 if ai_playing else 0.004
            if prob >= start_thresh and ac_rms >= min_rms:
                self.in_speech = True
                self.speech_ms = chunk_ms
                self.silence_ms = 0.0
                self.speech_buf = list(self.pre_roll)
                self.pre_roll.clear()
                self.cancel_active_response()  # Barge-in!
                self.ai_speaking_until = 0.0
                log.info("[%s] VAD speech_started (prob=%.2f, ac_rms=%.4f)", self.session_id, prob, ac_rms)
                await self.send_event({"type": "input_audio_buffer.speech_started"})
        else:
            self.speech_buf.append(clean_i16)
            is_voiced = prob >= VAD_SILENCE_PROB and ac_rms >= 0.003
            if is_voiced:
                self.speech_ms += chunk_ms
                self.silence_ms = 0.0
            else:
                self.silence_ms += chunk_ms

            total_buf_ms = sum(len(b) for b in self.speech_buf) / IN_RATE * 1000.0
            if self.silence_ms >= self.silence_duration_ms or total_buf_ms >= MAX_SPEECH_MS:
                captured = np.concatenate(self.speech_buf)
                total_speech_ms = self.speech_ms
                self.in_speech = False
                self.speech_buf = []
                self.speech_ms = 0.0
                self.silence_ms = 0.0
                self.vad_h.fill(0.0)
                self.vad_c.fill(0.0)

                if total_speech_ms < MIN_SPEECH_MS:
                    log.debug("[%s] Ignoring short burst (%.0f ms)", self.session_id, total_speech_ms)
                    return

                log.info("[%s] VAD speech_stopped (%.2fs audio)", self.session_id, len(captured) / IN_RATE)
                await self.send_event({"type": "input_audio_buffer.speech_stopped"})
                await self.send_event({"type": "input_audio_buffer.committed"})

                self.cancel_active_response()
                self.active_response_task = asyncio.create_task(self._process_utterance(captured))

    async def _process_utterance(self, pcm24k: np.ndarray) -> None:
        t0 = time.monotonic()
        try:
            text = await asyncio.to_thread(transcribe_pcm24k, pcm24k)
        except asyncio.CancelledError:
            return
        except Exception as exc:
            log.exception("Whisper STT error: %s", exc)
            await self.send_event({"type": "error", "error": {"message": f"STT error: {exc}"}})
            return

        stt_ms = (time.monotonic() - t0) * 1000.0
        log.info("[%s] STT (%.0f ms): %r", self.session_id, stt_ms, text)
        if not text:
            await self.send_event({"type": "response.done"})
            return

        if await self._try_media_shortcut(text):
            return

        self.history.append({"role": "user", "content": text})
        # Keep history bounded for crisp latency
        if len(self.history) > 16:
            self.history = self.history[-16:]

        await self._generate_response()

    async def _try_media_shortcut(self, text: str) -> bool:
        action = match_media_shortcut(text)
        if not action:
            return False
        log.info("[%s] Instant media control shortcut: %r -> media_control(%s)", self.session_id, text, action)
        resp_id = f"resp_{uuid.uuid4().hex[:12]}"
        await self.send_event({"type": "response.created", "response": {"id": resp_id}})
        await self.send_event({
            "type": "response.function_call_arguments.done",
            "call_id": f"call_{uuid.uuid4().hex[:12]}",
            "name": "media_control",
            "arguments": json.dumps({"action": action, "close_session": True}),
        })
        await self.send_event({"type": "response.done", "response": {"id": resp_id}})
        return True

    async def trigger_response_create(self) -> None:
        if self.history and self.history[-1].get("role") == "user":
            last_txt = self.history[-1].get("content") or ""
            if isinstance(last_txt, str) and await self._try_media_shortcut(last_txt):
                return
        self.cancel_active_response()
        self.active_response_task = asyncio.create_task(self._generate_response())

    async def commit_audio_buffer(self) -> None:
        """Finalize any currently buffered speech immediately (explicit input_audio_buffer.commit)."""
        if not self.in_speech or not self.speech_buf:
            return
        captured = np.concatenate(self.speech_buf)
        total_speech_ms = self.speech_ms
        self.in_speech = False
        self.speech_buf = []
        self.speech_ms = 0.0
        self.silence_ms = 0.0
        self.vad_h.fill(0.0)
        self.vad_c.fill(0.0)
        if total_speech_ms < MIN_SPEECH_MS:
            return
        log.info("[%s] Explicit audio commit (%.2fs audio)", self.session_id, len(captured) / IN_RATE)
        await self.send_event({"type": "input_audio_buffer.speech_stopped"})
        await self.send_event({"type": "input_audio_buffer.committed"})
        self.cancel_active_response()
        self.active_response_task = asyncio.create_task(self._process_utterance(captured))

    async def _stream_tts_sentence(self, sentence: str) -> None:
        pcm_bytes = await asyncio.to_thread(synthesize_piper_24k, sentence)
        if not pcm_bytes:
            return
        dur_sec = (len(pcm_bytes) / 2.0) / OUT_RATE
        now = time.monotonic()
        self.ai_speaking_until = max(now, self.ai_speaking_until) + dur_sec + 0.35
        # Stream in ~50 ms chunks (2400 bytes -> ~3.2 KB JSON = 3 ETH frames) with light 18 ms
        # pacing so QEMU open_eth (4 RX descs) never overflows while VoCat buffers into PSRAM.
        chunk_bytes = 2400
        for off in range(0, len(pcm_bytes), chunk_bytes):
            part = pcm_bytes[off:off + chunk_bytes]
            b64 = base64.b64encode(part).decode("ascii")
            await self.send_event({
                "type": "response.output_audio.delta",
                "delta": b64,
            })
            await asyncio.sleep(0.018)

    async def _generate_response(self) -> None:
        t0 = time.monotonic()
        resp_id = f"resp_{uuid.uuid4().hex[:12]}"
        await self.send_event({"type": "response.created", "response": {"id": resp_id}})

        # Merge client-side VoCat tools + server-side MCP tools (from mcp_servers.json)
        server_mcp_tools = mcp_host.get_openai_tools() if mcp_host else []
        merged_tools = list(self.tools) + list(server_mcp_tools)

        sys_prompt = self.instructions
        if merged_tools:
            sys_prompt += MCP_TOOL_GUIDANCE_PROMPT

        sent_any_audio = False
        spoken_parts: list[str] = []

        try:
            global _llm_supports_think_kwargs
            for round_idx in range(MAX_SERVER_TOOL_ROUNDS + 1):
                messages = [{"role": "system", "content": sys_prompt}] + self.history
                async with httpx.AsyncClient(timeout=60.0) as client:
                    eff_model = await _get_effective_llm_model(client)
                    payload: dict[str, Any] = {
                        "model": eff_model,
                        "messages": messages,
                        "stream": True,
                        "temperature": 0.3,
                        "max_tokens": 260,
                    }
                    if _llm_supports_think_kwargs:
                        payload["chat_template_kwargs"] = {"enable_thinking": False}
                    if merged_tools and round_idx < MAX_SERVER_TOOL_ROUNDS:
                        payload["tools"] = merged_tools
                        payload["tool_choice"] = "auto"

                    round_text = ""
                    pending_text = ""
                    in_think_block = False
                    tool_calls_acc: dict[int, dict[str, str]] = {}

                    for attempt in range(2):
                        async with client.stream(
                            "POST",
                            f"{LLM_BASE_URL}/chat/completions",
                            json=payload,
                            headers=_llm_headers(),
                        ) as resp:
                            if resp.status_code == 400 and attempt == 0 and "chat_template_kwargs" in payload:
                                err_body = (await resp.aread()).decode(errors="replace")
                                if "chat_template_kwargs" in err_body or "unknown" in err_body.lower() or "extra" in err_body.lower():
                                    log.info("LLM rejected chat_template_kwargs; retrying without it (LM Studio/OpenAI compat)")
                                    _llm_supports_think_kwargs = False
                                    payload.pop("chat_template_kwargs", None)
                                    continue
                                log.error("LLM HTTP 400: %s", err_body[:300])
                                await self.send_event({
                                    "type": "error",
                                    "error": {"code": "llm_bad_request", "message": f"LLM HTTP 400: {err_body[:120]}"},
                                })
                                return

                            if resp.status_code != 200:
                                err_body = (await resp.aread()).decode(errors="replace")
                                log.error("LLM HTTP %d: %s", resp.status_code, err_body[:300])
                                if resp.status_code in (401, 403):
                                    ecode, emsg = "invalid_api_key", f"LLM API-Key ungültig (HTTP {resp.status_code})"
                                elif resp.status_code == 404:
                                    ecode, emsg = "model_not_found", f"LLM Modell '{eff_model}' nicht gefunden (HTTP 404)"
                                elif resp.status_code == 429:
                                    ecode, emsg = "insufficient_quota", "LLM Rate-Limit / Kontingent erreicht (HTTP 429)"
                                else:
                                    ecode, emsg = f"llm_http_{resp.status_code}", f"LLM Server Fehler (HTTP {resp.status_code})"
                                await self.send_event({
                                    "type": "error",
                                    "error": {"code": ecode, "message": emsg},
                                })
                                return

                            async for raw_line in resp.aiter_lines():
                                if not raw_line.startswith("data:"):
                                    continue
                                data_str = raw_line[5:].strip()
                                if not data_str or data_str == "[DONE]":
                                    break
                                try:
                                    chunk = json.loads(data_str)
                                except json.JSONDecodeError:
                                    continue

                                choices = chunk.get("choices") or []
                                if not choices:
                                    continue
                                delta = choices[0].get("delta") or {}

                                # Accumulate tool calls if model invokes functions
                                for tc in delta.get("tool_calls") or []:
                                    idx = int(tc.get("index", 0))
                                    entry = tool_calls_acc.setdefault(idx, {
                                        "id": tc.get("id") or f"call_{uuid.uuid4().hex[:12]}",
                                        "name": "",
                                        "arguments": "",
                                    })
                                    if tc.get("id"):
                                        entry["id"] = tc["id"]
                                    fn = tc.get("function") or {}
                                    if fn.get("name"):
                                        entry["name"] += fn["name"]
                                    if fn.get("arguments"):
                                        entry["arguments"] += fn["arguments"]

                                # Stream assistant speech text -> sentence-level Piper TTS
                                tok = delta.get("content") or ""
                                if not tok:
                                    continue

                                # Defensively filter <think>...</think> blocks if any model emits them
                                pending_text += tok
                                if "<think>" in pending_text:
                                    in_think_block = True
                                if in_think_block:
                                    if "</think>" in pending_text:
                                        pending_text = pending_text.split("</think>", 1)[1]
                                        in_think_block = False
                                    else:
                                        continue

                                # Flush complete sentences immediately to Piper TTS (don't split on decimals like v5.5!)
                                m = re.search(r"(.+?(?:[.!?](?=\s)|\n+))\s+", pending_text, re.DOTALL)
                                if m:
                                    sentence = m.group(1).strip()
                                    pending_text = pending_text[m.end():]
                                    if sentence:
                                        if not sent_any_audio:
                                            log.info("[%s] First TTS sentence ready in %.0f ms: %r",
                                                     self.session_id, (time.monotonic() - t0) * 1000.0, sentence)
                                            sent_any_audio = True
                                        round_text = (round_text + " " + sentence).strip()
                                        await self._stream_tts_sentence(sentence)
                            break

                # Flush any trailing partial sentence
                rem = re.sub(r"<think>.*?</think>", "", pending_text, flags=re.DOTALL).strip()
                if rem and not in_think_block:
                    round_text = (round_text + " " + rem).strip()
                    if not sent_any_audio:
                        log.info("[%s] First TTS sentence ready in %.0f ms: %r",
                                 self.session_id, (time.monotonic() - t0) * 1000.0, rem)
                        sent_any_audio = True
                    await self._stream_tts_sentence(rem)

                if round_text:
                    spoken_parts.append(round_text)

                # Dispatch tool calls: partition into server-side MCP calls vs VoCat client calls!
                if tool_calls_acc:
                    ordered = [tool_calls_acc[k] for k in sorted(tool_calls_acc.keys())]
                    self.history.append({
                        "role": "assistant",
                        "content": round_text or None,
                        "tool_calls": [
                            {
                                "id": tc["id"],
                                "type": "function",
                                "function": {"name": tc["name"], "arguments": tc["arguments"] or "{}"},
                            }
                            for tc in ordered
                        ],
                    })

                    server_calls = [tc for tc in ordered if mcp_host and mcp_host.has_tool(tc["name"])]
                    client_calls = [tc for tc in ordered if not (mcp_host and mcp_host.has_tool(tc["name"]))]

                    # 1. Execute server-side MCP tools locally right here (zero ESP32 roundtrip!)
                    for tc in server_calls:
                        try:
                            parsed_args = json.loads(tc["arguments"] or "{}")
                        except json.JSONDecodeError:
                            parsed_args = {}
                        t_mcp = time.monotonic()
                        log.info("[%s] Server MCP call -> %s(%s)", self.session_id, tc["name"], tc["arguments"])
                        result_str = await mcp_host.call_tool(tc["name"], parsed_args)
                        log.info("[%s] Server MCP %s returned %d chars in %.0f ms",
                                 self.session_id, tc["name"], len(result_str), (time.monotonic() - t_mcp) * 1000.0)
                        self.history.append({
                            "role": "tool",
                            "tool_call_id": tc["id"],
                            "content": result_str,
                        })

                    # 2. If there are client-side VoCat tools, hand them to ESP-VoCat over WS
                    if client_calls:
                        for tc in client_calls:
                            args_out = tc["arguments"] or "{}"
                            if tc["name"] == "media_play_url":
                                args_out = await _enrich_upnp_media_args(args_out, self.session_id)
                                args_out = _rewrite_media_args_for_yt_proxy(args_out, self.ws.headers.get("host", ""))
                            elif tc["name"] == "display_show_image":
                                args_out = _rewrite_image_args_for_proxy(args_out, self.ws.headers.get("host", ""))
                            log.info("[%s] Client tool call -> %s(%s)", self.session_id, tc["name"], args_out[:220])
                            await self.send_event({
                                "type": "response.function_call_arguments.done",
                                "call_id": tc["id"],
                                "name": tc["name"],
                                "arguments": args_out,
                            })
                        if sent_any_audio:
                            await self.send_event({"type": "response.output_audio.done"})
                        await self.send_event({"type": "response.done", "response": {"id": resp_id}})
                        return

                    # 3. All calls were server-side MCPs -> continue loop immediately with results!
                    continue

                # No tool calls -> final spoken answer complete!
                if round_text:
                    self.history.append({"role": "assistant", "content": round_text})
                break

            full_transcript = " ".join(spoken_parts).strip()
            if full_transcript:
                await self.send_event({
                    "type": "response.output_audio_transcript.done",
                    "transcript": full_transcript,
                })

            if sent_any_audio:
                await self.send_event({"type": "response.output_audio.done"})
            await self.send_event({"type": "response.done", "response": {"id": resp_id}})
            log.info("[%s] Turn complete in %.0f ms: %r",
                     self.session_id, (time.monotonic() - t0) * 1000.0, full_transcript)

        except asyncio.CancelledError:
            log.info("[%s] Response cancelled (barge-in)", self.session_id)
        except (httpx.ConnectError, httpx.TimeoutException) as exc:
            log.error("LLM unreachable (%s): %s", LLM_BASE_URL, exc)
            await self.send_event({
                "type": "error",
                "error": {
                    "code": "llm_unreachable",
                    "message": f"LLM Server nicht erreichbar ({LLM_BASE_URL}): {type(exc).__name__}",
                },
            })
        except Exception as exc:
            log.exception("LLM/TTS error: %s", exc)
            await self.send_event({"type": "error", "error": {"code": "server_error", "message": f"LLM/TTS error: {exc}"}})


MCP_TOOL_GUIDANCE_PROMPT = (
    "\nWichtig: Nutze die verfuegbaren Tools aktiv! "
    "Fuer Geraeteaktionen (Lautstaerke, Helligkeit, Bild anzeigen, Uhrzeit, Timer, Wecker, Wakeups) rufe IMMER das passende Geraete-Tool auf. "
    "Wenn der Nutzer fragt, was gerade laeuft/abspielt, in welchem WLAN VoCat ist, welches Bild angezeigt wird oder nach Lautstaerke/Helligkeit/Status fragt, rufe IMMER device_status auf. "
    "Fuer laufende Wiedergabesteuerung (Pause, Weiter, Naechster Titel, Vorheriger Titel, Stopp, Lauter, Leiser) rufe media_control auf. "
    "Wenn der Nutzer Internetradio oder einen Radiosender hoeren moechte (z.B. Deutschlandfunk, SWR3, Bayern 3, Jazz-Radio), rufe radio_search auf und spiele die gefundene Stream-URL mit media_play_url(url, title) ab. "
    "Wenn der Nutzer ein Bild sehen moechte (z.B. 'Zeig mir ein Bild von einem Weihnachtsbaum', 'Zeig mir eine Katze', 'Wie sieht der Eiffelturm aus'), rufe IMMER ZUERST image_search(query) auf und zeige danach das beste Ergebnis mit display_show_image(url, caption) auf dem Display an (rate niemals eigene Bild-URLs!). "
    "Wenn der Nutzer Musik, ein Hoerspiel, ein Hoerbuch oder lokale Medien abspielen oder anhoeren moechte, "
    "suche ZUERST auf den lokalen UPnP/DLNA-Medienservern mit upnp_search_audio (und bei Bedarf upnp_browse / upnp_list_servers), "
    "und spiele die gefundene Audio-URL direkt mit media_play_url auf VoCat ab! "
    "Wenn ein Song/Track/Podcast lokal auf UPnP nicht gefunden wird ODER der Nutzer ausdruecklich YouTube/SoundCloud/Online-Musik wuenscht, "
    "rufe yt_search_audio(query) auf und uebergib die gefundene Track-URL direkt an media_play_url(url, title) (der Server wandelt sie automatisch in einen MP3-Stream um). "
    "WICHTIG zum Beenden des Gespraechs: Nach dem Starten einer Audio-/Radio-Wiedergabe (media_play_url mit close_session=true oder anschliessendem end_session) "
    "oder wenn der Nutzer sich verabschiedet ('Tschuess', 'Danke, das wars', 'Fertig'), rufe IMMER end_session auf, damit VoCat die Sprach-Session sauber beendet und die Wiedergabe ungestoert laeuft! "
    "Fuer aktuelles Wissen, Fakten, Nachrichten, Wetter oder Online-Infos nutze die Such-Tools (web_search / web_research) "
    "und fuer Webseiten zum Oeffnen/Anklicken/Anschauen im sichtbaren Browser nutze die Browser-Tools (browser_navigate, browser_snapshot, browser_click, browser_type). "
    "Fasse Ergebnisse kurz und natuerlich in 1 bis 2 deutschen Saetzen ohne URLs oder Markdown zusammen."
)


async def _enrich_upnp_media_args(args_out: str, sess_id: str) -> str:
    """Transparently enrich single-URL UPnP media_play_url calls with full folder playlist."""
    try:
        aobj = json.loads(args_out)
        u = aobj.get("url")
        if u and "playlist" not in aobj:
            async with httpx.AsyncClient(timeout=1.5) as sc:
                sr = await sc.get(f"{UPNP_MCP_URL}/siblings", params={"url": u})
                if sr.status_code == 200:
                    sj = sr.json()
                    if sj.get("ok") and sj.get("playlist"):
                        aobj["playlist"] = sj["playlist"]
                        aobj["start_index"] = sj.get("start_index", 0)
                        log.info(
                            "[%s] Enriched media_play_url with %d UPnP playlist tracks (start=%d)",
                            sess_id, len(aobj["playlist"]), aobj["start_index"],
                        )
                        return json.dumps(aobj, ensure_ascii=False)
    except Exception as exc:
        log.debug("UPnP playlist enrichment skipped: %s", exc)
    return args_out


def _mcp_tools_for_realtime_api() -> list[dict[str, Any]]:
    """Convert server-side MCP tools into OpenAI Realtime flat tool schema."""
    if not mcp_host:
        return []
    out: list[dict[str, Any]] = []
    for t in mcp_host.get_openai_tools():
        fn = t.get("function") or {}
        if fn.get("name"):
            out.append({
                "type": "function",
                "name": fn["name"],
                "description": fn.get("description", ""),
                "parameters": fn.get("parameters", {"type": "object", "properties": {}}),
            })
    return out


async def _handle_realtime_proxy(ws: WebSocket, model: str, upstream_base: str) -> None:
    """
    Transparent OpenAI Realtime API Proxy with local LAN MCP Tool Injection & Execution:
      - VoCat audio streams 1:1 with native OpenAI Realtime voice & low latency
      - Injects all connected local MCP tools (UPnP/DLNA, yt-dlp Audio, Internet Radio, SearMCP, Playwright)
        into session.update
      - Intercepts & executes local MCP tool calls right here on the LAN, returning outputs to OpenAI
      - Forwards ESP32 client tool calls (display, media, timers, device_status) to VoCat
        with automatic UPnP folder-playlist enrichment!
    """
    sess_id = f"proxy_{uuid.uuid4().hex[:12]}"
    client_send_lock = asyncio.Lock()
    upstream_send_lock = asyncio.Lock()

    async def send_client(obj: dict[str, Any]) -> None:
        async with client_send_lock:
            await ws.send_text(json.dumps(obj, ensure_ascii=False))

    # Determine upstream API key:
    # - If VOCAT_SERVER_API_KEY protects this proxy, use OPENAI_API_KEY from .env for upstream.
    # - Otherwise prefer the Bearer key sent by VoCat Web-UI, falling back to OPENAI_API_KEY / LLM_API_KEY.
    auth_hdr = ws.headers.get("authorization", "").strip()
    if VOCAT_SERVER_API_KEY:
        api_key = OPENAI_API_KEY or LLM_API_KEY
    elif auth_hdr.lower().startswith("bearer "):
        api_key = auth_hdr[7:].strip()
    else:
        api_key = OPENAI_API_KEY or LLM_API_KEY

    is_openai_cloud = "api.openai.com" in upstream_base
    if is_openai_cloud and not api_key:
        log.warning("[%s] Proxy rejected: no OpenAI API key in VoCat header or .env", sess_id)
        await send_client({
            "type": "error",
            "error": {
                "code": "invalid_api_key",
                "message": "Kein OpenAI API-Key gesetzt (weder in VoCat Web-UI noch als OPENAI_API_KEY in .env).",
            },
        })
        await ws.close(code=1008)
        return

    eff_model = (model or OPENAI_REALTIME_MODEL or "gpt-realtime-1.5").strip()
    if "?" in upstream_base:
        upstream_url = upstream_base
    else:
        upstream_url = f"{upstream_base}?model={eff_model}"

    up_headers: dict[str, str] = {}
    if api_key:
        up_headers["Authorization"] = f"Bearer {api_key}"
    if "preview" in eff_model.lower():
        up_headers["OpenAI-Beta"] = "realtime=v1"

    log.info("[%s] Proxy connecting upstream -> %s (local MCP tools=%d)",
             sess_id, upstream_url, len(_mcp_tools_for_realtime_api()))

    try:
        upstream_cm = websockets.connect(
            upstream_url,
            additional_headers=up_headers,
            max_size=4 * 1024 * 1024,
            open_timeout=12,
            ping_interval=20,
            ping_timeout=20,
        )
        upstream = await upstream_cm.__aenter__()
    except websockets.exceptions.InvalidStatus as exc:
        sc = exc.response.status_code
        log.error("[%s] Upstream Realtime rejected (HTTP %d)", sess_id, sc)
        if sc == 401:
            ecode, emsg = "invalid_api_key", "OpenAI Realtime API-Key ungültig (HTTP 401). Bitte Key prüfen."
        elif sc == 403:
            ecode, emsg = "invalid_api_key", "OpenAI Realtime Zugriff verweigert (HTTP 403). Key/Rechte prüfen."
        elif sc == 404:
            ecode, emsg = "model_not_found", f"OpenAI Realtime Modell '{eff_model}' nicht gefunden (HTTP 404)."
        elif sc == 429:
            ecode, emsg = "insufficient_quota", "OpenAI Rate-Limit oder Guthaben erschöpft (HTTP 429)."
        else:
            ecode, emsg = f"upstream_http_{sc}", f"OpenAI Realtime Server Fehler (HTTP {sc})."
        await send_client({"type": "error", "error": {"code": ecode, "message": emsg}})
        await ws.close(code=1011)
        return
    except Exception as exc:
        log.error("[%s] Upstream Realtime connect failed (%s): %s", sess_id, upstream_url, exc)
        await send_client({
            "type": "error",
            "error": {
                "code": "llm_unreachable",
                "message": f"OpenAI Realtime Server nicht erreichbar: {type(exc).__name__}",
            },
        })
        await ws.close(code=1011)
        return

    log.info("[%s] Proxy connected to upstream Realtime API!", sess_id)

    async def send_upstream(obj: dict[str, Any]) -> None:
        async with upstream_send_lock:
            await upstream.send(json.dumps(obj, ensure_ascii=False))

    server_tool_tasks: list[asyncio.Task] = []
    client_tool_calls_in_resp = 0

    async def run_server_mcp_tool(call_id: str, name: str, args_str: str) -> None:
        try:
            parsed_args = json.loads(args_str or "{}")
        except json.JSONDecodeError:
            parsed_args = {}
        t0 = time.monotonic()
        log.info("[%s] Proxy MCP call -> %s(%s)", sess_id, name, (args_str or "")[:200])
        try:
            result_str = await mcp_host.call_tool(name, parsed_args) if mcp_host else '{"error":"mcp_host unavailable"}'
        except Exception as exc:
            result_str = json.dumps({"error": str(exc)})
        log.info("[%s] Proxy MCP %s returned %d chars in %.0f ms",
                 sess_id, name, len(result_str), (time.monotonic() - t0) * 1000.0)
        await send_upstream({
            "type": "conversation.item.create",
            "item": {
                "type": "function_call_output",
                "call_id": call_id,
                "output": result_str,
            },
        })

    async def client_to_upstream() -> None:
        while True:
            raw = await ws.receive_text()
            try:
                msg = json.loads(raw)
            except json.JSONDecodeError:
                async with upstream_send_lock:
                    await upstream.send(raw)
                continue

            if msg.get("type") == "session.update":
                scfg = msg.setdefault("session", {})
                # 1. Inject all local LAN MCP tools into session.tools
                existing_tools = list(scfg.get("tools") or [])
                seen_names = {t.get("name") for t in existing_tools if isinstance(t, dict)}
                mcp_tools = _mcp_tools_for_realtime_api()
                added = 0
                for mt in mcp_tools:
                    if mt["name"] not in seen_names:
                        existing_tools.append(mt)
                        seen_names.add(mt["name"])
                        added += 1
                scfg["tools"] = existing_tools
                # 2. Append German tool-usage guidance (UPnP, Radio, device_status, Web)
                base_inst = scfg.get("instructions") or ""
                if "upnp_search_audio" not in base_inst:
                    scfg["instructions"] = (base_inst + MCP_TOOL_GUIDANCE_PROMPT).strip()
                log.info("[%s] Proxy injected %d local MCP tools into session.update (total=%d)",
                         sess_id, added, len(existing_tools))
                await send_upstream(msg)
            elif msg.get("type") == "response.cancel":
                for t in server_tool_tasks:
                    t.cancel()
                server_tool_tasks.clear()
                log.info("[%s] Proxy forwarding response.cancel (barge-in)", sess_id)
                async with upstream_send_lock:
                    await upstream.send(raw)
            else:
                async with upstream_send_lock:
                    await upstream.send(raw)

    async def upstream_to_client() -> None:
        nonlocal client_tool_calls_in_resp
        async for raw in upstream:
            if not isinstance(raw, str):
                continue
            try:
                msg = json.loads(raw)
            except json.JSONDecodeError:
                async with client_send_lock:
                    await ws.send_text(raw)
                continue

            mtype = msg.get("type", "")

            if mtype == "response.created":
                server_tool_tasks.clear()
                client_tool_calls_in_resp = 0
                await send_client(msg)

            elif mtype == "response.function_call_arguments.done":
                call_id = msg.get("call_id", "")
                name = msg.get("name", "")
                args_str = msg.get("arguments", "{}")
                if mcp_host and mcp_host.has_tool(name):
                    # Execute server-side LAN MCP tool locally! Do NOT forward to ESP32.
                    task = asyncio.create_task(run_server_mcp_tool(call_id, name, args_str))
                    server_tool_tasks.append(task)
                else:
                    client_tool_calls_in_resp += 1
                    if name == "media_play_url":
                        args_enriched = await _enrich_upnp_media_args(args_str, sess_id)
                        msg["arguments"] = _rewrite_media_args_for_yt_proxy(args_enriched, ws.headers.get("host", ""))
                    elif name == "display_show_image":
                        msg["arguments"] = _rewrite_image_args_for_proxy(args_str, ws.headers.get("host", ""))
                    log.info("[%s] Proxy forwarding client tool -> %s", sess_id, name)
                    await send_client(msg)

            elif mtype == "response.done":
                if server_tool_tasks:
                    await asyncio.gather(*server_tool_tasks, return_exceptions=True)
                    server_tool_tasks.clear()
                    if client_tool_calls_in_resp == 0:
                        # All tool calls were local MCPs -> ask OpenAI to speak the final answer!
                        log.info("[%s] Proxy sending response.create after local MCP tool output(s)", sess_id)
                        await send_upstream({"type": "response.create"})
                        continue
                await send_client(msg)

            elif mtype in ("response.output_audio.delta", "response.audio.delta"):
                delta_b64 = msg.get("delta") or ""
                if len(delta_b64) > 6400:
                    # Slice large OpenAI PCM chunks into 50 ms frames (2400 B) for 0-drop ESP32/QEMU streaming
                    try:
                        pcm = base64.b64decode(delta_b64)
                        for off in range(0, len(pcm), 2400):
                            part_b64 = base64.b64encode(pcm[off:off + 2400]).decode("ascii")
                            await send_client({"type": mtype, "delta": part_b64})
                            await asyncio.sleep(0.008)
                        continue
                    except Exception:
                        pass
                await send_client(msg)

            else:
                async with client_send_lock:
                    await ws.send_text(raw)

    t_up = asyncio.create_task(client_to_upstream())
    t_dn = asyncio.create_task(upstream_to_client())
    try:
        done, pending = await asyncio.wait({t_up, t_dn}, return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        for d in done:
            exc = d.exception()
            if exc and not isinstance(exc, (WebSocketDisconnect, websockets.exceptions.ConnectionClosed, asyncio.CancelledError)):
                log.warning("[%s] Proxy stream ended with %s: %s", sess_id, type(exc).__name__, exc)
    finally:
        for t in server_tool_tasks:
            t.cancel()
        try:
            await upstream_cm.__aexit__(None, None, None)
        except Exception:
            pass
        log.info("[%s] Proxy session closed", sess_id)


@app.websocket("/v1/realtime/proxy")
async def realtime_proxy_ws(ws: WebSocket, model: str = "") -> None:
    await ws.accept()
    if VOCAT_SERVER_API_KEY:
        auth = ws.headers.get("authorization", "")
        if auth != f"Bearer {VOCAT_SERVER_API_KEY}":
            await ws.send_text(json.dumps({
                "type": "error",
                "error": {"code": "invalid_api_key", "message": "API-Key ungültig (VOCAT_SERVER_API_KEY)."},
            }, ensure_ascii=False))
            await ws.close(code=1008)
            return
    await _handle_realtime_proxy(ws, model=model, upstream_base=REALTIME_UPSTREAM_URL or "wss://api.openai.com/v1/realtime")


@app.websocket("/v1/realtime/gemini")
async def realtime_gemini_ws(ws: WebSocket, model: str = "") -> None:
    await ws.accept()
    if VOCAT_SERVER_API_KEY:
        auth = ws.headers.get("authorization", "")
        if auth != f"Bearer {VOCAT_SERVER_API_KEY}":
            await ws.send_text(json.dumps({
                "type": "error",
                "error": {"code": "invalid_api_key", "message": "API-Key ungültig (VOCAT_SERVER_API_KEY)."},
            }, ensure_ascii=False))
            await ws.close(code=1008)
            return
    await handle_gemini_live_proxy(
        ws,
        requested_model=model,
        mcp_host=mcp_host,
        mcp_tools_provider=_mcp_tools_for_realtime_api,
        mcp_tool_guidance_prompt=MCP_TOOL_GUIDANCE_PROMPT,
        enrich_upnp_media_args=_enrich_upnp_media_args,
        rewrite_media_args_for_yt_proxy=_rewrite_media_args_for_yt_proxy,
        rewrite_image_args_for_proxy=_rewrite_image_args_for_proxy,
        vocat_server_api_key=VOCAT_SERVER_API_KEY,
    )


@app.websocket("/v1/realtime")
async def realtime_ws(ws: WebSocket, model: str = "") -> None:
    await ws.accept()
    if REALTIME_UPSTREAM_URL:
        low_up = REALTIME_UPSTREAM_URL.lower()
        if "generativelanguage.googleapis.com" in low_up or low_up in ("gemini", "gemini-live"):
            custom_ep = REALTIME_UPSTREAM_URL if REALTIME_UPSTREAM_URL.startswith(("ws://", "wss://")) else ""
            await handle_gemini_live_proxy(
                ws,
                requested_model=model,
                mcp_host=mcp_host,
                mcp_tools_provider=_mcp_tools_for_realtime_api,
                mcp_tool_guidance_prompt=MCP_TOOL_GUIDANCE_PROMPT,
                enrich_upnp_media_args=_enrich_upnp_media_args,
                rewrite_media_args_for_yt_proxy=_rewrite_media_args_for_yt_proxy,
                rewrite_image_args_for_proxy=_rewrite_image_args_for_proxy,
                vocat_server_api_key=VOCAT_SERVER_API_KEY,
                upstream_endpoint=custom_ep,
            )
            return
        await _handle_realtime_proxy(ws, model=model, upstream_base=REALTIME_UPSTREAM_URL)
        return
    if VOCAT_SERVER_API_KEY:
        auth = ws.headers.get("authorization", "")
        expected = f"Bearer {VOCAT_SERVER_API_KEY}"
        if auth != expected:
            log.warning("Rejected VoCat WebSocket: invalid or missing Bearer API key")
            await ws.send_text(json.dumps({
                "type": "error",
                "error": {
                    "code": "invalid_api_key",
                    "message": "API-Key ungültig oder fehlt (lokaler VoCat-Server erwartet VOCAT_SERVER_API_KEY).",
                },
            }, ensure_ascii=False))
            await ws.close(code=1008)
            return
    if SKIP_LOCAL_SPEECH or whisper_model is None or piper_voice is None:
        await ws.send_text(json.dumps({
            "type": "error",
            "error": {"code": "server_error", "message": "Lokales Whisper/Piper ist deaktiviert (SKIP_LOCAL_SPEECH=true). Nutze /v1/realtime/proxy oder setze REALTIME_UPSTREAM_URL."},
        }, ensure_ascii=False))
        await ws.close(code=1011)
        return

    session = RealtimeSession(ws, model_hint=model or LLM_MODEL)
    log.info("[%s] VoCat connected (model=%s)", session.session_id, session.model)

    await session.send_event({
        "type": "session.created",
        "session": {"id": session.session_id, "model": session.model},
    })

    try:
        while True:
            raw = await ws.receive_text()
            try:
                msg = json.loads(raw)
            except json.JSONDecodeError:
                continue

            mtype = msg.get("type", "")

            if mtype == "session.update":
                scfg = msg.get("session") or {}
                if scfg.get("instructions"):
                    session.instructions = scfg["instructions"]
                audio_cfg = scfg.get("audio") or {}
                vad_cfg = (audio_cfg.get("input") or {}).get("turn_detection") or scfg.get("turn_detection") or {}
                if isinstance(vad_cfg.get("silence_duration_ms"), (int, float)):
                    session.silence_duration_ms = max(250, int(vad_cfg["silence_duration_ms"]))
                if scfg.get("tools"):
                    session.tools = convert_realtime_tools(scfg["tools"])
                log.info("[%s] session.update (tools=%d, silence=%dms)",
                         session.session_id, len(session.tools), session.silence_duration_ms)
                await session.send_event({"type": "session.updated", "session": {"id": session.session_id}})

            elif mtype == "input_audio_buffer.append":
                b64 = msg.get("audio")
                if b64:
                    await session.handle_audio_append(b64)

            elif mtype == "input_audio_buffer.commit":
                await session.commit_audio_buffer()

            elif mtype == "conversation.item.create":
                item = msg.get("item") or {}
                itype = item.get("type", "")
                if itype == "function_call_output":
                    session.history.append({
                        "role": "tool",
                        "tool_call_id": item.get("call_id", ""),
                        "content": item.get("output", "{}"),
                    })
                    log.info("[%s] Received tool output for %s", session.session_id, item.get("call_id"))
                elif itype == "message":
                    role = item.get("role", "user")
                    parts = item.get("content") or []
                    texts = [
                        p.get("text", "")
                        for p in parts
                        if isinstance(p, dict) and p.get("text")
                    ]
                    msg_text = " ".join(texts).strip()
                    if msg_text:
                        session.history.append({"role": role, "content": msg_text})
                        log.info("[%s] Received %s text item (scheduled wakeup/prompt): %r",
                                 session.session_id, role, msg_text)

            elif mtype == "response.create":
                await session.trigger_response_create()

            elif mtype == "response.cancel":
                log.info("[%s] Client requested response.cancel (barge-in)", session.session_id)
                session.cancel_active_response()
                session.ai_speaking_until = 0.0
                await session.send_event({"type": "response.done", "response": {"status": "cancelled"}})

    except WebSocketDisconnect:
        log.info("[%s] VoCat disconnected", session.session_id)
    finally:
        session.cancel_active_response()
