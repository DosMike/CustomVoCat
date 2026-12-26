#!/usr/bin/env python3
"""
yt-dlp Audio Search & 24h Self-Expiring MP3 Stream Cache for CustomVoCat.

Allows VoCat to search and play audio from YouTube, SoundCloud, ARD Audiothek,
Bandcamp, Mixcloud, Podcasts, etc. via a lightweight server-side MP3 proxy stream
without needing a headless browser.

Cache guarantees:
  - Cached MP3 files are strictly deleted after YT_CACHE_TTL_HOURS (default 24h)
    based on download time (never extended on cache hit).
  - Total cache size is capped at YT_CACHE_MAX_MB (default 512 MB, oldest evicted first).
  - Aborted/incomplete .part files are deleted immediately on client disconnect or
    cleaned up after 30 minutes.
"""

from __future__ import annotations

import hashlib
import logging
import os
import re
import time
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

log = logging.getLogger("vocat_yt_audio")

YT_CACHE_DIR = Path(os.environ.get("YT_CACHE_DIR", "/root/.cache/yt-audio"))
YT_CACHE_TTL_HOURS = max(0.25, float(os.environ.get("YT_CACHE_TTL_HOURS", "24")))
YT_CACHE_MAX_MB = max(32, int(os.environ.get("YT_CACHE_MAX_MB", "512")))
YT_AUDIO_BITRATE = os.environ.get("YT_AUDIO_BITRATE", "128k").strip() or "128k"
YT_MAX_DURATION_SEC = int(os.environ.get("YT_MAX_DURATION_SEC", "10800"))
YT_COOKIES_FILE = os.environ.get("YT_COOKIES_FILE", "").strip()

_YTDLP_HOST_SUFFIXES = (
    "youtube.com",
    "youtu.be",
    "soundcloud.com",
    "ardaudiothek.de",
    "bandcamp.com",
    "mixcloud.com",
    "vimeo.com",
    "dailymotion.com",
    "twitch.tv",
    "hearthis.at",
)

_DIRECT_AUDIO_EXTS = (".mp3", ".wav", ".ogg", ".opus", ".flac", ".aac", ".m4a", ".m3u", ".m3u8", ".pls")


def _resolve_cookies_path() -> str | None:
    for cand in (YT_COOKIES_FILE, "/root/.cache/yt-cookies.txt"):
        if cand and os.path.isfile(cand):
            return cand
    return None


def normalize_yt_url(url: str) -> str:
    u = (url or "").strip()
    if u.startswith("ytdlp:"):
        u = u[6:].strip()
    return u


def is_ytdlp_url(url: str) -> bool:
    """Return True if url should be resolved & transcoded via /yt-audio instead of direct ESP32 fetch."""
    u = (url or "").strip()
    if not u:
        return False
    if u.startswith("ytdlp:"):
        return True
    if "/yt-audio" in u:
        return False
    try:
        parsed = urlparse(u)
    except Exception:
        return False
    if parsed.scheme not in ("http", "https"):
        return False
    host = (parsed.hostname or "").lower()
    if not host:
        return False
    # Never intercept local/LAN/UPnP addresses
    if host in ("localhost", "127.0.0.1") or host.startswith(("192.168.", "10.", "172.")):
        return False
    path_low = (parsed.path or "").lower()
    if any(path_low.endswith(ext) for ext in _DIRECT_AUDIO_EXTS):
        return False
    return any(host == dom or host.endswith("." + dom) for dom in _YTDLP_HOST_SUFFIXES)


def cache_key_for_url(url: str) -> str:
    norm = normalize_yt_url(url)
    return hashlib.sha256(norm.encode("utf-8")).hexdigest()[:24]


def cache_path_for_url(url: str) -> Path:
    YT_CACHE_DIR.mkdir(parents=True, exist_ok=True)
    return YT_CACHE_DIR / f"{cache_key_for_url(url)}.mp3"


def get_valid_cached_mp3(url: str) -> Path | None:
    """Return cached MP3 Path if present and strictly younger than YT_CACHE_TTL_HOURS."""
    p = cache_path_for_url(url)
    if not p.is_file():
        return None
    try:
        st = p.stat()
        age_sec = time.time() - st.st_mtime
        if age_sec > YT_CACHE_TTL_HOURS * 3600.0 or st.st_size < 4096:
            p.unlink(missing_ok=True)
            return None
        return p
    except OSError:
        return None


def cleanup_yt_cache() -> dict[str, Any]:
    """Delete expired MP3s (> YT_CACHE_TTL_HOURS), stale .part files, and enforce YT_CACHE_MAX_MB."""
    YT_CACHE_DIR.mkdir(parents=True, exist_ok=True)
    now = time.time()
    max_age_sec = YT_CACHE_TTL_HOURS * 3600.0
    max_bytes = YT_CACHE_MAX_MB * 1024 * 1024

    removed_expired = 0
    removed_parts = 0
    removed_lru = 0
    kept: list[tuple[float, int, Path]] = []

    for entry in YT_CACHE_DIR.iterdir():
        if not entry.is_file():
            continue
        try:
            st = entry.stat()
        except OSError:
            continue
        age = now - st.st_mtime
        if entry.name.endswith(".part"):
            if age > 1800.0:  # orphaned partial file older than 30 min
                entry.unlink(missing_ok=True)
                removed_parts += 1
            continue
        if entry.suffix.lower() != ".mp3":
            continue
        if age > max_age_sec or st.st_size < 4096:
            entry.unlink(missing_ok=True)
            removed_expired += 1
            continue
        kept.append((st.st_mtime, st.st_size, entry))

    total_bytes = sum(sz for _, sz, _ in kept)
    if total_bytes > max_bytes:
        # Evict oldest files first until within cap
        kept.sort(key=lambda item: item[0])
        remaining: list[tuple[float, int, Path]] = []
        for mtime, sz, path in kept:
            if total_bytes > max_bytes:
                path.unlink(missing_ok=True)
                total_bytes -= sz
                removed_lru += 1
            else:
                remaining.append((mtime, sz, path))
        kept = remaining

    if removed_expired or removed_parts or removed_lru:
        log.info(
            "YT cache cleanup: removed %d expired (>%.1fh), %d stale .part, %d over-cap; remaining %d files (%.1f MB)",
            removed_expired, YT_CACHE_TTL_HOURS, removed_parts, removed_lru,
            len(kept), total_bytes / (1024.0 * 1024.0),
        )
    return {
        "removed_expired": removed_expired,
        "removed_parts": removed_parts,
        "removed_lru": removed_lru,
        "files": len(kept),
        "size_mb": round(total_bytes / (1024.0 * 1024.0), 2),
        "ttl_hours": YT_CACHE_TTL_HOURS,
        "max_mb": YT_CACHE_MAX_MB,
    }


def cache_stats() -> dict[str, Any]:
    if not YT_CACHE_DIR.exists():
        return {"files": 0, "size_mb": 0.0, "ttl_hours": YT_CACHE_TTL_HOURS, "max_mb": YT_CACHE_MAX_MB}
    files = 0
    total_bytes = 0
    for entry in YT_CACHE_DIR.iterdir():
        if entry.is_file() and entry.suffix.lower() == ".mp3":
            try:
                total_bytes += entry.stat().st_size
                files += 1
            except OSError:
                pass
    return {
        "files": files,
        "size_mb": round(total_bytes / (1024.0 * 1024.0), 2),
        "ttl_hours": YT_CACHE_TTL_HOURS,
        "max_mb": YT_CACHE_MAX_MB,
    }


def _build_entry_url(entry: dict[str, Any], source: str) -> str:
    u = entry.get("webpage_url") or entry.get("original_url") or entry.get("url") or ""
    if u.startswith(("http://", "https://")):
        return u
    vid = entry.get("id") or u
    if vid and source == "youtube":
        return f"https://www.youtube.com/watch?v={vid}"
    return u


def _format_duration(sec: Any) -> str:
    try:
        s = int(round(float(sec)))
    except Exception:
        return ""
    if s <= 0:
        return ""
    m, r = divmod(s, 60)
    h, m = divmod(m, 60)
    return f"{h}:{m:02d}:{r:02d}" if h else f"{m}:{r:02d}"


def search_yt_audio(query: str, source: str = "youtube", limit: int = 5) -> dict[str, Any]:
    """Fast metadata search via yt-dlp (YouTube, SoundCloud, or direct URL/playlist)."""
    q = (query or "").strip()
    if not q:
        return {"ok": False, "error": "Bitte Suchbegriff oder URL angeben."}

    try:
        import yt_dlp
    except ImportError:
        return {"ok": False, "error": "yt-dlp ist im Server-Image nicht installiert."}

    src = (source or "youtube").strip().lower()
    lim = max(1, min(10, int(limit or 5)))

    is_url = q.startswith(("http://", "https://"))
    if is_url:
        target = q
    elif src == "soundcloud":
        target = f"scsearch{lim}:{q}"
    else:
        src = "youtube"
        target = f"ytsearch{lim + 2}:{q}"

    ydl_opts: dict[str, Any] = {
        "quiet": True,
        "no_warnings": True,
        "skip_download": True,
        "extract_flat": "in_playlist",
        "socket_timeout": 12,
        "playlistend": lim + 2,
    }
    cookies = _resolve_cookies_path()
    if cookies:
        ydl_opts["cookiefile"] = cookies

    try:
        with yt_dlp.YoutubeDL(ydl_opts) as ydl:
            info = ydl.extract_info(target, download=False)
    except Exception as exc:
        return {"ok": False, "error": f"yt-dlp Suche fehlgeschlagen: {exc}"}

    raw_entries = info.get("entries") if isinstance(info, dict) and "entries" in info else [info]
    tracks: list[dict[str, Any]] = []
    for ent in raw_entries or []:
        if not isinstance(ent, dict):
            continue
        live_status = str(ent.get("live_status") or "").lower()
        if live_status in ("is_upcoming", "post_live"):
            continue
        dur = ent.get("duration")
        if dur is not None:
            try:
                if float(dur) > YT_MAX_DURATION_SEC:
                    continue
            except Exception:
                pass
        url = _build_entry_url(ent, src)
        if not url.startswith(("http://", "https://")):
            continue
        title = str(ent.get("title") or "").strip()
        if not title or title.lower() in ("[deleted video]", "[private video]"):
            continue
        artist = str(ent.get("uploader") or ent.get("channel") or ent.get("artist") or "").strip()
        item: dict[str, Any] = {
            "title": title,
            "artist": artist,
            "url": url,
        }
        dstr = _format_duration(dur)
        if dstr:
            item["duration"] = dstr
        tracks.append(item)
        if len(tracks) >= lim:
            break

    return {
        "ok": True,
        "source": src if not is_url else "url",
        "query": q,
        "tracks": tracks,
        "hint": "Spiele die gewuenschte Track-URL direkt mit media_play_url(url, title) ab — der Server streamt sie automatisch als MP3 an VoCat.",
    }


def resolve_audio_stream(url: str) -> dict[str, Any]:
    """Resolve a yt-dlp supported URL into a direct playable audio URL + HTTP headers."""
    import yt_dlp

    norm = normalize_yt_url(url)
    cookies = _resolve_cookies_path()

    # Use yt-dlp's built-in default clients first (e.g. visionos/m3u8/etc.), fall back only on error
    attempts: list[dict[str, Any]] = [
        {},
        {"extractor_args": {"youtube": {"player_client": ["ios", "tv_embedded", "web"]}}},
    ]
    last_exc: Exception | None = None
    for extra in attempts:
        ydl_opts: dict[str, Any] = {
            "quiet": True,
            "no_warnings": True,
            "skip_download": True,
            "noplaylist": True,
            "format": "bestaudio[ext=m4a]/bestaudio/best",
            "socket_timeout": 15,
            **extra,
        }
        if cookies:
            ydl_opts["cookiefile"] = cookies
        try:
            with yt_dlp.YoutubeDL(ydl_opts) as ydl:
                info = ydl.extract_info(norm, download=False)
            if isinstance(info, dict) and info.get("entries"):
                info = next((e for e in info["entries"] if isinstance(e, dict)), None)
            if not isinstance(info, dict):
                raise RuntimeError("No playable media info returned")
            stream_url = info.get("url")
            if not stream_url:
                # Pick best audio format manually if top-level url is absent
                fmts = [f for f in (info.get("formats") or []) if f.get("url") and f.get("acodec") not in (None, "none")]
                if fmts:
                    fmts.sort(key=lambda f: (f.get("vcodec") in (None, "none"), f.get("abr") or 0), reverse=True)
                    stream_url = fmts[0]["url"]
            if not stream_url:
                raise RuntimeError("Could not extract audio stream URL")
            headers = dict(info.get("http_headers") or {})
            return {
                "stream_url": stream_url,
                "headers": headers,
                "title": str(info.get("title") or "").strip(),
                "duration": info.get("duration"),
                "is_live": bool(info.get("is_live")),
            }
        except Exception as exc:
            last_exc = exc
            log.debug("yt-dlp extract attempt failed (%s): %s", extra, exc)

    raise RuntimeError(f"yt-dlp extraction failed for {norm}: {last_exc}")


def format_ffmpeg_headers(headers: dict[str, str]) -> str:
    """Format HTTP headers for ffmpeg -headers option (CRLF-delimited)."""
    lines = []
    for k, v in (headers or {}).items():
        ks = re.sub(r"[\r\n:]", "", str(k)).strip()
        vs = re.sub(r"[\r\n]", "", str(v)).strip()
        if ks and vs:
            lines.append(f"{ks}: {vs}")
    return ("\r\n".join(lines) + "\r\n") if lines else ""
