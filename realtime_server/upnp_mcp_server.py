#!/usr/bin/env python3
"""
Standalone Host-side UPnP / DLNA MediaServer MCP Server (Streamable HTTP JSON-RPC 2.0).

Runs on the LAN host (e.g. http://172.17.0.1:8932/mcp) so SSDP multicast discovery
finds local UPnP/DLNA MediaServers (such as Synology NAS, MiniDLNA, Plex, Jellyfin)
and exposes voice-friendly browse/search tools to CustomVoCat's Realtime server.

Zero external dependencies — pure Python 3 stdlib!
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import logging
import re
import socket
import threading
import time
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] upnp_mcp: %(message)s",
)
log = logging.getLogger("upnp_mcp")

SSDP_MCAST = "239.255.255.250"
SSDP_PORT = 1900
PROTOCOL_VERSION = "2025-03-26"


def _norm_compact(s: str) -> str:
    """Normalize German text for fuzzy folder/title matching:
    'Perry Rhodan Silberband 1' <-> 'PerryRhodan/Silberband01'
    'Hörbuch' <-> 'Hoerbuch'
    """
    t = (s or "").lower()
    t = t.replace("ä", "ae").replace("ö", "oe").replace("ü", "ue").replace("ß", "ss")
    # Strip leading zeros inside numbers so Silberband01 matches Silberband 1
    t = re.sub(r"(?<!\d)0+(\d)", r"\1", t)
    return re.sub(r"[^a-z0-9]+", "", t)


def _norm_tokens(s: str) -> list[str]:
    t = (s or "").lower()
    t = t.replace("ä", "ae").replace("ö", "oe").replace("ü", "ue").replace("ß", "ss")
    t = re.sub(r"(?<!\d)0+(\d)", r"\1", t)
    # Split camelCase too (PerryRhodan -> perry rhodan)
    raw = (s or "")
    raw = raw.replace("ä", "ae").replace("ö", "oe").replace("ü", "ue").replace("ß", "ss")
    raw = raw.replace("Ä", "Ae").replace("Ö", "Oe").replace("Ü", "Ue")
    raw = re.sub(r"([a-z])([A-Z])", r"\1 \2", raw)
    raw = re.sub(r"([a-zA-Z])(\d)", r"\1 \2", raw)
    raw = re.sub(r"(\d)([a-zA-Z])", r"\1 \2", raw).lower()
    raw = re.sub(r"(?<!\d)0+(\d)", r"\1", raw)
    toks = [w for w in re.split(r"[^a-z0-9]+", raw) if w]
    return toks


def _extract_mime(protocol_info: str) -> str:
    parts = (protocol_info or "").split(":")
    if len(parts) >= 3:
        return parts[2].lower()
    return ""


def _is_playable_audio(mime: str, url: str) -> bool:
    u = (url or "").lower()
    if mime.startswith("audio/"):
        return True
    return any(u.endswith(ext) for ext in (".mp3", ".wav", ".flac", ".ogg", ".m4a", ".aac"))


def _audio_score(mime: str, url: str) -> int:
    """Prefer MP3 and WAV since ESP-VoCat decodes them natively."""
    u = (url or "").lower()
    if "mpeg" in mime or u.endswith(".mp3"):
        return 3
    if "wav" in mime or u.endswith(".wav"):
        return 2
    return 1


@dataclass
class UPnPItem:
    is_container: bool
    object_id: str
    title: str
    path: str = ""
    upnp_class: str = ""
    artist: str = ""
    album: str = ""
    mime: str = ""
    url: str = ""
    duration: str = ""
    child_count: int = 0


@dataclass
class UPnPServer:
    udn: str
    name: str
    location: str
    control_url: str
    search_caps: str = ""
    last_seen: float = 0.0
    index_built_at: float = 0.0
    index_entries: list[UPnPItem] = field(default_factory=list)
    index_norm: list[tuple[str, frozenset[str]]] = field(default_factory=list)
    music_root_id: str = "0"
    folder_root_id: str = ""
    all_tracks_id: str = ""
    track_index: list[tuple[str, str, str, str, str, str]] = field(default_factory=list)
    track_index_built_at: float = 0.0
    track_index_building: bool = False


class UPnPRegistry:
    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._servers: dict[str, UPnPServer] = {}
        self._url_to_parent: dict[str, tuple[str, str]] = {}
        self._last_discovery = 0.0

    def _soap_call(self, control_url: str, action: str, inner_xml: str, timeout: float = 8.0) -> str:
        envelope = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
            's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
            f'<s:Body><u:{action} xmlns:u="urn:schemas-upnp-org:service:ContentDirectory:1">'
            f"{inner_xml}</u:{action}></s:Body></s:Envelope>"
        ).encode("utf-8")
        req = urllib.request.Request(
            control_url,
            data=envelope,
            method="POST",
            headers={
                "Content-Type": 'text/xml; charset="utf-8"',
                "SOAPACTION": f'"urn:schemas-upnp-org:service:ContentDirectory:1#{action}"',
            },
        )
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read().decode("utf-8", errors="ignore")

    def _parse_didl(self, didl_xml: str, parent_path: str = "") -> list[UPnPItem]:
        if not didl_xml:
            return []
        try:
            root = ET.fromstring(didl_xml)
        except ET.ParseError:
            return []

        items: list[UPnPItem] = []
        for el in root:
            tag = el.tag.split("}")[-1]
            is_cont = (tag == "container")
            oid = el.attrib.get("id", "")
            child_cnt = int(el.attrib.get("childCount", "0") or 0) if is_cont else 0

            title = ""
            upnp_class = ""
            artist = ""
            album = ""
            best_res: tuple[int, str, str, str] | None = None

            for ch in el:
                ctag = ch.tag.split("}")[-1]
                txt = (ch.text or "").strip()
                if ctag == "title":
                    title = txt
                elif ctag == "class":
                    upnp_class = txt
                elif ctag in ("artist", "creator") and not artist:
                    artist = txt
                elif ctag == "album":
                    album = txt
                elif ctag == "res" and txt:
                    mime = _extract_mime(ch.attrib.get("protocolInfo", ""))
                    dur = ch.attrib.get("duration", "")
                    if _is_playable_audio(mime, txt):
                        sc = _audio_score(mime, txt)
                        if best_res is None or sc > best_res[0]:
                            best_res = (sc, mime, txt, dur)

            path = f"{parent_path}/{title}" if parent_path else title
            items.append(
                UPnPItem(
                    is_container=is_cont,
                    object_id=oid,
                    title=title,
                    path=path,
                    upnp_class=upnp_class,
                    artist=artist,
                    album=album,
                    mime=best_res[1] if best_res else "",
                    url=best_res[2] if best_res else "",
                    duration=best_res[3] if best_res else "",
                    child_count=child_cnt,
                )
            )
        return items

    def browse(self, srv: UPnPServer, object_id: str, start: int = 0, count: int = 50,
               parent_path: str = "", record_parent: bool = True) -> tuple[int, list[UPnPItem]]:
        inner = (
            f"<ObjectID>{self._xml_esc(object_id)}</ObjectID>"
            "<BrowseFlag>BrowseDirectChildren</BrowseFlag>"
            "<Filter>*</Filter>"
            f"<StartingIndex>{max(0, int(start))}</StartingIndex>"
            f"<RequestedCount>{max(1, min(200, int(count)))}</RequestedCount>"
            "<SortCriteria></SortCriteria>"
        )
        xml_txt = self._soap_call(srv.control_url, "Browse", inner)
        root = ET.fromstring(xml_txt)
        res_el = root.find(".//Result")
        total = int(root.findtext(".//TotalMatches", "0") or 0)
        items = self._parse_didl(res_el.text if res_el is not None else "", parent_path=parent_path)
        if record_parent and object_id != srv.all_tracks_id:
            with self._lock:
                for it in items:
                    if not it.is_container and it.url:
                        self._url_to_parent[it.url] = (srv.udn, object_id)
        return total, items

    def get_sibling_playlist(self, url: str, max_tracks: int = 64) -> dict[str, Any]:
        with self._lock:
            parent = self._url_to_parent.get(url)
            srv = self._servers.get(parent[0]) if parent else None
        if not parent or not srv:
            return {"ok": False}
        _, parent_oid = parent
        if not parent_oid or parent_oid == srv.all_tracks_id:
            return {"ok": False}
        try:
            _, children = self.browse(srv, parent_oid, 0, max_tracks, record_parent=False)
        except Exception as exc:
            log.debug("get_sibling_playlist browse failed: %s", exc)
            return {"ok": False}
        tracks = [{"url": c.url, "title": c.title} for c in children if not c.is_container and c.url]
        if not tracks:
            return {"ok": False}
        start_idx = next((i for i, t in enumerate(tracks) if t["url"] == url), None)
        if start_idx is None:
            return {"ok": False}
        return {"ok": True, "start_index": start_idx, "playlist": tracks[:max_tracks]}

    @staticmethod
    def _xml_esc(s: str) -> str:
        return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")

    def discover(self, force: bool = False) -> list[UPnPServer]:
        now = time.monotonic()
        with self._lock:
            if not force and self._servers and (now - self._last_discovery) < 600.0:
                return list(self._servers.values())

        locations: set[str] = set()
        for st in (
            "urn:schemas-upnp-org:service:ContentDirectory:1",
            "urn:schemas-upnp-org:device:MediaServer:1",
        ):
            msg = (
                "M-SEARCH * HTTP/1.1\r\n"
                f"HOST: {SSDP_MCAST}:{SSDP_PORT}\r\n"
                'MAN: "ssdp:discover"\r\n'
                "MX: 2\r\n"
                f"ST: {st}\r\n"
                "\r\n"
            ).encode("utf-8")
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.settimeout(2.2)
            try:
                sock.sendto(msg, (SSDP_MCAST, SSDP_PORT))
                t_end = time.monotonic() + 2.2
                while time.monotonic() < t_end:
                    try:
                        data, _ = sock.recvfrom(4096)
                    except socket.timeout:
                        break
                    for line in data.decode("utf-8", errors="ignore").splitlines():
                        if line.lower().startswith("location:"):
                            locations.add(line.split(":", 1)[1].strip())
            except OSError as exc:
                log.warning("SSDP error: %s", exc)
            finally:
                sock.close()

        found: dict[str, UPnPServer] = {}
        for loc in sorted(locations):
            try:
                xml_txt = urllib.request.urlopen(loc, timeout=4.0).read().decode("utf-8", errors="ignore")
                root = ET.fromstring(xml_txt)
                ns = {"u": "urn:schemas-upnp-org:device-1-0"}
                dev = root.find("u:device", ns) or root.find(".//device")
                if dev is None:
                    continue
                fname = dev.findtext("u:friendlyName", "", ns) or dev.findtext("friendlyName", "")
                udn = dev.findtext("u:UDN", "", ns) or dev.findtext("UDN", "") or loc

                ctrl_url = ""
                for svc in dev.findall(".//u:service", ns) or dev.findall(".//service"):
                    stype = svc.findtext("u:serviceType", "", ns) or svc.findtext("serviceType", "")
                    cu = svc.findtext("u:controlURL", "", ns) or svc.findtext("controlURL", "")
                    if "ContentDirectory" in stype and cu:
                        ctrl_url = urllib.parse.urljoin(loc, cu)
                        break
                if not ctrl_url:
                    continue

                search_caps = ""
                try:
                    sc_xml = self._soap_call(ctrl_url, "GetSearchCapabilities", "", timeout=3.0)
                    sc_root = ET.fromstring(sc_xml)
                    search_caps = (sc_root.findtext(".//SearchCaps", "") or "").strip()
                except Exception:
                    pass

                with self._lock:
                    existing = self._servers.get(udn)
                if existing and existing.control_url == ctrl_url:
                    existing.name = fname or existing.name
                    existing.last_seen = now
                    existing.search_caps = search_caps
                    found[udn] = existing
                else:
                    srv = UPnPServer(
                        udn=udn,
                        name=fname or urllib.parse.urlparse(loc).hostname or "UPnP-Server",
                        location=loc,
                        control_url=ctrl_url,
                        search_caps=search_caps,
                        last_seen=now,
                    )
                    found[udn] = srv
                    log.info("Discovered UPnP MediaServer: %s (%s, SearchCaps=%r)",
                             srv.name, srv.control_url, srv.search_caps)
            except Exception as exc:
                log.debug("Failed to inspect %s: %s", loc, exc)

        with self._lock:
            if found:
                self._servers.update(found)
            self._last_discovery = now
            return list(self._servers.values())

    def pick_server(self, server_name: str | None = None) -> UPnPServer | None:
        servers = self.discover()
        if not servers:
            servers = self.discover(force=True)
        if not servers:
            return None
        if server_name:
            q = _norm_compact(server_name)
            for s in servers:
                if q in _norm_compact(s.name):
                    return s
        return servers[0]

    def _browse_all_pages(self, srv: UPnPServer, object_id: str, parent_path: str = "",
                          max_items: int = 5000, workers: int = 6) -> list[UPnPItem]:
        """Paginate all children of a UPnP container cleanly (using parallel workers for large lists)."""
        tot, first = self.browse(srv, object_id, 0, 200, parent_path=parent_path)
        if not first:
            return []
        page_sz = len(first)
        cap = min(tot, max_items)
        if page_sz >= cap or page_sz == 0:
            return first[:cap]

        offsets = list(range(page_sz, cap, page_sz))
        results: list[UPnPItem] = list(first)
        if len(offsets) == 1:
            _, more = self.browse(srv, object_id, offsets[0], page_sz, parent_path=parent_path)
            results.extend(more)
            return results[:cap]

        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            futs = [ex.submit(self.browse, srv, object_id, off, page_sz, parent_path) for off in offsets]
            for fut in futs:
                try:
                    _, chunk = fut.result()
                    results.extend(chunk)
                except Exception:
                    pass
        return results[:cap]

    def _start_background_track_index(self, srv: UPnPServer) -> None:
        """Index ALL tracks from 'Sämtliche Musik' / 'All Music' in background so every song is searchable in ~15ms."""
        if not srv.all_tracks_id:
            return
        now = time.monotonic()
        with self._lock:
            if srv.track_index_building:
                return
            if srv.track_index and (now - srv.track_index_built_at) < 1800.0:
                return
            srv.track_index_building = True

        def _worker() -> None:
            t0 = time.monotonic()
            try:
                tot, first = self.browse(srv, srv.all_tracks_id, 0, 200, record_parent=False)
                if not first:
                    return
                page_sz = max(1, len(first))
                cap = min(tot, 100000)
                rows: list[tuple[str, str, str, str, str, str]] = []

                def _pack(items: list[UPnPItem]) -> list[tuple[str, str, str, str, str, str]]:
                    out = []
                    for it in items:
                        if it.is_container or not it.url:
                            continue
                        comp = _norm_compact(f"{it.title} {it.artist} {it.album}")
                        if comp:
                            out.append((comp, it.title, it.artist, it.album, it.object_id, it.url))
                    return out

                rows.extend(_pack(first))
                offsets = list(range(page_sz, cap, page_sz))
                if offsets:
                    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                        futs = [ex.submit(self.browse, srv, srv.all_tracks_id, off, page_sz, "", False) for off in offsets]
                        for fut in futs:
                            try:
                                _, chunk = fut.result()
                                rows.extend(_pack(chunk))
                            except Exception:
                                pass

                with self._lock:
                    srv.track_index = rows
                    srv.track_index_built_at = time.monotonic()
                log.info("Background full track index for '%s': %d tracks in %.2f s",
                         srv.name, len(rows), time.monotonic() - t0)
            except Exception as exc:
                log.warning("Background track index failed for '%s': %s", srv.name, exc)
            finally:
                with self._lock:
                    srv.track_index_building = False

        threading.Thread(target=_worker, daemon=True).start()

    def _ensure_index(self, srv: UPnPServer) -> None:
        now = time.monotonic()
        if srv.index_entries and (now - srv.index_built_at) < 900.0:
            self._start_background_track_index(srv)
            return

        t0 = time.monotonic()
        entries: list[UPnPItem] = []

        # 1. Inspect root ("0") to find Music container (e.g. 'Musik' / 'Music' / 'Audio')
        _, root_items = self.browse(srv, "0", 0, 50)
        music_id = "0"
        for it in root_items:
            if it.is_container and any(k in it.title.lower() for k in ("musik", "music", "audio")):
                music_id = it.object_id
                break
        srv.music_root_id = music_id

        # 2. Inspect Music container views (Folders, All Music, Albums, Artists, Playlists)
        _, music_children = self.browse(srv, music_id, 0, 50)
        folder_id = ""
        all_tracks_id = ""
        album_id = ""
        artist_id = ""
        playlist_id = ""
        album_artist_id = ""
        for it in music_children:
            if not it.is_container:
                entries.append(it)
                continue
            tl = it.title.lower()
            if any(k in tl for k in ("ordner", "folder", "director")):
                folder_id = it.object_id
            elif any(k in tl for k in ("sämtliche", "saemtliche", "alle titel", "all music", "all tracks")):
                all_tracks_id = it.object_id
            elif tl in ("nach album", "albums", "album", "by album"):
                album_id = it.object_id
            elif tl in ("nach interpret", "artists", "artist", "by artist"):
                artist_id = it.object_id
            elif "albuminterpret" in tl or "album artist" in tl:
                album_artist_id = it.object_id
            elif "wiedergabeliste" in tl or "playlist" in tl:
                if "smart" not in tl:
                    playlist_id = it.object_id

        srv.folder_root_id = folder_id or music_id
        srv.all_tracks_id = all_tracks_id

        # 3. Parallel folder crawl depth 1 -> 2 -> 3 (finds e.g. Hoerbuch/Krimi/Edgar Wallace!)
        lvl1 = self._browse_all_pages(srv, srv.folder_root_id, "", max_items=300, workers=4)
        entries.extend(lvl1)

        lvl2_all: list[UPnPItem] = []
        lvl1_dirs = [c for c in lvl1 if c.is_container]
        if lvl1_dirs:
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                futs = [ex.submit(self._browse_all_pages, srv, c.object_id, c.title, 300, 2) for c in lvl1_dirs]
                for fut in futs:
                    try:
                        kids = fut.result()
                        entries.extend(kids)
                        lvl2_all.extend(kids)
                    except Exception:
                        pass

        # Depth 3 (crucial for Genre -> Author/Series folders like Hoerbuch/Krimi/Edgar Wallace!)
        lvl2_dirs = [c for c in lvl2_all if c.is_container][:250]
        if lvl2_dirs:
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                futs = [ex.submit(self.browse, srv, c.object_id, 0, 200, c.path) for c in lvl2_dirs]
                for fut in futs:
                    try:
                        _, kids = fut.result()
                        entries.extend(kids)
                    except Exception:
                        pass

        # 4. Also index Albums, Artists, Playlists & Album Artists in parallel!
        view_jobs = []
        if album_id:
            view_jobs.append((album_id, "Album", 4500))
        if artist_id:
            view_jobs.append((artist_id, "Interpret", 3000))
        if playlist_id:
            view_jobs.append((playlist_id, "Playlist", 500))
        if album_artist_id:
            view_jobs.append((album_artist_id, "Albuminterpret", 500))

        if view_jobs:
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
                futs = [ex.submit(self._browse_all_pages, srv, vid, vlbl, vmax, 4) for vid, vlbl, vmax in view_jobs]
                for fut in futs:
                    try:
                        entries.extend(fut.result())
                    except Exception:
                        pass

        # Precompute normalized strings for <15ms search across all entries
        norm_list = []
        for it in entries:
            txt = f"{it.path} {it.title} {it.artist} {it.album}"
            norm_list.append((_norm_compact(txt), frozenset(_norm_tokens(txt))))

        srv.index_entries = entries
        srv.index_norm = norm_list
        srv.index_built_at = now
        log.info("Indexed UPnP server '%s': %d entries (folders depth<=3 + albums + artists + playlists) in %.0f ms",
                 srv.name, len(entries), (time.monotonic() - t0) * 1000.0)

        # Kick off background full-track index (all 56k+ individual songs!)
        self._start_background_track_index(srv)

    def _score_match(self, query_compact: str, query_tokens: list[str], item: UPnPItem) -> float:
        text = f"{item.path} {item.title} {item.artist} {item.album}"
        comp = _norm_compact(text)
        toks = set(_norm_tokens(text))

        score = 0.0
        if query_compact and query_compact in comp:
            score += 10.0
        if query_tokens:
            hits = 0
            for qt in query_tokens:
                if qt in toks or qt in comp:
                    hits += 1
            if hits == len(query_tokens):
                score += 6.0 + hits
            elif hits > 0:
                score += (hits / len(query_tokens)) * 4.0
        return score

    def _peek_playable_tracks(self, srv: UPnPServer, container: UPnPItem, max_tracks: int = 5,
                              max_depth: int = 3) -> list[dict[str, Any]]:
        """Walk down a matched container until playable audio tracks are found."""
        tracks: list[dict[str, Any]] = []
        queue: list[tuple[str, str, int]] = [(container.object_id, container.path, 0)]
        visited: set[str] = set()

        while queue and len(tracks) < max_tracks:
            oid, path, depth = queue.pop(0)
            if oid in visited or depth > max_depth:
                continue
            visited.add(oid)
            try:
                _, children = self.browse(srv, oid, 0, 25, parent_path=path)
            except Exception:
                continue
            for ch in children:
                if not ch.is_container and ch.url:
                    tracks.append({
                        "title": ch.title,
                        "path": ch.path,
                        "mime": ch.mime,
                        "duration": ch.duration,
                        "url": ch.url,
                    })
                    if len(tracks) >= max_tracks:
                        break
            if not tracks and depth < max_depth:
                for ch in children:
                    if ch.is_container:
                        queue.append((ch.object_id, ch.path, depth + 1))
                        if len(queue) >= 4:
                            break
        return tracks

    def search_audio(self, query: str, server_name: str | None = None, limit: int = 10) -> dict[str, Any]:
        srv = self.pick_server(server_name)
        if not srv:
            return {"ok": False, "error": "Keine UPnP/DLNA-Medienserver im lokalen Netzwerk gefunden."}

        q_comp = _norm_compact(query)
        q_toks = _norm_tokens(query)
        if not q_comp:
            return {"ok": False, "error": "Leere Suchanfrage."}

        # 1. Try native UPnP Search first if the server advertises SearchCaps
        if srv.search_caps:
            try:
                esc_q = self._xml_esc(query)
                crit = f'dc:title contains "{esc_q}"'
                inner = (
                    f"<ContainerID>{self._xml_esc(srv.music_root_id or '0')}</ContainerID>"
                    f"<SearchCriteria>{crit}</SearchCriteria>"
                    "<Filter>*</Filter><StartingIndex>0</StartingIndex>"
                    f"<RequestedCount>{max(1, min(30, limit))}</RequestedCount><SortCriteria></SortCriteria>"
                )
                xml_txt = self._soap_call(srv.control_url, "Search", inner, timeout=6.0)
                root = ET.fromstring(xml_txt)
                res_el = root.find(".//Result")
                native_items = self._parse_didl(res_el.text if res_el is not None else "")
                audio_items = [x for x in native_items if not x.is_container and x.url]
                if audio_items:
                    return {
                        "ok": True,
                        "server": srv.name,
                        "query": query,
                        "results": [
                            {
                                "type": "track",
                                "object_id": x.object_id,
                                "title": x.title,
                                "artist": x.artist,
                                "album": x.album,
                                "mime": x.mime,
                                "url": x.url,
                            }
                            for x in audio_items[:limit]
                        ],
                    }
            except Exception as exc:
                log.debug("Native UPnP Search failed on %s: %s (falling back to index)", srv.name, exc)

        # 2. Cached deep folder/album/artist/playlist index + full 56k+ track index!
        self._ensure_index(srv)

        scored: list[tuple[float, UPnPItem]] = []
        for entry, (comp, toks) in zip(srv.index_entries, srv.index_norm):
            sc = 0.0
            if q_comp and q_comp in comp:
                sc += 10.0
            if q_toks:
                hits = sum(1 for qt in q_toks if qt in toks or qt in comp)
                if hits == len(q_toks):
                    sc += 6.0 + hits
                elif hits > 0 and (len(q_toks) <= 2 or hits >= (len(q_toks) + 1) // 2):
                    sc += (hits / len(q_toks)) * 4.0
            if sc > 0.0:
                scored.append((sc, entry))

        # 2b. Also search full background track index (ALL individual songs on NAS!)
        with self._lock:
            track_rows = srv.track_index
        if track_rows:
            t_matches: list[tuple[float, tuple[str, str, str, str, str, str]]] = []
            min_hits = max(1, (len(q_toks) * 2 + 2) // 3) if len(q_toks) >= 3 else len(q_toks)
            for row in track_rows:
                comp = row[0]
                sc = 0.0
                if q_comp and q_comp in comp:
                    sc += 12.0
                if q_toks:
                    hits = sum(1 for qt in q_toks if qt in comp)
                    if hits == len(q_toks):
                        sc += 7.0 + hits
                    elif hits >= min_hits:
                        sc += (hits / len(q_toks)) * 4.5
                if sc > 0.0:
                    t_matches.append((sc, row))
            t_matches.sort(key=lambda x: x[0], reverse=True)
            for sc, (_, title, artist, album, oid, url) in t_matches[:12]:
                scored.append((
                    sc,
                    UPnPItem(
                        is_container=False,
                        object_id=oid,
                        title=title,
                        path=f"{artist}/{album}/{title}" if artist else title,
                        artist=artist,
                        album=album,
                        url=url,
                    ),
                ))

        scored.sort(key=lambda x: x[0], reverse=True)

        # If multi-token query (e.g. "Perry Rhodan Silberband 1" or "Perry Rhodan Die Dritte Macht")
        # matched a parent container (e.g. "PerryRhodan"), drill 2 levels deeper inside top containers
        # (strictly capped to top-scoring children so latency stays <300ms!).
        drilled_hits: list[tuple[float, UPnPItem]] = []
        top_containers = [it for _, it in scored[:2] if it.is_container]
        for cont in top_containers:
            try:
                _, kids = self.browse(srv, cont.object_id, 0, 120, parent_path=cont.path)
            except Exception:
                continue
            kid_scored: list[tuple[float, UPnPItem]] = []
            for k in kids:
                sc = self._score_match(q_comp, q_toks, k)
                if sc > 0.0:
                    kid_scored.append((sc, k))
                    drilled_hits.append((sc + 1.5, k))
            kid_scored.sort(key=lambda x: x[0], reverse=True)
            # Only drill one level deeper into the top 3 matching child folders
            for sc, k in kid_scored[:3]:
                if k.is_container and len(q_toks) >= 2:
                    try:
                        _, grandkids = self.browse(srv, k.object_id, 0, 20, parent_path=k.path)
                        for gk in grandkids:
                            gsc = self._score_match(q_comp, q_toks, gk)
                            if gsc > sc:
                                drilled_hits.append((gsc + 2.5, gk))
                    except Exception:
                        pass

        # Merge & deduplicate by object_id
        merged: dict[str, tuple[float, UPnPItem]] = {}
        for sc, it in scored + drilled_hits:
            prev = merged.get(it.object_id)
            if prev is None or sc > prev[0]:
                merged[it.object_id] = (sc, it)

        ranked = sorted(merged.values(), key=lambda x: x[0], reverse=True)
        # Keep only strong hits relative to the best hit
        if ranked:
            best_sc = ranked[0][0]
            ranked = [(sc, it) for sc, it in ranked if sc >= max(2.0, best_sc * 0.72)]

        max_out = max(1, min(limit, 5))
        results: list[dict[str, Any]] = []
        for idx, (sc, it) in enumerate(ranked[:max_out]):
            if not it.is_container and it.url:
                tr_out: dict[str, Any] = {
                    "type": "track",
                    "id": it.object_id,
                    "title": it.title,
                    "url": it.url,
                }
                if it.artist:
                    tr_out["artist"] = it.artist
                if it.album:
                    tr_out["album"] = it.album
                results.append(tr_out)
            elif it.is_container:
                entry_dict: dict[str, Any] = {
                    "type": "folder",
                    "id": it.object_id,
                    "path": it.path,
                }
                # Only peek inside top 2 matching folders to keep response tiny & fast for LLM
                if idx < 2:
                    try:
                        tracks = self._peek_playable_tracks(srv, it, max_tracks=1)
                        if tracks:
                            entry_dict["first_track"] = {
                                "title": tracks[0]["title"],
                                "url": tracks[0]["url"],
                            }
                        if idx == 0:
                            tot_ch, ch_list = self.browse(srv, it.object_id, 0, 8, parent_path=it.path)
                            sub_dirs = [{"id": c.object_id, "title": c.title} for c in ch_list if c.is_container]
                            if sub_dirs:
                                entry_dict["subfolders"] = sub_dirs[:6]
                                if tot_ch > len(sub_dirs):
                                    entry_dict["total_subfolders"] = tot_ch
                    except Exception:
                        pass
                results.append(entry_dict)

        return {
            "ok": True,
            "server": srv.name,
            "results": results,
        }


registry = UPnPRegistry()

TOOLS = [
    {
        "name": "upnp_list_servers",
        "description": (
            "Discover local LAN UPnP/DLNA MediaServers (such as Synology NAS / MiniDLNA / Jellyfin) "
            "and list their top-level music/audiobook folders. Use this to see what local media servers are available."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "refresh": {
                    "type": "boolean",
                    "description": "Force fresh SSDP network discovery (default false).",
                }
            },
        },
    },
    {
        "name": "upnp_search_audio",
        "description": (
            "Search local LAN UPnP/DLNA media servers (e.g. Synology NAS, MiniDLNA) for local music, audiobooks (Hoerbuch), "
            "and radio plays (Hoerspiel, e.g. Perry Rhodan, Star Wars, Fantasy, Comedy, Soundtracks). "
            "ALWAYS call this FIRST before web_search whenever the user asks to play or listen to an audiobook, "
            "Hoerspiel, album, artist, or song! Returns direct playable HTTP audio URLs ready for media_play_url."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Title, series, author, or artist to search for (e.g. 'Perry Rhodan', 'Perry Rhodan Silberband 1', 'Queen', 'Star Wars').",
                },
                "server_name": {
                    "type": "string",
                    "description": "Optional UPnP server name filter (e.g. 'DiskStation'). Omit to use the default discovered server.",
                },
                "limit": {
                    "type": "integer",
                    "description": "Maximum results to return (default 8).",
                },
            },
            "required": ["query"],
        },
    },
    {
        "name": "upnp_browse",
        "description": (
            "Browse ANY folder/container on a local UPnP/DLNA media server by object_id to list its subfolders, "
            "episodes, albums, or playable HTTP audio track URLs for media_play_url. "
            "Note: Synology NAS folders often omit child_count — always browse into a folder's object_id (e.g. '22$5575' for Hoerbuch) to see its subfolders and tracks."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "object_id": {
                    "type": "string",
                    "description": "UPnP container object_id (e.g. '0' for root, '22' for folders, or any folder id returned by upnp_list_servers / upnp_browse / upnp_search_audio).",
                },
                "server_name": {
                    "type": "string",
                    "description": "Optional UPnP server name filter.",
                },
                "start": {
                    "type": "integer",
                    "description": "Pagination offset (default 0).",
                },
                "limit": {
                    "type": "integer",
                    "description": "Maximum entries to return (default 30, max 60).",
                },
            },
            "required": ["object_id"],
        },
    },
    {
        "name": "radio_search",
        "description": (
            "Search live Internet Radio stations (via Radio Browser) returning direct MP3 stream URLs "
            "playable on VoCat via media_play_url(url, title). Use for requests like 'Deutschlandfunk', "
            "'Bayern 3', 'SWR3', '1LIVE', 'Klassik Radio', 'Jazz Radio', '80er Radio', etc."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Station name or genre/tag (e.g. 'Deutschlandfunk', 'SWR3', 'Jazz', 'Klassik').",
                },
                "country": {
                    "type": "string",
                    "description": "Optional 2-letter country code filter (e.g. 'DE', 'AT', 'CH'). Omit for worldwide.",
                },
                "limit": {
                    "type": "integer",
                    "description": "Max stations to return (default 5).",
                },
            },
            "required": ["query"],
        },
    },
    {
        "name": "image_search",
        "description": (
            "Search for a crisp photo/image on Wikipedia & Wikimedia Commons to display on VoCat's round screen. "
            "ALWAYS call image_search first when the user asks to see a picture (e.g. 'Zeig mir ein Bild von einem Weihnachtsbaum', "
            "'Zeig mir eine Katze', 'Wie sieht der Eiffelturm aus'), then pass the best returned url to display_show_image(url, caption)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Topic or object to show (e.g. 'Weihnachtsbaum', 'Eiffelturm', 'Hauskatze', 'Sonnenblume').",
                },
                "limit": {
                    "type": "integer",
                    "description": "Max images to return (default 4).",
                },
            },
            "required": ["query"],
        },
    },
    {
        "name": "yt_search_audio",
        "description": (
            "Search YouTube, SoundCloud, or inspect a direct YouTube/SoundCloud/ARD Audiothek/Bandcamp URL via yt-dlp "
            "and return audio tracks playable directly on VoCat via media_play_url(url, title). "
            "Use this whenever a song/music/podcast is NOT found on local UPnP/NAS servers OR when the user explicitly asks for YouTube/SoundCloud/online music! "
            "Pass the returned url straight to media_play_url(url, title) — the server automatically streams it as MP3 to VoCat."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Song/artist search query (e.g. 'Melanie C First Day of My Life', 'Lofi Beats') or a direct YouTube/SoundCloud/ARD Audiothek URL.",
                },
                "source": {
                    "type": "string",
                    "enum": ["youtube", "soundcloud"],
                    "description": "Search platform (default 'youtube'). Ignored when query is a direct URL.",
                },
                "limit": {
                    "type": "integer",
                    "description": "Max tracks to return (default 5, max 10).",
                },
            },
            "required": ["query"],
        },
    },
]

RADIO_HOSTS = (
    "https://de1.api.radio-browser.info",
    "https://at1.api.radio-browser.info",
    "https://nl1.api.radio-browser.info",
)


def search_internet_radio(query: str, country: str | None = None, limit: int = 5) -> dict[str, Any]:
    q = (query or "").strip()
    if not q:
        return {"ok": False, "error": "Leere Radiosuche."}
    lim = max(1, min(10, int(limit or 5)))

    def _query_rb(params: dict[str, str]) -> list[dict[str, Any]]:
        qs = urllib.parse.urlencode(params)
        for base in RADIO_HOSTS:
            try:
                req = urllib.request.Request(
                    f"{base}/json/stations/search?{qs}",
                    headers={"User-Agent": "CustomVoCat/1.0"},
                )
                with urllib.request.urlopen(req, timeout=6.0) as resp:
                    return json.loads(resp.read().decode("utf-8", errors="ignore"))
            except Exception as exc:
                log.debug("Radio Browser host %s failed: %s", base, exc)
        return []

    base_params = {
        "codec": "MP3",
        "hidebroken": "true",
        "order": "votes",
        "reverse": "true",
        "limit": str(lim * 3),
    }
    if country and len(country.strip()) == 2:
        base_params["countrycode"] = country.strip().upper()

    raw = _query_rb({**base_params, "name": q})
    if not raw:
        # Fallback to genre/tag search (e.g. "Jazz", "80er", "Nachrichten", "LoFi")
        raw = _query_rb({**base_params, "tag": q.lower()})
    if not raw and "countrycode" in base_params:
        # Retry globally if country-restricted search had no hits
        bp = {k: v for k, v in base_params.items() if k != "countrycode"}
        raw = _query_rb({**bp, "name": q}) or _query_rb({**bp, "tag": q.lower()})

    stations: list[dict[str, Any]] = []
    seen_urls: set[str] = set()
    for s in raw:
        u = (s.get("url_resolved") or s.get("url") or "").strip()
        if not u or u in seen_urls:
            continue
        ul = u.lower()
        # Skip HLS / playlist wrappers that minimp3 cannot decode directly
        if any(ext in ul for ext in (".m3u8", ".pls", ".asx", "rtmp://", "mms://")):
            continue
        seen_urls.add(u)
        stations.append({
            "name": (s.get("name") or q).strip()[:48],
            "url": u,
            "bitrate": int(s.get("bitrate") or 0),
            "country": s.get("countrycode") or "",
        })
        if len(stations) >= lim:
            break

    return {
        "ok": True,
        "query": q,
        "stations": stations,
    }


def search_images(query: str, limit: int = 4) -> dict[str, Any]:
    """Search crisp raster photos via German/English Wikipedia lead images + Wikimedia Commons."""
    q = (query or "").strip()
    if not q:
        return {"ok": False, "error": "Leere Bildsuche."}
    lim = max(1, min(8, int(limit or 4)))
    headers = {"User-Agent": "CustomVoCat/1.0 (https://github.com/CustomVoCat; voice-assistant)"}

    images: list[dict[str, Any]] = []
    seen: set[str] = set()

    def _add_img(title: str, url: str, width: int = 0, height: int = 0) -> None:
        u = (url or "").strip()
        if not u or u in seen:
            return
        ul = u.lower()
        if any(bad in ul for bad in (".svg", ".pdf", ".tif", ".tiff", ".ogv", ".webm", ".djvu", "flag_of_", "locator_map", "icon")):
            return
        seen.add(u)
        images.append({
            "title": (title or q).replace("File:", "").replace("Datei:", "").strip()[:60],
            "url": u,
            "width": width,
            "height": height,
        })

    # 1. German Wikipedia curated lead images (super relevant for German queries like "Weihnachtsbaum"!)
    for wiki_host in ("de.wikipedia.org", "en.wikipedia.org"):
        if len(images) >= lim:
            break
        try:
            params = urllib.parse.urlencode({
                "action": "query",
                "format": "json",
                "generator": "search",
                "gsrsearch": q,
                "gsrlimit": "6",
                "prop": "pageimages",
                "piprop": "thumbnail",
                "pithumbsize": "640",
            })
            req = urllib.request.Request(f"https://{wiki_host}/w/api.php?{params}", headers=headers)
            with urllib.request.urlopen(req, timeout=6.0) as resp:
                data = json.loads(resp.read().decode("utf-8", errors="ignore"))
            pages = (data.get("query") or {}).get("pages") or {}
            # Sort by search index so best match comes first
            for page in sorted(pages.values(), key=lambda p: p.get("index", 999)):
                th = page.get("thumbnail") or {}
                if th.get("source"):
                    _add_img(page.get("title", q), th["source"], int(th.get("width") or 0), int(th.get("height") or 0))
                if len(images) >= lim:
                    break
        except Exception as exc:
            log.debug("Wikipedia image search (%s) failed: %s", wiki_host, exc)

    # 2. Wikimedia Commons direct photo search fallback (adds variety & covers topics without a Wikipedia article)
    if len(images) < lim:
        try:
            params = urllib.parse.urlencode({
                "action": "query",
                "format": "json",
                "generator": "search",
                "gsrnamespace": "6",
                "gsrsearch": f"{q} filetype:bitmap",
                "gsrlimit": "8",
                "prop": "imageinfo",
                "iiprop": "url|mime|size",
                "iiurlwidth": "640",
            })
            req = urllib.request.Request(f"https://commons.wikimedia.org/w/api.php?{params}", headers=headers)
            with urllib.request.urlopen(req, timeout=6.0) as resp:
                data = json.loads(resp.read().decode("utf-8", errors="ignore"))
            pages = (data.get("query") or {}).get("pages") or {}
            for page in sorted(pages.values(), key=lambda p: p.get("index", 999)):
                infos = page.get("imageinfo") or []
                if not infos:
                    continue
                ii = infos[0]
                mime = (ii.get("mime") or "").lower()
                if mime not in ("image/jpeg", "image/png", "image/webp"):
                    continue
                u = ii.get("thumburl") or ii.get("url") or ""
                _add_img(page.get("title", q), u, int(ii.get("thumbwidth") or ii.get("width") or 0),
                         int(ii.get("thumbheight") or ii.get("height") or 0))
                if len(images) >= lim:
                    break
        except Exception as exc:
            log.debug("Wikimedia Commons search failed: %s", exc)

    return {
        "ok": True,
        "query": q,
        "images": images,
    }


def dispatch_tool(name: str, args: dict[str, Any]) -> dict[str, Any]:
    if name == "upnp_list_servers":
        servers = registry.discover(force=bool(args.get("refresh", False)))
        out = []
        for s in servers:
            top_folders = []
            try:
                registry._ensure_index(s)
                _, lvl1 = registry.browse(s, s.folder_root_id or "0", 0, 25)
                top_folders = [{"object_id": c.object_id, "title": c.title} for c in lvl1 if c.is_container]
            except Exception:
                pass
            out.append({
                "name": s.name,
                "udn": s.udn,
                "music_root_id": s.music_root_id,
                "folder_root_id": s.folder_root_id,
                "top_folders": top_folders,
            })
        return {"ok": True, "servers": out}

    if name == "upnp_search_audio":
        query = str(args.get("query") or "").strip()
        server_name = args.get("server_name")
        limit = int(args.get("limit") or 8)
        return registry.search_audio(query, server_name=server_name, limit=max(1, min(20, limit)))

    if name == "upnp_browse":
        oid = str(args.get("object_id") or "0")
        server_name = args.get("server_name")
        start = int(args.get("start") or 0)
        limit = int(args.get("limit") or 30)
        srv = registry.pick_server(server_name)
        if not srv:
            return {"ok": False, "error": "Keine UPnP/DLNA-Medienserver gefunden."}
        total, items = registry.browse(srv, oid, start=start, count=min(60, max(1, limit)))
        out_items = []
        for it in items:
            if it.is_container:
                d_out: dict[str, Any] = {
                    "type": "folder",
                    "object_id": it.object_id,
                    "title": it.title,
                }
                if it.child_count > 0:
                    d_out["child_count"] = it.child_count
                out_items.append(d_out)
            elif it.url:
                out_items.append({
                    "type": "track",
                    "object_id": it.object_id,
                    "title": it.title,
                    "artist": it.artist,
                    "album": it.album,
                    "mime": it.mime,
                    "duration": it.duration,
                    "url": it.url,
                })
        return {
            "ok": True,
            "server": srv.name,
            "object_id": oid,
            "total": total,
            "start": start,
            "items": out_items,
        }

    if name == "radio_search":
        return search_internet_radio(
            query=str(args.get("query") or ""),
            country=args.get("country"),
            limit=int(args.get("limit") or 5),
        )

    if name == "image_search":
        return search_images(
            query=str(args.get("query") or ""),
            limit=int(args.get("limit") or 4),
        )

    if name == "yt_search_audio":
        from yt_audio import search_yt_audio
        return search_yt_audio(
            query=str(args.get("query") or ""),
            source=str(args.get("source") or "youtube"),
            limit=int(args.get("limit") or 5),
        )

    return {"ok": False, "error": f"Unknown tool: {name}"}


class MCPHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt: str, *args: Any) -> None:
        log.debug(fmt, *args)

    def _send_json(self, code: int, payload: dict[str, Any] | None) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8") if payload is not None else b""
        self.send_response(code)
        if body:
            self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/health":
            servers = [{"name": s.name, "location": s.location} for s in registry._servers.values()]
            self._send_json(200, {"ok": True, "servers": servers})
            return
        if parsed.path == "/siblings":
            qs = urllib.parse.parse_qs(parsed.query)
            target_url = (qs.get("url") or [""])[0]
            res = registry.get_sibling_playlist(target_url) if target_url else {"ok": False}
            self._send_json(200, res)
            return
        # Stateless Streamable HTTP MCP server: 405 tells client no server-initiated SSE stream
        self.send_response(405)
        self.send_header("Allow", "POST")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_DELETE(self) -> None:
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self) -> None:
        if self.path not in ("/mcp", "/"):
            self._send_json(404, {"error": "Not found"})
            return

        length = int(self.headers.get("Content-Length", "0") or 0)
        raw = self.rfile.read(length) if length > 0 else b""
        try:
            rpc = json.loads(raw.decode("utf-8"))
        except Exception:
            self._send_json(400, {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "Parse error"}})
            return

        req_id = rpc.get("id")
        method = rpc.get("method", "")
        params = rpc.get("params") or {}

        # Notifications have no id -> 202 Accepted
        if req_id is None and method.startswith("notifications/"):
            self._send_json(202, None)
            return

        if method == "initialize":
            result = {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "vocat-upnp-media-mcp", "version": "1.0.0"},
            }
            self._send_json(200, {"jsonrpc": "2.0", "id": req_id, "result": result})
            return

        if method == "ping":
            self._send_json(200, {"jsonrpc": "2.0", "id": req_id, "result": {}})
            return

        if method == "tools/list":
            self._send_json(200, {"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}})
            return

        if method == "tools/call":
            tname = params.get("name", "")
            targs = params.get("arguments") or {}
            t0 = time.monotonic()
            try:
                out = dispatch_tool(tname, targs)
                is_err = not bool(out.get("ok", True))
                log.info("tools/call %s(%s) -> ok=%s in %.0f ms",
                         tname, json.dumps(targs, ensure_ascii=False), not is_err, (time.monotonic() - t0) * 1000.0)
                self._send_json(
                    200,
                    {
                        "jsonrpc": "2.0",
                        "id": req_id,
                        "result": {
                            "content": [{"type": "text", "text": json.dumps(out, ensure_ascii=False)}],
                            "isError": is_err,
                        },
                    },
                )
            except Exception as exc:
                log.exception("tools/call %s failed: %s", tname, exc)
                self._send_json(
                    200,
                    {
                        "jsonrpc": "2.0",
                        "id": req_id,
                        "result": {
                            "content": [{"type": "text", "text": json.dumps({"ok": False, "error": str(exc)})}],
                            "isError": True,
                        },
                    },
                )
            return

        self._send_json(
            200,
            {"jsonrpc": "2.0", "id": req_id, "error": {"code": -32601, "message": f"Unknown method: {method}"}},
        )


def main() -> None:
    ap = argparse.ArgumentParser(description="UPnP MediaServer MCP (Streamable HTTP)")
    ap.add_argument("--host", default="172.17.0.1")
    ap.add_argument("--port", type=int, default=8932)
    args = ap.parse_args()

    # Warm up discovery & index in background thread so first voice query is instant
    def _warmup() -> None:
        servers = registry.discover(force=True)
        for s in servers:
            try:
                registry._ensure_index(s)
            except Exception as exc:
                log.warning("Warmup index failed for %s: %s", s.name, exc)

    threading.Thread(target=_warmup, daemon=True).start()

    httpd = ThreadingHTTPServer((args.host, args.port), MCPHandler)
    log.info("Listening on http://%s:%d/mcp", args.host, args.port)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
