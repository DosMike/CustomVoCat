# Projekt-Architektur: Custom Firmware + Desktop Emulator

## Leitprinzip: „Write Once, Run on Emulator & ESP-VoCat“

Die Custom-Firmware-Logik lebt vollständig in **`app/`** und kennt weder Linux noch ESP-IDF direkt.
Sie spricht ausschließlich gegen das schlanke, deterministische C99-Interface in **`hal/include/vocat_hal.h`**.

```
                  ┌──────────────────────────────────┐
                  │         app/ (Deine Firmware)    │
                  │  UI, State-Machine, Audio-Logik  │
                  │     vocat_app_init / tick        │
                  └────────────────┬─────────────────┘
                                   │ #include "vocat_hal.h"
                  ┌────────────────▼─────────────────┐
                  │      hal/include/vocat_hal.h     │
                  │  Display · Touch · Pads · Audio  │
                  │      LED · Time · Log            │
                  └────────┬───────────────┬─────────┘
                           │               │
           ┌───────────────▼───┐       ┌───▼────────────────────┐
           │     emulator/     │       │       firmware/        │
           │   Linux Desktop   │       │  ESP-IDF (>= 5.5)      │
           │                   │       │                        │
           │ • hal_emulator.c  │       │ • hal_esp_vocat.c      │
           │ • PortAudio (I/O) │       │ • espressif/esp_vocat  │
           │ • vocat_emu.py    │       │ • ST77916 / CST816S    │
           │   (360×360 rund,  │       │ • ES8311 / ES7210      │
           │   Maus=Touch,     │       │ • Touch CH6/CH7 + LED  │
           │   Pads, LED, VU)  │       │                        │
           └───────────────────┘       └────────────────────────┘
```

---

## Warum dieser Aufbau?

1. **Identischer C-Code auf Host und MCU:** Der Emulator kompiliert genau dieselben Quelldateien aus `app/src/` mit `gcc` als native Shared Library (`emulator/build/libvocat_emu.so`). Bugs in UI, State-Machine, Audio-Puffern oder Touch-Logik werden in unter 1 Sekunde auf dem PC gefunden.
2. **Realistisches Hardware-Modell:**
   - **Display:** 360 × 360 px RGB565 Framebuffer mit kreisförmiger Gehäuse-Maske (r = 180 px) und Helligkeits-Simulation (0–100%).
   - **Touchscreen:** Mausklicks und Drag-Gesten im Display-Kreis liefern `(x, y, pressed)` analog zum `CST816S`.
   - **Gehäuse-Touchpads:** Zwei simulierte Touch-Flächen (per GUI-Buttons oder Tasten `1` / `2`) analog zu `TOUCH_PAD1` (CH6) und `TOUCH_PAD2` (CH7).
   - **Audio (Speaker & Mic):** Echtes Full-Duplex 16-Bit PCM über **PortAudio** (Standard 16 kHz Mono/Stereo-kompatibel), inkl. Ringpuffern, Live-Pegelanzeige (VU-Meter), Mic-Mute und Fallback-Modus ohne Soundkarte (z. B. für Headless-Tests).
   - **Status-LED:** Grüne LED wie auf dem MicBoard (`GPIO43`).
3. **Nahtloser Upgrade-Pfad zu LVGL v9:**
   - Aktuell nutzt die HAL einen direkten 360×360 RGB565-Framebuffer (sofort lauffähig ohne externe UI-Abhängigkeiten).
   - Wenn später komplexe Widgets benötigt werden, lässt sich **LVGL v9** direkt in `app/` einhängen — die LVGL-Flush-Funktion schreibt dann einfach in denselben `vocat_hal_display_flush()`-Call, und das LVGL-Input-Device liest `vocat_hal_touch_read()`.

---

## Verzeichnisstruktur

| Pfad | Rolle |
|---|---|
| `docs/` | Verifizierte Hardware-Specs, SDK-Doku, Architektur & Download-Skript für offizielle PDFs |
| `hal/` | Plattform-agnostische C-Header (`vocat_hal.h`) |
| `app/` | Deine eigentliche Custom-Firmware (sowohl ESP-IDF-Komponente als auch Teil des Emulator-Builds) |
| `emulator/` | C-HAL + PortAudio-Backend + Python/Tkinter Desktop-GUI für das runde VoCat-Gerät |
| `firmware/` | Vollständiges ESP-IDF-Projekt (`CMakeLists.txt`, `partitions.csv`, `sdkconfig.defaults`, `esp_vocat` BSP-Anbindung) |
