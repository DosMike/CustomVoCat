# CustomVoCat

Eigenständige Open-Source-Firmware, Hardware-Level **QEMU-Emulator**, eigenes **„Hey, VoCat!“**-WakeWord-Modell und lokaler **OpenAI-Realtime-/MCP-Server** für das **Espressif ESP-VoCat v1.2** AI Development Kit (ESP32-S3, 1,85″ 360×360 rundes QSPI-Touch-Display, Dual-Mikrofon-Array + ES7210, ES8311 + 3W Lautsprecher, kapazitiver Kopf-Touchsensor, TI BQ27220 Akku-Sensor, Status-LED).

> **Ausführliches Benutzerhandbuch (Deutsch):** [user-docs/docs/index.md](user-docs/docs/index.md) (gebaut als statische ReadTheDocs-Seite unter [docs/index.html](docs/index.html) für GitHub Pages — lokal vorschauen mit `make docs-serve`).

## Hauptfunktionen

- **Eigenes lokales WakeWord („Hey, VoCat!“):** Selbst trainiertes, 18,6 KB kompaktes Int8-DS-CNN-Modell direkt auf dem ESP32-S3 (auch in QEMU aktiv, reproduzierbare Trainingspipeline in `wakeword_trainer/`) + zuverlässiger kapazitiver Kopf-Touchsensor (direkter ESP32-S3-Touch-V2-Treiber mit Hysterese: kurz tippen = Sprache, lang halten = Stopp/Stumm).
- **Full-Duplex Sprachassistent & Barge-In:** OpenAI Realtime API (`ws://` / `wss://`, 24 kHz PCM16) direkt, über den **OpenAI-Realtime-Proxy** (`/v1/realtime/proxy`), den **Google Gemini Live Adapter** (`/v1/realtime/gemini`) oder **100 % lokal** ohne Cloud (`Qwen3.5` / LM Studio / Ollama + `faster-whisper` + `Piper TTS`). Echokompensation (ESP-SR Full-Duplex AEC + Peak-Hold-Referenz) erlaubt Dazwischenreden ohne Selbst-Auslösung; `end_session` beendet Gespräche nach Medienstart sauber.
- **Medien, UPnP/DLNA, Internetradio & `yt-dlp`-Audio:** Natives MP3- & WAV-Streaming, lokale UPnP/DLNA-Suche mit automatischer Ordner-Playlist, Internetradio (`radio_search`), **YouTube/SoundCloud/ARD Audiothek** per `yt_search_audio` + `/yt-audio` MP3-Stream (Cache automatisch nach max. 24 h gelöscht), Touch-Steuerleiste mit **Lauftext (Marquee)** für lange Titel sowie eigener UPnP-MediaRenderer.
- **Rundes 360×360 Touch-UI:** Animiertes Begleiter-Gesicht mit Einschlaf-Animation & gedimmter Uhr, deutscher Zeichensatz (`Ä Ö Ü ß °`), Bildanzeige per Sprache (`image_search` + `/image-proxy`), dauerhaft erreichbare Mikrofon-Stumm-Taste und Wisch-Menü (`EINSTELLUNGEN`, `TIMER`, `AKKU`, `NEUSTART`).
- **Timer, Wecker & Akku (BQ27220):** Bis zu 3 persistente Timer/Wecker (auch wiederkehrend `daily` / `weekdays`, ansteigender Piepton oder UPnP-/Radio-Weckton, KI-Wakeup) sowie Ladestand in % & Restlaufzeit inkl. roter `< 20 %`-Warnung.
- **Web-UI & MCP-Erweiterbarkeit:** Eingebaute Weboberfläche (`http://<ip>/`) inkl. sicherem Setup-AP mit QR-Code & WLAN-Verbindungstest, Provider-Dropdown (**OpenAI / Gemini Live / Lokal**) mit vorgefilterten Modell-/Stimm-Presets, `[x] Manuell`-Freitext & Live-Validierung, 1023-Zeichen-Systemprompt, Geräte-MCP (`POST /mcp`) sowie erweiterbarem Server-MCP-Host (`upnp_media`, `yt-dlp`, `searmcp`/SearXNG, optionales `playwright`-Profil).
- **Aktualisieren ohne Datenverlust:** Schritt-für-Schritt-Anleitung für Firmware-, NAS-, `yt-dlp`- & Doku-Updates unter [user-docs/docs/updates.md](user-docs/docs/updates.md).

## Projektstruktur

```text
CustomVoCat/
├── firmware/                  # ESP-IDF (>= 5.5) Firmware für ESP-VoCat v1.2 (ESP32-S3)
├── realtime_server/           # Lokaler Realtime-Server, OpenAI-Proxy, Gemini-Live-Adapter, UPnP/yt-dlp-MCP & Bundle
│   └── searmcp/               # Eingebetteter SearMCP Web-Suche/Research-MCP-Server (für SearXNG)
├── wakeword_trainer/          # PyTorch-Trainingspipeline & Int8-C-Exporter für „Hey, VoCat!“
├── user-docs/                 # MkDocs-Quellen (ReadTheDocs-Theme) für das Benutzerhandbuch
├── docs/                      # Gebaute statische Benutzerdoku (GitHub Pages)
├── notes/                     # Technische Hardware-, SDK- & Architektur-Notizen (HARDWARE.md, ARCHITECTURE.md)
├── qemu/                      # Gepatchtes espressif/qemu für ESP-VoCat v1.2 (führt echte .bin/.img aus)
├── emulator/                  # Desktop-GUI (Tkinter + Pillow + PortAudio) für QEMU & HAL-Simulator
├── hal/ & app/                # Schlanke C-HAL & schneller nativer Desktop-Simulator
└── Makefile                   # Alle Build-, Emulator-, Server-, Bundle- & Doku-Targets
```

## Quickstart

### 1. CustomVoCat Firmware bauen, in QEMU testen & flashen

```bash
make fw-docker-build    # Baut ESP-IDF 5.5 Firmware + 16MB Image (firmware/build/custom_vocat-16mb.img)
make qemu-run-custom    # Startet die Firmware im QEMU-GUI -> Web-UI & MCP unter http://localhost:8080/
```

Auf echte **ESP-VoCat v1.2** Hardware flashen (USB-C, bestehende NVS-Einstellungen bleiben erhalten):
```bash
docker run --rm --device=/dev/ttyACM0 \
  -v "$(pwd)/firmware/build:/build" -w /build \
  espressif/idf:release-v5.5 \
  python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  --before default_reset --after hard_reset \
  write_flash "@flash_args"
```
*(Alternativ lokal mit ESP-IDF ≥ 5.5: `make fw-build && cd firmware && idf.py flash monitor`.)*

### 2. Server-Stack starten (Lokal, OpenAI-Proxy oder NAS-Bundle)

- **Lokal auf Linux-PC/Laptop** (mit Vulkan-GPU `llama-server` + Whisper + Piper + UPnP/yt-dlp-MCP):
  ```bash
  make local-rt-download  # Optional: lädt Qwen3.5-9B-Q4_K_M.gguf nach realtime_server/models/
  make local-rt-up        # Startet Server-Stack auf Port 8765
  ```
- **Portables Offline-Docker-Bundle** (z. B. für Synology NAS oder Raspberry Pi 5):
  ```bash
  make release-bundle     # Erzeugt dist/customvocat-server-<DATUM>.tar
  ```
  Auf dem Zielsystem `.env.example` nach `.env` kopieren (für schlanken OpenAI-Proxy auf einem NAS: `SKIP_LOCAL_SPEECH=true` und `REALTIME_UPSTREAM_URL=wss://api.openai.com/v1/realtime`), optional `--profile playwright` für headless Browser-Steuerung dazustarten und `./load-and-start.sh` ausführen.

### 3. QEMU-Emulator & Benutzerhandbuch

```bash
make qemu-build         # Baut gepatchtes qemu-system-xtensa für ESP-VoCat v1.2
make qemu-fetch-roms    # Lädt offizielle Espressif ESP-VoCat v1.2 Beispiel-Binaries
make qemu-test          # Automatisierter QEMU-Hardwaretest
make docs-serve         # Lokale Vorschau des Benutzerhandbuchs auf http://127.0.0.1:8000
make docs-build         # Baut statische GitHub-Pages-Doku nach docs/
```
