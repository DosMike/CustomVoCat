# CustomVoCat

Custom Firmware & Hardware-Level **QEMU Emulator** für das **Espressif ESP-VoCat v1.2** AI Development Kit (ESP32-S3, 1.85" 360×360 rundes QSPI-Touch-Display, Dual-Mikrofon-Array + ES7210, ES8311 + 3W Speaker, 2× Gehäuse-Touchpads, Status-LED).

## Projektstruktur

```text
CustomVoCat/
├── docs/
│   ├── HARDWARE.md                    # Verifizierte Specs, Pinout (v1.2 & v1.0 Diffs), I²C-Adressen
│   ├── SDK_AND_ECOSYSTEM.md           # ESP-IDF >= 5.5, espressif/esp_vocat BSP, LVGL, ESP-SR, Community-Links
│   ├── ARCHITECTURE.md                # Architektur (QEMU + HAL-Simulator + ESP-IDF Firmware)
│   └── reference/fetch_official_docs.sh
├── qemu/                              # Gepatchtes espressif/qemu für ESP-VoCat v1.2 (führt echte .bin aus!)
│   ├── Dockerfile.build               # Reproduzierbarer Ubuntu 24.04 QEMU-Builder
│   ├── apply_vocat_hw.py              # Patcht VoCat-Peripherie sauber in espressif/qemu
│   ├── build_qemu.sh                  # Baut qemu/build/qemu-system-xtensa
│   ├── fetch_official_bins.sh         # Lädt offizielle ESP-VoCat v1.2 Firmwares herunter
│   └── vocat_hw/                      # Unsere ESP-VoCat Hardware-Modelle für QEMU:
│       ├── vocat_shm.h / vocat_bridge.c   # Lock-freier Shared-Memory-Bus (FB + Touch + Pads + Audio)
│       ├── esp32s3_gpspi.c                # SPI2 + GDMA + ST77916 QSPI Display (360×360 RGB565)
│       ├── esp32s3_i2c.c                  # I2C0/1 + CST816S, ES8311, ES7210, BQ27220, BMI270
│       ├── esp32s3_i2s.c                  # I2S0/1 + GDMA Full-Duplex Speaker & Mic Streaming
│       ├── esp32s3_ledc.c                 # LEDC PWM Backlight (GPIO44)
│       └── esp32s3_sens.c                 # ESP32-S3 Touch Sensor V2 (TOUCH_PAD1/2 CH6/CH7)
├── emulator/                          # Desktop-GUI (Tkinter + Pillow + PortAudio)
│   ├── Makefile                       # Baut libvocat_emu.so (HAL-Sim) & libvocat_qemu_bridge.so (QEMU-Bridge)
│   ├── src/hal_emulator.c             # Nativer HAL-Simulator
│   ├── src/qemu_shm_client.c          # Host PortAudio + SHM-Client für QEMU
│   └── ui/vocat_emu.py                # 360×360 rundes VoCat-Gehäuse, Maus=Touch, Pads, LED, VU-Meter
├── hal/include/vocat_hal.h            # Einheitliche C-HAL für Custom-Firmware
├── app/src/vocat_app.c                # Custom-Firmware-Logik (läuft im HAL-Sim & auf ESP32-S3/QEMU)
├── firmware/                          # ESP-IDF (>= 5.5) Projekt mit espressif/esp_vocat BSP
└── realtime_server/                   # 100% lokaler OpenAI-Realtime-Ersatz (Qwen3.5 Vulkan + Whisper + Piper)
```

## Quickstart

### 1. Offizielle ESP-VoCat v1.2 Firmwares direkt im QEMU-Emulator starten
```bash
make qemu-run-display        # Offizielle ESP-BSP Display-Animation (ST77916 + LVGL)
make qemu-run-lvgl           # Offizielle ESP-BSP LVGL-Demos (interaktiv per Touch!)
make qemu-run-audio-photo    # Offizielle ESP-BSP Display + Audio + Photo Demo (mit Speaker-WAV!)
make qemu-run ROM=deine.bin  # Beliebige ESP32-S3 ESP-VoCat .bin/.img Datei
```
*(Falls QEMU oder ROMs noch nicht gebaut/geladen sind: `make qemu-build && make qemu-fetch-roms`.)*

### 2. Automatisierte Tests ausführen
```bash
make qemu-test    # Bootet 3 offizielle ESP-VoCat v1.2 Binaries in QEMU & prüft Rendering/Peripherie
make emu-test     # Prüft den nativen HAL-Simulator
```

### 3. Schneller nativer HAL-Simulator (<1s Build)
```bash
make emu-run
```

### 4. CustomVoCat Firmware (All-in-One on-device) bauen, im QEMU testen & flashen

Alle 5 Features laufen komplett nativ auf dem ESP32-S3 (ohne Relay-Server):
- **WakeWord**: ESP-SR WakeNet9 (`wn9_hiesp` / *"Hi, ESP"*) + Touch Pad 1 (Push-to-Talk)
- **OpenAI Realtime API (`ws://` & `wss://`)**: Direktes `wss://api.openai.com/v1/realtime` **oder** lokaler Server `ws://<laptop-ip>:8765/v1/realtime` ohne API-Key (24 kHz PCM16, Server VAD, lokale Display- & Media-Tool-Calls)
- **MCP Image Presentation** (`POST /mcp`): `display_show_image` (URL / Base64 / SPIFFS JPEG/PNG/BMP via `stb_image`), `display_show_status`, `display_clear`, `display_set_brightness`, `display_list_images`
- **MCP Media Player + UPnP AV / DLNA** (`POST /mcp` + SSDP `239.255.255.250:1900` + `/upnp/description.xml`): HTTP/HTTPS & SPIFFS WAV + MP3 (`minimp3`)
- **ESP Web Config Server** (`http://<ip>/` + Captive Portal `VoCat-Setup` auf echter Hardware): Wi-Fi, OpenAI Key/Model/Voice/Prompt, WakeWord, MCP Bearer Token, Lautstärke, Helligkeit, Bild-Upload

```bash
make fw-docker-build    # Baut ESP-IDF 5.5 Firmware + 16MB Flash-Image (firmware/build/custom_vocat-16mb.img)
make qemu-run-custom    # Startet die Custom-Firmware im QEMU-GUI -> Web UI & MCP auf http://localhost:8080/
```

Auf echte ESP-VoCat v1.2 Hardware flashen (USB-C):
```bash
esptool.py --chip esp32s3 -b 460800 write_flash 0x0 firmware/build/custom_vocat-16mb.img
```
(oder lokal mit ESP-IDF >= 5.5: `make fw-build && cd firmware && idf.py flash monitor`)

### 5. Lokaler OpenAI-Realtime-Ersatzserver (Option A: Qwen3.5 + faster-whisper + Piper)
Komplett ohne Cloud / OpenAI-API-Key auf dem Linux-Laptop (AMD Radeon 780M Vulkan + CPU):
```bash
make local-rt-download  # Lädt Qwen3.5-9B-Q4_K_M.gguf (~5.6 GB) nach realtime_server/models/
make local-rt-up        # Startet llama-server (Vulkan) + vocat-realtime auf Port 8765
```
Danach in der VoCat Web UI (`http://<vocat-ip>/`) unter **Realtime URL** einfach `ws://<laptop-ip>:8765/v1/realtime` (in QEMU: `ws://10.0.2.2:8765/v1/realtime`) eintragen — der OpenAI API Key bleibt leer. Details in [realtime_server/README.md](realtime_server/README.md).
