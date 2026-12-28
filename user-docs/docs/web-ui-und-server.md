# Web-UI, KI-Server & Deployment

## 1. Eingebaute Web-UI (`http://<IP>/`)

Jeder CustomVoCat hostet seine eigene Web-Oberfläche direkt auf dem ESP32-S3 (erreichbar über `http://<IP>/` oder `http://vocat.local/`). Dort konfigurierst du ohne Kabel oder Software:

- **System Status:** IP, WLAN-Signal (RSSI), Akku-Status, Medienplayer, freier RAM/PSRAM, UPnP-UUID.
- **WLAN & Gerät:** WLAN-Scan, Live-Verbindungstest vor dem Speichern, Gerätename, Lautstärke, Display-Helligkeit, WakeWord an/aus, Ruhemodus (`clock` / `off` / `never`).
- **KI / Realtime Endpoint:** Provider-Auswahl (**OpenAI Realtime**, **Google Gemini Live** oder **Lokal**) mit vorgefilterten Modell- & Stimm-Dropdowns, **`[x] Manuell`**-Umschalter für Freitexteingabe, Live-Validierung (warnt bei unpassender URL / Key-Präfix / Modell), WebSocket-URL, maskiertem API-Key und **Systemprompt (bis 1023 Zeichen)** inkl. Live-Zeichenzähler sowie WakeWord-Schalter (**„Hey, VoCat!“**).
- **Zeitzone & Timer:** Browser-Zeitzone übernehmen, Timer/Wecker erstellen & löschen, Alarm stoppen, eigene Alarm-Audio-URL.
- **Bild anzeigen:** Bild-URL oder direkte Datei-Übertragung ans runde Display.
- **Diagnose & Betriebsprotokoll:** Aktives Fehler-Banner und die letzten 32 System-/Netzwerk-/KI-Ereignisse.

---

## 2. Die vier KI-Betriebsmodi im Vergleich

CustomVoCat unterstützt vier Betriebsarten – umstellbar direkt über die **Realtime-URL** in der Web-UI:

| Modus | Realtime-URL in VoCat Web-UI | API-Key in Web-UI | Vorteile |
| :--- | :--- | :--- | :--- |
| **1. OpenAI-Proxy (Empfohlen)** | `ws://<SERVER-IP>:8765/v1/realtime/proxy` | Dein OpenAI Key (`sk-…`) *(oder in Server `.env`)* | Echte, extrem schnelle OpenAI-Stimme (`gpt-realtime-1.5`) **plus alle lokalen LAN-Tools** (UPnP/NAS, `yt-dlp`, Radio, Bildersuche, Websuche, Playwright) |
| **2. Google Gemini Live Adapter** | `ws://<SERVER-IP>:8765/v1/realtime/gemini` | Dein Google Gemini Key (`AIza…`) *(oder `GEMINI_API_KEY` in `.env`)* | Native Google Gemini Live Stimme (`Aoede`, `Kore`, `Puck`, …) per OpenAI-kompatiblem WebSocket-Adapter **plus alle lokalen LAN-Tools** |
| **3. Vollständig lokal** | `ws://<SERVER-IP>:8765/v1/realtime` | leer *(oder `VOCAT_SERVER_API_KEY`)* | 100 % privat ohne Cloud: Whisper STT + lokales LLM (LM Studio, Ollama oder gebündeltes `llama.cpp`) + Piper TTS |
| **4. OpenAI Cloud direkt** | *(leer lassen)* oder `wss://api.openai.com/v1/realtime` | Dein OpenAI Key (`sk-…`) | Kein eigener Server nötig; nutzt alle Geräte-Tools (Timer, Status, Lautstärke, Medien-URL), aber keine lokalen LAN-MCPs |

---

## 3. Lokalen Server starten (Entwicklungs-Setup)

Auf dem Entwicklungsrechner startest du den kompletten Stack (inkl. lokalem Vulkan-LLM, Whisper, Piper, UPnP-MCP, SearMCP + SearXNG und optional Playwright) mit:

```bash
# Einmalig GGUF-Modell herunterladen (nur nötig für gebündeltes llama.cpp)
make local-rt-download

# Server-Stack starten
make local-rt-up

# Logs verfolgen
make local-rt-logs

# Stoppen
make local-rt-down
```

---

## 4. Portables Offline-Docker-Release-Bundle (Synology NAS, Mini-PC, Linux-Server)

Für ein kompaktes 24/7-Deployment auf einem zweiten Rechner (z. B. **Synology DS723+**, Home-Server oder Mini-PC mit LM Studio, Ollama oder OpenAI-Proxy) gibt es ein fertiges **Offline-Docker-Bundle** (`linux/amd64`):

### Hardware-Empfehlung nach Betriebsmodus

| Zielgerät | OpenAI-Proxy (`SKIP_LOCAL_SPEECH=true`) | Lokales Whisper + Piper | Lokales LLM (z. B. Qwen3.5-9B) |
| :--- | :--- | :--- | :--- |
| **Synology DS723+** *(Ryzen R1600, 2C/4T, ab 2 GB RAM)* | **Optimal** (~350 MB RAM, 24/7 direkt neben dem NAS-MediaServer) | Ab ≥ 4–8 GB RAM mit `WHISPER_MODEL=base` | Nicht empfohlen (zu langsam ohne GPU) |
| **Raspberry Pi 5** *(8/16 GB, `arm64`)* | Sehr gut *(Images für `arm64` bauen)* | **Gut** (4 schnelle Kerne) | Machbar bis 3B/4B (~10–14 tok/s) |
| **Mini-PC / Laptop mit GPU** *(Vulkan / ROCm / Apple Silicon)* | Optimal | Optimal | **Optimal** (> 30 tok/s in Echtzeit) |

### Bundle erstellen

```bash
make release-bundle
```

Das Skript baut und exportiert alle benötigten Docker-Images (`customvocat-server`, `customvocat-searmcp`, `searxng/searxng`) inklusive Piper-Stimme (`de_DE-thorsten-medium`) in ein einzelnes Archiv unter `dist/customvocat-server-<DATUM>.tar`.

### Auf einer Synology NAS (z. B. DS723+) oder Linux-Server einrichten

1. **Bundle kopieren & entpacken** (z. B. nach `/volume1/docker/`):
   ```bash
   tar -xf customvocat-server-*.tar
   cd customvocat-server-*
   cp .env.example .env
   ```
2. **`.env` für den schlanken OpenAI-Proxy-Modus anpassen** *(ideal für 2 GB RAM auf der Synology)*:
   ```env
   SKIP_LOCAL_SPEECH=true
   REALTIME_UPSTREAM_URL=wss://api.openai.com/v1/realtime
   OPENAI_REALTIME_MODEL=gpt-realtime-1.5
   # Optional (leer lassen, wenn dein Key direkt in der VoCat Web-UI steht):
   OPENAI_API_KEY=
   ```
3. **Images laden & starten** (auf der Synology per SSH mit `sudo`):
   ```bash
   sudo ./load-and-start.sh
   ```
   *(Das Skript führt `docker load -i images.tar.gz` und `docker compose up -d` automatisch aus. Danach erscheinen die Container auch im **Synology Container Manager**.)*
4. **Health-Check prüfen:**
   ```bash
   curl -s http://127.0.0.1:8765/health
   ```
   Unter `mcp.tools` sollten alle lokalen Werkzeuge (`web_search`, `web_research`, `upnp_list_servers`, `upnp_search_audio`, `upnp_browse`, `radio_search`, `image_search`, `yt_search_audio`) sichtbar sein, sowie `yt_cache` mit `ttl_hours: 24`.
5. **In der VoCat Web-UI eintragen:**
   - **Realtime URL:** `ws://<NAS-IP>:8765/v1/realtime/proxy`
   - **Modell:** `gpt-realtime-1.5`
   - **API-Key:** dein OpenAI-Key (`sk-…`)

!!! tip "Synology DSM-Firewall & optionales Headless-Playwright"
    Wenn die Synology-Firewall aktiv ist, lege unter **DSM → Systemsteuerung → Sicherheit → Firewall** eine Regel an, die das Docker-Subnetz (`172.16.0.0` / Maske `255.240.0.0`) zulässt – sowie TCP-Port `8765` aus dem Heimnetz für deinen VoCat. So funktionieren DNS, `upnp-mcp` (Port `8932`) und SearXNG ohne Reibung.
    Wenn du auf dem NAS zusätzlich **Headless-Playwright** für Webseiten-Automatisierung nutzen möchtest, trage in `.env` `PLAYWRIGHT_MCP_URL=http://playwright:8931/mcp` ein und starte mit `sudo docker compose --profile playwright up -d` (sonst wird `playwright` einfach ohne Fehler übersprungen).

### Wichtigste `.env`-Einstellungen

| Variable | Standard | Beschreibung |
| :--- | :--- | :--- |
| `REALTIME_UPSTREAM_URL` | *(leer)* | Für OpenAI-Proxy `wss://api.openai.com/v1/realtime` oder für Gemini Live `gemini` setzen (routet dann auch `/v1/realtime` direkt weiter) |
| `OPENAI_API_KEY` | *(leer)* | Optionaler Fallback-Key für den OpenAI-Proxy (falls nicht in der VoCat Web-UI eingetragen) |
| `GEMINI_API_KEY` | *(leer)* | Google AI Studio API-Key (`AIza…`) für `/v1/realtime/gemini` (alternativ direkt in der VoCat Web-UI eintragbar) |
| `GEMINI_LIVE_MODEL` | `gemini-2.5-flash-native-audio-preview-12-2025` | Standardmodell für Gemini Live (wird automatisch genutzt, falls in VoCat noch `gpt-…` steht) |
| `GEMINI_LIVE_VOICE` | `Aoede` | Standardstimme für Gemini Live (`Aoede`, `Kore`, `Puck`, `Charon`, `Fenrir`, `Leda`, `Orus`, `Zephyr`) |
| `SKIP_LOCAL_SPEECH` | `false` | Auf `true` setzen, wenn **nur** OpenAI-Proxy / Gemini-Adapter genutzt werden (spart RAM, lädt kein Whisper/Piper) |
| `LLM_BASE_URL` | `http://host.docker.internal:1234/v1` | OpenAI-kompatible Chat-API im lokalen Modus (LM Studio `:1234/v1`, Ollama `:11434/v1`, OpenAI oder `llama-server`) |
| `LLM_MODEL` | `auto` | Bei `auto` erkennt der Server automatisch das geladene Modell über `/v1/models` |
| `LLM_DISABLE_THINKING` | `true` | Schaltet Qwen3/3.5 Thinking-Blöcke ab für kurze Sprachantwort-Latenzen |
| `WHISPER_MODEL` | `small` | Spracherkennung im lokalen Modus: `tiny`, `base`, `small`, `medium`, `large-v3-turbo` |
| `PIPER_VOICE` | `de_DE-thorsten-medium` | Deutsche Standardstimme offline im Image; andere Stimmen werden beim Start automatisch geladen |
| `VOCAT_SERVER_API_KEY` | *(leer)* | Optionales gemeinsames Passwort für den Zugriff auf den lokalen WebSocket-Server |
| `YT_CACHE_TTL_HOURS` | `24` | Maximale Aufbewahrungsdauer gecachter `yt-dlp`-MP3s in Stunden (strikt ab Download) |
| `YT_CACHE_MAX_MB` | `512` | Maximale Cache-Größe für `yt-dlp`-MP3s in MB |
| `PLAYWRIGHT_MCP_URL` | `http://host.docker.internal:8931/mcp` | URL für Playwright-MCP (`http://playwright:8931/mcp` bei `--profile playwright`) |

---

## 5. Erweiterbarkeit über MCP

### Externe MCP-Server für VoCat anbinden

In `realtime_server/mcp_servers.json` kannst du beliebige Streamable-HTTP MCP-Server eintragen. Alle aktivierten Werkzeuge werden automatisch sowohl dem lokalen LLM als auch dem OpenAI-Proxy bereitgestellt:

```json
{
  "mcpServers": {
    "upnp_media": {
      "type": "http",
      "url": "http://host.docker.internal:8932/mcp",
      "allow_tools": ["upnp_list_servers", "upnp_search_audio", "upnp_browse", "radio_search", "image_search", "yt_search_audio"],
      "enabled": true
    }
  }
}
```

### VoCat selbst als MCP-Gerät steuern

VoCat bietet unter `http://<IP>/mcp` einen eigenen **JSON-RPC 2.0 MCP-Endpunkt** an. Damit können externe KI-Agenten (z. B. Claude, OpenAI Agents oder eigene Skripte) direkt Bilder auf VoCat anzeigen, Audio abspielen, Timer setzen oder den Gerätestatus abfragen.
