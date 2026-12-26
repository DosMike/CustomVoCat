# Web-UI, KI-Server & Deployment

## 1. Eingebaute Web-UI (`http://<IP>/`)

Jeder CustomVoCat hostet seine eigene Web-Oberfläche direkt auf dem ESP32-S3 (erreichbar über `http://<IP>/` oder `http://vocat.local/`). Dort konfigurierst du ohne Kabel oder Software:

- **System Status:** IP, WLAN-Signal (RSSI), Akku-Status, Medienplayer, freier RAM/PSRAM, UPnP-UUID.
- **WLAN & Gerät:** WLAN-Scan, Live-Verbindungstest vor dem Speichern, Gerätename, Lautstärke, Display-Helligkeit, WakeWord an/aus, Ruhemodus (`clock` / `off` / `never`).
- **KI / Realtime Endpoint:** WebSocket-URL, Modellname, API-Key (wird maskiert angezeigt).
- **Zeitzone & Timer:** Browser-Zeitzone übernehmen, Timer/Wecker erstellen & löschen, Alarm stoppen, eigene Alarm-Audio-URL.
- **Bild anzeigen:** Bild-URL oder direkte Datei-Übertragung ans runde Display.
- **Diagnose & Betriebsprotokoll:** Aktives Fehler-Banner und die letzten 32 System-/Netzwerk-/KI-Ereignisse.

---

## 2. Die drei KI-Betriebsmodi im Vergleich

CustomVoCat unterstützt drei Betriebsarten – umstellbar direkt über die **Realtime-URL** in der Web-UI:

| Modus | Realtime-URL in VoCat Web-UI | API-Key in Web-UI | Vorteile |
| :--- | :--- | :--- | :--- |
| **1. OpenAI-Proxy (Empfohlen)** | `ws://<SERVER-IP>:8765/v1/realtime/proxy` | Dein OpenAI Key (`sk-…`) *(oder in Server `.env`)* | Echte, extrem schnelle OpenAI-Stimme (`gpt-realtime-1.5`) **plus alle lokalen LAN-Tools** (UPnP/NAS, Radio, Bildersuche, Websuche, Playwright) |
| **2. Vollständig lokal** | `ws://<SERVER-IP>:8765/v1/realtime` | leer *(oder `VOCAT_SERVER_API_KEY`)* | 100 % privat ohne Cloud: Whisper STT + lokales LLM (LM Studio, Ollama oder gebündeltes `llama.cpp`) + Piper TTS |
| **3. OpenAI Cloud direkt** | *(leer lassen)* oder `wss://api.openai.com/v1/realtime` | Dein OpenAI Key (`sk-…`) | Kein eigener Server nötig; nutzt alle Geräte-Tools (Timer, Status, Lautstärke, Medien-URL), aber keine lokalen LAN-MCPs |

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

## 4. Portables Offline-Docker-Release-Bundle (für anderen Rechner / Mini-PC / NAS)

Für ein kompaktes Deployment auf einem zweiten Rechner (z. B. Home-Server oder Mini-PC mit LM Studio, Ollama oder OpenAI-Proxy) gibt es ein fertiges **Offline-Docker-Bundle**:

### Bundle erstellen

```bash
make release-bundle
```

Das Skript baut und exportiert alle benötigten Docker-Images (`customvocat-server`, `customvocat-searmcp`, `searxng/searxng`) inklusive Piper-Stimme (`de_DE-thorsten-medium`) in ein einzelnes Archiv unter `dist/customvocat-server-<DATUM>.tar`.

### Auf dem Zielrechner auspacken & starten

```bash
tar -xf customvocat-server-*.tar
cd customvocat-server-*
cp .env.example .env
# .env nach Wunsch anpassen (siehe unten)
docker load -i images.tar.gz
docker compose up -d
```

### Wichtigste `.env`-Einstellungen

| Variable | Standard | Beschreibung |
| :--- | :--- | :--- |
| `LLM_BASE_URL` | `http://host.docker.internal:1234/v1` | OpenAI-kompatible Chat-API (z. B. LM Studio `:1234/v1`, Ollama `:11434/v1`, OpenAI oder `llama-server`) |
| `LLM_MODEL` | `auto` | Bei `auto` erkennt der Server automatisch das geladene Modell über `/v1/models` |
| `LLM_DISABLE_THINKING` | `true` | Schaltet Qwen3/3.5 Thinking-Blöcke ab für kurze Sprachantwort-Latenzen |
| `OPENAI_API_KEY` | *(leer)* | Optionaler Fallback-Key für `/v1/realtime/proxy` (falls nicht in der VoCat Web-UI eingetragen) |
| `SKIP_LOCAL_SPEECH` | `false` | Auf `true` setzen, wenn **nur** der OpenAI-Proxy genutzt wird (spart RAM, lädt kein Whisper/Piper) |
| `WHISPER_MODEL` | `small` | Spracherkennung: `tiny`, `base`, `small`, `medium`, `large-v3-turbo` |
| `PIPER_VOICE` | `de_DE-thorsten-medium` | Deutsche Standardstimme offline im Image; andere Stimmen werden beim Start automatisch geladen |
| `VOCAT_SERVER_API_KEY` | *(leer)* | Optionales gemeinsames Passwort für den Zugriff auf den lokalen WebSocket-Server |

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
      "allow_tools": ["upnp_list_servers", "upnp_search_audio", "upnp_browse", "radio_search", "image_search"],
      "enabled": true
    }
  }
}
```

### VoCat selbst als MCP-Gerät steuern

VoCat bietet unter `http://<IP>/mcp` einen eigenen **JSON-RPC 2.0 MCP-Endpunkt** an. Damit können externe KI-Agenten (z. B. Claude, OpenAI Agents oder eigene Skripte) direkt Bilder auf VoCat anzeigen, Audio abspielen, Timer setzen oder den Gerätestatus abfragen.
