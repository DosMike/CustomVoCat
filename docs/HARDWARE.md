# ESP-VoCat Hardware Reference

Vollständige Hardware-Dokumentation für das **Espressif ESP-VoCat** AI Development Kit (früherer Projektname: **EchoEar** / chinesisch: 喵伴).
Alle Pinbelegungen wurden direkt aus dem offiziellen Espressif Board Support Package (`espressif/esp-bsp` → `bsp/esp_vocat`) und dem offiziellen User Guide (`espressif/esp-dev-kits` → `docs/en/esp-vocat`) verifiziert.

---

## 1. Übersicht & Hardware-Revisionen

| Merkmal | ESP-VoCat **v1.2** (aktuell / BSP-Standard) | ESP-VoCat **v1.0** (Initial Release) |
|---|---|---|
| **MCU-Modul** | `ESP32-S3-WROOM-1-N16R16VA` | `ESP32-S3-WROOM-2-N32R16V` |
| **CPU** | Dual-Core Xtensa LX7 32-bit, bis 240 MHz + AI/SIMD-Vektorinstruktionen | Identisch |
| **Flash** | **16 MB** (QIO) | **32 MB** |
| **PSRAM** | **16 MB** Octal SPI (80 MHz) | **16 MB** Octal SPI |
| **Funk** | 2.4 GHz Wi-Fi (802.11 b/g/n), Bluetooth 5 (LE) | Identisch |
| **Display** | 1.85" rundes IPS-LCD, **360 × 360 px**, ST77916 (QSPI) | Identisch |
| **Touchscreen** | Kapazitiver Touch **CST816S** (I²C) | Identisch |
| **Gehäuse-Touchpads** | **2×** ESP32-S3 native Touch-Kanäle (CH6 / CH7, für Tap & Slide) | 1× Touch-Kanal |
| **Audio-Ausgabe** | **ES8311** Mono-Codec + **NS4150B** 3W Class-D Amp + 4Ω/3W Speaker | Identisch |
| **Audio-Eingabe** | **ES7210** 4-Ch ADC + Dual-Mikrofon-Array (`LMA3729T381-OY3S`) | Identisch |
| **Codec Power Control** | Dedizierter Enable-Pin (`GPIO48`) | nicht separat |
| **IMU** | Bosch **BMI270** (6-Achsen IMU, I²C) | Identisch |
| **Akku & Power** | 3.7V Li-Ion (650 mAh), **TP4057** Charger (250 mA), **BQ27220** Fuel Gauge, **SAM8108** Power Switch | Identisch |
| **Speicher-Erweiterung** | MicroSD-Slot (1-Bit SDMMC, bis 32 GB) | Identisch |
| **Erweiterungen** | USB-C (Power/Flash/JTAG), Magnet-Pogopin (5V + UART1), I²C-Buchse (`HC-1.25-4PLT`) | ohne I²C-Buchse |

> **Hinweis zur Board-Erkennung:** Die Revisionsnummer (`v1.0` vs. `v1.2`) steht als Silkscreen direkt auf dem CoreBoard PCB. Das offizielle `espressif/esp_vocat` BSP unterstützt standardmäßig **v1.2**.

---

## 2. Platinen-Aufbau (3-Board-Design)

1. **CoreBoard:** `ESP32-S3-WROOM-1`, `ES8311`, `ES7210`, `NS4150B`, `BMI270`, `SY8088AAC` (3.3V Codec DCDC), LCD-FPC, Touch-Foil-Connector, Speaker-Connector, Battery-Connector, MicBoard-Connector.
2. **MicBoard:** Dual-Mikrofon-Array (`LMA3729T381-OY3S`) + grüne Status-LED (`GPIO43`).
3. **BaseBoard:** USB Type-C, MicroSD-Slot, Magnet-Pogopin-Connector (für drehbare Basis), `BQ27220` Fuel Gauge, `TP4057` Charger, `TLV62569` (5V→3.3V DCDC), `SAM8108` Power-Control, `POWER`-, `RST`- und `BOOT`-Taster.

---

## 3. Verifiziertes GPIO-Pinout (ESP-VoCat v1.2)

Quelle: [`espressif/esp-bsp/bsp/esp_vocat/include/bsp/esp_vocat.h`](https://github.com/espressif/esp-bsp/blob/master/bsp/esp_vocat/include/bsp/esp_vocat.h)

### I²C-Bus (Shared System Bus)
| Funktion | GPIO | Hinweise |
|---|---|---|
| `BSP_I2C_SCL` | **GPIO 1** | Shared für ES8311, ES7210, CST816S, BMI270, BQ27220 + `HC-1.25-4PLT` Port |
| `BSP_I2C_SDA` | **GPIO 2** | Externe Pull-ups + interner Pull-up im BSP aktiv |

**Typische I²C-Adressen (7-Bit) am Bus:**
- `ES8311` (Speaker Codec): `0x18` (`ES8311_CODEC_DEFAULT_ADDR`)
- `ES7210` (Mic ADC): `0x40` (`ES7210_CODEC_DEFAULT_ADDR`)
- `CST816S` (Touchscreen): `0x15`
- `BQ27220` (Battery Fuel Gauge): `0x55`
- `BMI270` (6-Achsen IMU): `0x68` (oder `0x69`)

### Display (1.85" 360×360 QSPI IPS LCD — ST77916)
| Funktion | GPIO | Details |
|---|---|---|
| `BSP_LCD_PCLK` (SCLK) | **GPIO 18** | `SPI2_HOST`, bis **80 MHz** |
| `BSP_LCD_DATA0` | **GPIO 46** | QSPI D0 |
| `BSP_LCD_DATA1` | **GPIO 13** | QSPI D1 |
| `BSP_LCD_DATA2` | **GPIO 11** | QSPI D2 |
| `BSP_LCD_DATA3` | **GPIO 12** | QSPI D3 |
| `BSP_LCD_DC` | **GPIO 45** | Data/Command |
| `BSP_LCD_CS` | **GPIO 14** | Chip Select |
| `BSP_LCD_RST` | **GPIO 47** | Reset (**active-HIGH** im BSP; war GPIO 3 auf v1.0) |
| `BSP_LCD_BACKLIGHT` | **GPIO 44** | PWM via LEDC (5 kHz, 10-Bit Resolution, 0..1023) |
| `BSP_LCD_EN` | **GPIO 9** | Power Enable (**active-LOW**, geteilt mit `BSP_SD_EN`) |

- **Farbformat:** `RGB565` (16 Bit/Pixel), **Big-Endian** auf dem SPI-Bus (`BSP_LCD_BIGENDIAN = 1`), `invert_color = true`.
- **Geometrie:** 360 × 360 px kreisförmig (sichtbarer Radius = 180 px um Mittelpunkt `(180, 180)`).

### Touchscreen & Gehäuse-Touchpads
| Funktion | GPIO / Kanal | Details |
|---|---|---|
| `BSP_LCD_TOUCH_INT` | **GPIO 10** | Interrupt-Pin des `CST816S` (active-LOW), Reset geteilt mit LCD |
| `BSP_BUTTON_1_CH` (`TOUCH_PAD1`) | **GPIO 6** (Touch CH6) | Kapazitive Kupferfolie am Gehäuse (ESP32-S3 Touch Sensor V2) |
| `BSP_BUTTON_2_CH` (`TOUCH_PAD2`) | **GPIO 7** (Touch CH7) | Zweite kapazitive Fläche (ermöglicht Slide-Gesten auf v1.2) |

### Audio (I²S Full-Duplex — ES8311 + ES7210 + NS4150B)
| Funktion | GPIO | Details |
|---|---|---|
| `BSP_I2S_MCLK` | **GPIO 42** | Master Clock |
| `BSP_I2S_SCLK` (BCLK) | **GPIO 40** | Bit Clock |
| `BSP_I2S_LCLK` (WS) | **GPIO 39** | Word Select / LRCLK |
| `BSP_I2S_DOUT` | **GPIO 41** | ESP32 → ES8311 (Speaker-Daten) |
| `BSP_I2S_DSIN` | **GPIO 3** | ES7210 → ESP32 (Mic-Daten; war GPIO 15 auf v1.0) |
| `BSP_POWER_AMP_IO` | **GPIO 15** | NS4150B Class-D Amp Enable (war GPIO 4 auf v1.0) |
| `BSP_SPEAKER_EN` / `BSP_MIC_EN` | **GPIO 48** | Codec Power Enable (**active-HIGH**, neu in v1.2) |

- **Standard-I²S-Modus im BSP:** Full-Duplex Philips Standard, 16-Bit Stereo, 48 kHz (für Voice/ESP-SR typischerweise auf **16 kHz** konfiguriert; ES7210 kann per TDM auch 2× Mic + 1× Speaker-AEC-Referenz liefern).

### Speicher (MicroSD — 1-Bit SDMMC)
| Funktion | GPIO | Details |
|---|---|---|
| `BSP_SD_CLK` | **GPIO 16** | SDMMC Slot 0 Clock |
| `BSP_SD_CMD` | **GPIO 38** | SDMMC Command |
| `BSP_SD_D0` | **GPIO 17** | 1-Wire Data (D1–D3 unbeschaltet, kein SPI-Modus) |
| `BSP_SD_EN` | **GPIO 9** | Power Enable (**active-LOW**, geteilt mit `BSP_LCD_EN`) |

### LED, UART (Magnet-Dock) & Taster
| Funktion | GPIO | Details |
|---|---|---|
| `BSP_LED_1_IO` | **GPIO 43** | Grüne Status-LED auf MicBoard (**active-LOW**) |
| `U1RXD` (Magnet-Dock) | **GPIO 4** | UART1 RX (war GPIO 5 auf v1.0) |
| `U1TXD` (Magnet-Dock) | **GPIO 5** | UART1 TX (war GPIO 6 auf v1.0) |
| `BOOT` | **GPIO 0** | Halten beim Einschalten für Download-Mode |
| `USB D- / D+` | **GPIO 19 / 20** | Native ESP32-S3 USB-Serial/JTAG über USB-C |

---

## 4. Pin-Änderungen v1.0 → v1.2 (Kurzreferenz)

| Signal | v1.0 | v1.2 |
|---|---|---|
| `U1RXD` | GPIO 5 | **GPIO 4** |
| `U1TXD` | GPIO 6 | **GPIO 5** |
| `I2S_DI` (`BSP_I2S_DSIN`) | GPIO 15 | **GPIO 3** |
| `PA_CTRL` (`BSP_POWER_AMP_IO`) | GPIO 4 | **GPIO 15** |
| `LCD_RST_CTRL` | GPIO 3 | **GPIO 47** |
| `TOUCH_PAD1 / 2` | 1 Kanal | **GPIO 6 (CH6) & GPIO 7 (CH7)** |
| `CODEC_PWR_CTRL` | — | **GPIO 48** |

---

## 5. Offizielle Dokumente & Downloads

- **User Guide (v1.2):** https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.2.html
- **User Guide (v1.0):** https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.0.html
- **Schaltplan v1.2 (PDF):** https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf
- **PCB Layout v1.2 (ZIP):** https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_pcb_V1_2.zip
- **Display-Datenblatt ST77916 (PDF):** https://dl.espressif.com/AE/esp-dev-kits/UE018HV-RB39-A002A%20%20V1.0%20SPEC.pdf
- **Built-in Firmware Guide:** https://espressif.craft.me/CI2XAhb4Ix7fZk

Zum lokalen Herunterladen der PDFs/ZIPs nach `docs/reference/` gibt es das Skript `docs/reference/fetch_official_docs.sh` (oder `make docs-fetch`).
