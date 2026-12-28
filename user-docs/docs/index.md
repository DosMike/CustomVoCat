# CustomVoCat Benutzerhandbuch

Willkommen beim Benutzerhandbuch für **CustomVoCat** – einer eigenständigen Open-Source-Firmware samt lokalem KI- und Medien-Server für das **Espressif ESP-VoCat v1.2** (ESP32-S3).

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![CustomVoCat Startbildschirm](assets/ui_new_1_idle_mic.png)
<figcaption>Begleiter-Gesicht im Ruhemodus mit Mikrofon-Stumm-Taste</figcaption>
</figure>
<figure markdown="1">
![Medien- und Radio-Steuerung](assets/ui_new_3_radio_playing.png)
<figcaption>Direkte Medien- &amp; Radio-Steuerung am Touch-Display</figcaption>
</figure>
<figure markdown="1">
![Aktive Timer und Wecker](assets/ui_timers_2_list.png)
<figcaption>Aktive Timer &amp; Wecker im Wisch-Menü</figcaption>
</figure>
<figure markdown="1">
![Akku-Anzeige](assets/ui_bat_2_detail_ok.png)
<figcaption>Akku-Ladestand &amp; Restlaufzeit (BQ27220)</figcaption>
</figure>
</div>

## Was kann CustomVoCat?

CustomVoCat verwandelt die ESP-VoCat v1.2 Hardware in einen vielseitigen, voll kontrollierbaren Sprachassistenten, Wecker und Medienplayer – wahlweise mit der **OpenAI Realtime API**, über den **lokalen OpenAI-Proxy**, per **Google Gemini Live Adapter** (mit allen LAN-Tools) oder **komplett lokal** ohne Cloud.

| Bereich | Funktionen |
| :--- | :--- |
| **Sprachassistent** | Eigenes lokales WakeWord (**„Hey, VoCat!“**, selbst trainiertes Int8-DS-CNN-Modell), Full-Duplex **Dazwischenreden (Barge-In)** mit ESP-SR Echo-Cancellation (AEC), OpenAI Realtime & **Google Gemini Live** (`/v1/realtime/gemini`), aktives Beenden durch das LLM (`end_session`), 30 s Inaktivitäts-Timeout, bis zu **1023 Zeichen Systemprompt** |
| **Medien & Radio** | MP3- & WAV-Streaming von lokalen **UPnP/DLNA-Servern** (z. B. Synology NAS), **Online-Audio per `yt-dlp`** (YouTube, SoundCloud, ARD Audiothek mit max. 24-h-Cache), **Internetradio** (`radio_search`), Sprach-Shortcuts (*„Pause“*, *„Nächster“*, *„Stopp“*), Touch-Steuerleiste mit **Lauftext (Marquee)**, UPnP MediaRenderer |
| **Bilder & Display** | Rundes 360×360 Touch-Display mit animiertem Gesicht, Bildersuche per Sprache (*„Zeig mir ein Bild von…“*), Ruhemodus mit Einschlaf-Animation & gedimmter Uhr, Wisch-Menü (`EINSTELLUNGEN`, `TIMER`, `AKKU`, `NEUSTART`) |
| **Timer & Wecker** | Bis zu 3 gleichzeitige Timer / wiederkehrende Wecker (`daily`, `weekdays`), persistente Speicherung im NVS, ansteigender Piep-Alarm oder eigener UPnP-/Radio-Weckton, proaktiver KI-Wakeup |
| **Akku & Energie** | Auslesen des **TI BQ27220** Fuel-Gauge über I2C (Ladestand in %, Restlaufzeit in Stunden/Minuten, Spannung, Strom, mAh), Top-Level-Menü **AKKU** & rote `< 20 %`-Warnung am Hauptdisplay |
| **Web-UI & MCP** | Eingebaute Web-Oberfläche (`http://<IP>/`) für WLAN, KI, Timer & Betriebsprotokoll; erweiterbar über **MCP-Server** (UPnP, Radio, Bildersuche, SearXNG/SearMCP, Playwright) |

## Hardware-Kurzüberblick (ESP-VoCat v1.2)

- **MCU & Speicher:** ESP32-S3 (240 MHz Dual-Core), 16 MB Flash, 16 MB Octal PSRAM
- **Display & Touch:** 1,85" rundes ST77916 QSPI LCD (360×360 px), kapazitiver CST816S Touchscreen
- **Audio:** ES8311 DAC + 3W Lautsprecher, ES7210 Dual-Mikrofon-ADC (Full-Duplex I2S1 @ 16 kHz)
- **Sensoren & Energie:** Vereinheitlichter kapazitiver Kopf-Touchsensor (CH6/CH7), grüne Status-LED (GPIO43), TI BQ27220 Akku-Sensor + TP4057 Ladecontroller

## Schnellnavigation

- **Neu dabei?** Starte mit [Erste Schritte & Einrichtung](erste-schritte.md).
- **Gesten, Kopf-Sensor & Menüs:** Alle Details unter [Bedienung am Gerät](bedienung.md).
- **Richtig sprechen & dazwischenreden:** Siehe [Sprachassistent & Barge-In](sprachassistent.md).
- **Hörspiele, Musik, Radio & Bilder:** Siehe [Medien, UPnP, Radio & Bilder](medien-und-bilder.md).
- **Wecker & Batteriestatus:** Siehe [Timer, Wecker & Akku](timer-wecker-akku.md).
- **OpenAI-Proxy, Gemini Live, LM Studio, Ollama & Docker-Bundle:** Siehe [Web-UI, KI-Server & Deployment](web-ui-und-server.md).
- **Firmware, NAS-Container oder `yt-dlp` aktualisieren:** Schritt-für-Schritt unter [Aktualisieren & Updates](updates.md).
- **Fehlermeldungen oder WLAN zurücksetzen:** Siehe [Diagnose, Fehlerbehebung & Emulator](fehlerbehebung.md).
