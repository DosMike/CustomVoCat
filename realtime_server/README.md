# CustomVoCat Local Realtime Server (Option A: Qwen3.5 + faster-whisper + Piper)

Komplett lokaler Drop-in-Ersatz für die OpenAI Realtime API auf einem Linux-Laptop (optimiert für AMD Radeon 780M Vulkan + Ryzen Zen 4 CPU, funktioniert aber ebenso auf anderen Linux-GPUs).

## Architektur

```text
ESP-VoCat (ws://<laptop-ip>:8765/v1/realtime, 24 kHz PCM16)
   │
   ├──► Adaptive VAD + Barge-In (server.py)
   ├──► faster-whisper (int8, Deutsch, CPU)
   ├──► Qwen3.5-9B-Q4_K_M (llama-server mit Vulkan GPU + nativem Tool-Calling)
   └──► Piper TTS (de_DE-thorsten-medium, satzweises Streaming -> 24 kHz PCM16)
```

## Quickstart

```bash
# 1. Qwen3.5-9B-Q4_K_M (~5.6 GB) herunterladen (oder `4b` für ~2.8 GB):
make local-rt-download

# 2. Vulkan llama-server + Local Realtime Server starten:
make local-rt-up

# 3. Status prüfen:
curl http://localhost:8765/health
```

## In der VoCat Web-Config eintragen
- **Realtime WebSocket URL:** `ws://<DEINE-LAPTOP-IP>:8765/v1/realtime` *(im QEMU: `ws://10.0.2.2:8765/v1/realtime`)*
- **API Key:** leer lassen (nicht nötig für lokalen Server)
- **Model:** `qwen3.5`

## Optionen (Environment / `.env`)
- `QWEN_GGUF=Qwen3.5-4B-Q4_K_M.gguf` (leichter/schneller) oder `Qwen3.5-9B-Q4_K_M.gguf` (Default)
- `WHISPER_MODEL=small` (Default, schnell) oder `large-v3-turbo` (höchste Genauigkeit)
- `WHISPER_LANGUAGE=de` (leer lassen für automatische Spracherkennung)

## Server-seitige MCP-Server (`mcp_servers.json`)
Beliebige MCP-Server (`http` Streamable HTTP, `sse` oder `stdio`) lassen sich über `realtime_server/mcp_servers.json` im Claude-Desktop-Format anbinden und nahtlos mit den VoCat-Client-Tools (`display_*`, `media_*`, `time_*`) mischen. Standardmäßig vorkonfiguriert:
- **`searmcp`** (`http://searmcp:8787/mcp` über `searmcp_searmcp-net`) → `web_search`, `web_research`
- **`playwright`** (`http://host.docker.internal:8931/mcp`, gestartet über `realtime_server/start_playwright_mcp.sh` direkt auf deinem Desktop `DISPLAY=:0`, **sichtbares Chromium-Fenster zum Mitschauen**) → `browser_navigate`, `browser_snapshot`, `browser_click`, `browser_type`, `browser_press_key`, `browser_navigate_back`, `browser_tabs`

Änderungen an `mcp_servers.json` greifen nach einem einfachen `docker compose restart vocat-realtime` (ohne Rebuild).
