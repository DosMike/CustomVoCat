# ESP-VoCat SDK & Software-Ökosystem

Überblick über alle offiziellen Espressif-SDKs, Komponenten und Beispiel-Repositories für die ESP-VoCat-Hardware.

---

## 1. Basis-SDK: ESP-IDF

- **Mindestversion:** **ESP-IDF >= 5.5** (zwingend für `espressif/esp_vocat` BSP v1.1.0 und den neuen `esp_driver_touch_sens` V2 Treiber).
- **Target:** `esp32s3`
- **Installation:** https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/
- **Docker-Alternative (ohne lokale Installation):**
  ```bash
  docker run --rm -v "$PWD:/project" -w /project/firmware espressif/idf:release-v5.5 idf.py build
  ```

---

## 2. Offizielles Board Support Package (`espressif/esp_vocat`)

- **Component Registry:** https://components.espressif.com/components/espressif/esp_vocat
- **Quellcode:** https://github.com/espressif/esp-bsp/tree/master/bsp/esp_vocat
- **API-Dokumentation:** https://github.com/espressif/esp-bsp/blob/master/bsp/esp_vocat/API.md

### Abhängigkeiten, die das BSP automatisch mitbringt
| Komponente | Version | Zweck |
|---|---|---|
| `espressif/esp_lcd_st77916` | `*` | QSPI Display-Treiber (360×360) |
| `espressif/esp_lcd_touch_cst816s` | `*` | I²C Touchscreen-Treiber |
| `espressif/esp_lvgl_port` | `^2` | LVGL v9 Port inkl. Mutex & Touch-Indev |
| `espressif/esp_codec_dev` | `~1.5` | Audio-Abstraktion für ES8311 (Speaker) & ES7210 (Mic) |
| `espressif/button` | `^4` | Event-Handling (Click, Double-Click, Long-Press) für Touch-Pads |
| `espressif/led_indicator` | `^2` | Blink-Muster & Steuerung für die grüne Status-LED |

### Wichtige BSP-Funktionen
- **Feature Power Control:** `bsp_feature_enable(BSP_FEATURE_LCD | BSP_FEATURE_SD | BSP_FEATURE_SPEAKER | BSP_FEATURE_MIC, true)`
- **I²C:** `bsp_i2c_init()`, `bsp_i2c_get_handle()`
- **Display (Low-Level ohne LVGL):** `bsp_display_new(&cfg, &panel, &io)`, `bsp_display_brightness_set(0..100)`, `bsp_display_backlight_on/off()`
- **Display (mit LVGL):** `bsp_display_start()`, `bsp_display_lock(ms)`, `bsp_display_unlock()`, `bsp_display_enter_sleep()`
- **Touch (Low-Level):** `bsp_touch_new(NULL, &tp)` → `esp_lcd_touch_read_data(tp)` + `esp_lcd_touch_get_coordinates(...)`
- **Audio:**
  - `bsp_audio_init(const i2s_std_config_t *cfg)` (NULL = Default 48 kHz 16-bit Stereo Duplex)
  - `bsp_audio_codec_speaker_init()` → `esp_codec_dev_set_out_vol()`, `esp_codec_dev_open()`, `esp_codec_dev_write()`
  - `bsp_audio_codec_microphone_init()` → `esp_codec_dev_set_in_gain()`, `esp_codec_dev_open()`, `esp_codec_dev_read()`
- **Touch-Pads:** `bsp_iot_button_create(btn_array, &cnt, BSP_BUTTON_NUM)`
- **LED:** `bsp_led_indicator_create(...)`, `bsp_led_set(handle, on)`
- **Speicher:** `bsp_spiffs_mount()`, `bsp_sdcard_mount()`

### Hinweis zu nicht im BSP enthaltenen Chips (aber auf dem PCB vorhanden)
- **BMI270 (6-Achsen IMU):** Kann direkt über `bsp_i2c_get_handle()` mit dem Bosch BMI270 Treiber angesprochen werden.
- **BQ27220 (Fuel Gauge):** Kann direkt über `bsp_i2c_get_handle()` (I²C-Adresse `0x55`) ausgelesen werden (Akkustand %, Spannung mV, Strom mA).

---

## 3. Weitere offizielle Espressif-Referenzprojekte

| Repository | Beschreibung | Relevanz für Custom-Firmware |
|---|---|---|
| [`espressif/esp-bsp`](https://github.com/espressif/esp-bsp/tree/master/bsp/esp_vocat) | Offizielles BSP + Display/Audio/SD-Beispiele | Basis für unsere `firmware/main/hal_esp_vocat.c` |
| [`espressif/esp-brookesia`](https://github.com/espressif/esp-brookesia/tree/release/v0.6/products/speaker) | Smart-Speaker/Desktop-Companion Referenz-App (Animationen, Emotionen, Wake-Word) | Referenz für `sdkconfig.defaults`, Partitionen, UI & Wake-Word |
| [`espressif/esp-agents-firmware`](https://github.com/espressif/esp-agents-firmware) | Voice-Chat-Firmware für LLM-Backends (OpenAI, Gemini, Private Agents) | Referenz für Full-Duplex Voice-Pipelines |
| [`espressif/esp-sr`](https://github.com/espressif/esp-sr) | Espressif Speech Recognition (AFE, AEC, VAD, WakeNet, MultiNet) | Offline Wake-Word & Echo Cancellation auf dem ESP32-S3 |
| [`eric-rolph/esp-vocat-voice-assistant`](https://github.com/eric-rolph/esp-vocat-voice-assistant/blob/main/AGENTS.md) | Community-Referenz: Direkter OpenAI Realtime WebSocket auf ESP-VoCat v1.2 + ESP-Brookesia | Praktische Hinweise zu PSRAM, AFE→24kHz Resampling, Self-Interruption & USB-Serial/JTAG |

---

## 4. Wichtige `sdkconfig`-Eckpunkte für ESP-VoCat v1.2

```ini
CONFIG_IDF_TARGET="esp32s3"
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y
CONFIG_BSP_I2C_NUM=0
```

> Bei **ESP-VoCat v1.0** muss `CONFIG_ESPTOOLPY_FLASHSIZE_32MB=y` gesetzt und die geänderten Pins (`I2S_DI`, `PA_CTRL`, `LCD_RST`) berücksichtigt werden.
