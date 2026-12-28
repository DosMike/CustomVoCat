# Aktualisieren & Updates

Diese Seite zeigt Schritt für Schritt, wie du jede einzelne Komponente von CustomVoCat sauber auf den neuesten Stand bringst – **ohne dass deine Einstellungen verloren gehen**.

---

## Kurzübersicht: Was muss wann aktualisiert werden?

| Änderung im Repository | Betroffene Komponente | Kurzbefehl |
| :--- | :--- | :--- |
| Änderungen unter `firmware/` (UI, Display, Audio, Barge-In, Web-UI, WakeWord) | **ESP-VoCat Firmware** | `make fw-docker-build` → USB-Flash (`@flash_args`) |
| Änderungen unter `realtime_server/` (`server.py`, `gemini_live_adapter.py`, `upnp_mcp_server.py`, `yt_audio.py`, `mcp_host.py`) | **Server-Stack** (Lokal & NAS) | Lokal: `make local-rt-up`<br>NAS: Server-Image exportieren → `docker load` → `docker compose up -d` |
| Änderungen unter `realtime_server/searmcp/` oder `searxng/` | **SearMCP / Komplett-Bundle** | Lokal: `make local-rt-up`<br>NAS: `make release-bundle` → `./load-and-start.sh` |
| Änderungen unter `emulator/` oder `qemu/` | **Desktop-Emulator / QEMU** | `make emu` (bzw. `make qemu-build` bei QEMU-Hardware-Patches) |
| Änderungen unter `user-docs/` | **Benutzerhandbuch** | `make docs-build` |

---

## 1. Repository auf den neuesten Stand bringen

Auf deinem Entwicklungsrechner im Projektordner:

```bash
git pull
```

---

## 2. ESP-VoCat Firmware aktualisieren (per USB)

1. **Firmware neu bauen** *(per Docker ohne lokale ESP-IDF-Installation)*:
   ```bash
   make fw-docker-build
   ```
   *(Alternativ mit lokal installiertem ESP-IDF ≥ 5.5: `make fw-build`.)*
2. **VoCat per USB-C anschließen** und über `@flash_args` flashen:
   ```bash
   docker run --rm --device=/dev/ttyACM0 \
     -v "$(pwd)/firmware/build:/build" -w /build \
     espressif/idf:release-v5.5 \
     python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
     --before default_reset --after hard_reset \
     write_flash "@flash_args"
   ```

!!! tip "Einstellungen bleiben erhalten!"
    Beim Flashen mit `@flash_args` bleibt die **NVS-Partition** komplett unangetastet: WLAN-Zugangsdaten, API-Keys, Realtime-URL, Systemprompt, Lautstärke, Helligkeit, Zeitzone und gespeicherte Wecker/Timer bleiben automatisch erhalten.

!!! note "Optional: Komplett-Backup des 16-MB-Flashs sichern"
    ```bash
    docker run --rm --device=/dev/ttyACM0 \
      -v "$(pwd):/out" \
      espressif/idf:release-v5.5 \
      python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
      read_flash 0x0 0x1000000 /out/vocat-backup-16mb.bin
    ```

---

## 3. Server auf Synology NAS oder Zweitrechner aktualisieren

### Variante A: Schnelles Update (nur `customvocat-server`, empfohlen im Alltag)

Wenn sich nur `server.py`, `gemini_live_adapter.py`, `upnp_mcp_server.py`, `yt_audio.py` oder `mcp_host.py` geändert haben, müssen `searxng` und `searmcp` **nicht** neu übertragen werden:

1. **Auf deinem Entwicklungsrechner** neues Image bauen und kompakt exportieren:
   ```bash
   docker build -t customvocat-server:latest realtime_server
   mkdir -p dist/nas-update
   cp realtime_server/docker-compose.release.yml dist/nas-update/docker-compose.yml
   cp realtime_server/mcp_servers.json dist/nas-update/mcp_servers.json
   docker save customvocat-server:latest | gzip -1 > dist/nas-update/customvocat-server-update.tar.gz
   ```
2. **Die 3 Dateien aufs NAS kopieren** *(per `scp` oder DSM File Station in deinen CustomVoCat-Ordner – bestehende `docker-compose.yml` und `mcp_servers.json` überschreiben, **`.env` auf dem NAS nicht anfassen!**)*:
   ```bash
   scp dist/nas-update/* <NAS-USER>@<NAS-IP>:/volume1/docker/customvocat/
   ```
3. **Auf dem NAS per SSH** Image laden und die betroffenen Container neu starten:
   ```bash
   cd /volume1/docker/customvocat
   sudo docker load -i customvocat-server-update.tar.gz
   sudo docker compose up -d --force-recreate upnp-mcp vocat-realtime
   ```
   *(Falls du zusätzlich das Headless-Playwright-Profil nutzt: `sudo docker compose --profile playwright up -d --force-recreate upnp-mcp vocat-realtime`.)*
4. **Prüfen & aufräumen:**
   ```bash
   curl -s http://127.0.0.1:8765/health
   rm -f customvocat-server-update.tar.gz
   sudo docker image prune -f
   ```

### Variante B: Komplettes Offline-Bundle aktualisieren (inkl. `searmcp` & `searxng`)

Wenn auch `realtime_server/searmcp/` oder `searxng/` aktualisiert wurden:

1. Auf dem Entwicklungsrechner neu paketieren:
   ```bash
   make release-bundle
   ```
2. Das neue Archiv `dist/customvocat-server-<DATUM>.tar` aufs NAS kopieren und entpacken.
3. Deine bestehende **`.env`** in den neuen Ordner kopieren (oder die Dateien über den bestehenden Ordner kopieren, ohne `.env` zu überschreiben) und starten:
   ```bash
   sudo ./load-and-start.sh
   ```

### `yt-dlp` auf den neuesten Stand bringen (bei YouTube-Änderungen)

YouTube ändert gelegentlich sein Streaming-Protokoll. Um `yt-dlp` im Server-Image frisch aus PyPI zu ziehen:

```bash
docker build --no-cache -t customvocat-server:latest realtime_server
```
Danach wie in **Variante A** aufs NAS laden (bzw. lokal `make local-rt-up`).

---

## 4. Lokalen Entwicklungs-Stack aktualisieren (PC / Laptop)

Auf dem Linux-Rechner, auf dem du entwickelst oder lokal mit LM Studio / Ollama / Vulkan-LLM arbeitest:

```bash
make local-rt-up
```

Dieser Befehl baut `customvocat-server:latest` und `customvocat-searmcp:latest` bei Codeänderungen automatisch neu (`docker compose up -d --build`) und startet geänderte Container direkt neu.

Optional für das Headless-Playwright-Profil:
```bash
docker compose -f realtime_server/docker-compose.yml --profile playwright pull
docker compose -f realtime_server/docker-compose.yml --profile playwright up -d
```

---

## 5. Emulator, WakeWord-Modell & Benutzerhandbuch aktualisieren

- **Emulator-Bridge / GUI:**
  ```bash
  make emu
  ```
  *(Nur bei Änderungen an QEMU-Hardwaremodellen unter `qemu/vocat_hw/`: `make qemu-build`.)*
- **Eigenes WakeWord-Modell („Hey, VoCat!“) nach neuem Training übernehmen:**
  ```bash
  .venv-ww/bin/python wakeword_trainer/train_and_export.py
  make fw-docker-build
  ```
  Anschließend wie in Schritt 2 per USB flashen.
- **Statisches Benutzerhandbuch (`docs/`) neu bauen:**
  ```bash
  make docs-build
  # Lokale Vorschau im Browser unter http://127.0.0.1:8000:
  make docs-serve
  ```
