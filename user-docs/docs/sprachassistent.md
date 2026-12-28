# Sprachassistent & Barge-In

CustomVoCat nutzt das **OpenAI Realtime WebSocket-Protokoll** (Audio-Streaming mit geringer Latenz und Werkzeugaufrufen) – wahlweise direkt mit OpenAI, über den lokalen OpenAI-Proxy (`/v1/realtime/proxy`), über den **Google Gemini Live Adapter** (`/v1/realtime/gemini`) oder komplett lokal mit Whisper, LLM und Piper.

---

## 1. Sprachsession starten

Du hast zwei Möglichkeiten:

1. **Per WakeWord:** Sag deutlich **„Hey, VoCat!“** – erkannt durch unser eigenes, lokal trainiertes **Int8-DS-CNN-Modell** (18,6 KB, läuft komplett offline auf dem ESP32-S3 und auch im QEMU-Emulator, mit automatischer Stille-Erkennung zum Stromsparen).
2. **Per Kopf-Sensor:** Tippe kurz oben auf das Gehäuse.

!!! tip "WakeWord auf die eigene Stimme feintunen"
    Falls du „Hey, VoCat!“ noch besser an deine eigene Stimme oder Raumakustik anpassen möchtest, kannst du 5–10 kurze `.wav`-Aufnahmen in `wakeword_trainer/custom_positives/` ablegen und das Modell lokal neu trainieren:
    ```bash
    .venv-ww/bin/python wakeword_trainer/generate_dataset.py
    .venv-ww/bin/python wakeword_trainer/train_and_export.py
    make fw-docker-build
    ```
    Das Skript exportiert direkt die neue `firmware/main/vocat_wakeword_model.h`.

!!! note "Medien werden nicht abgebrochen"
    Wenn gerade Musik, ein Hörspiel oder Radio läuft, wird die Wiedergabe beim Start einer Sprachsession nur **automatisch pausiert (geduckt)** und läuft nach dem Ende der Sprachsession an derselben Stelle weiter – außer du startest per Sprache ein neues Medium oder sagst *„Stopp“*.

---

## 2. Dazwischenreden (Full-Duplex Barge-In)

Du musst nicht warten, bis VoCat eine lange Antwort zu Ende gesprochen hat. Wenn er dich falsch verstanden hat oder du abkürzen möchtest, **sprich einfach direkt dazwischen** (z. B. *„Warte mal, das meinte ich nicht…“* oder *„Stopp, spiel lieber…“*).

### Wie verhindert VoCat, dass er sich selbst hört?

Auf der echten ESP-VoCat v1.2 Hardware arbeitet eine zweistufige Schutz-Pipeline:

1. **ESP-SR Full-Duplex Acoustic Echo Cancellation (AEC):** Das digitale 16-kHz-Lautsprechersignal wird synchron als Referenz in den adaptiven Full-Duplex-Echo-Canceller (`AEC_MODE_FD_LOW_COST`, `128 ms` Filterlänge + `AEC_NLP_LEVEL_VERYAGGR`) eingespeist und in Echtzeit aus dem Mikrofonsignal herausgerechnet.
2. **Peak-Hold-Echo-Gate + 256 ms Pre-Roll:** Solange VoCat spricht, verfolgt eine **250-ms-Peak-Hold-Referenzhüllkurve** samt adaptivem Echo-Boden die reale Lautsprecher-Lautstärke (damit auch verzögerter Gehäuse-Nachhall in Wortpausen sicher ausgeblendet bleibt). Eine lokale **WebRTC-VAD (Mode 3)** prüft, ob wirklich eine menschliche Stimme im Nahfeld spricht (~192 ms nachhaltige Sprache).
   - **Keine menschliche Stimme:** VoCat sendet saubere Stille an den Server → **keine Selbst-Auslösung**, selbst bei hoher Lautstärke.
   - **Du redest dazwischen:** VoCat leert sofort den Lautsprecher-Puffer, sendet bei noch laufender Server-Generierung `response.cancel` an den KI-Server und schickt die letzten **256 ms Puffer (Pre-Roll)** mit, damit dein allererstes Wort (*„Stopp…“*, *„Nein…“*) nicht abgeschnitten wird.

---

## 3. Wann endet eine Sprachsession?

Eine geöffnete Voice-Session bleibt für Rückfragen aktiv und beendet sich auf vier Arten sauber von selbst:

1. **Aktiv durch das LLM (`end_session`):** Nach dem Starten von Musik/Hörspiel/Radio oder wenn du dich verabschiedest (*„Danke, das war's, tschüss!“*), schließt die KI die Session nach ihrer kurzen Bestätigung automatisch.
2. **Kurze Medien-Kommandos:** Ein kurzes *„Pause“*, *„Weiter“*, *„Nächster“*, *„Lauter“*, *„Leiser“* oder *„Stopp“* wird direkt ausgeführt und schließt die Session sofort.
3. **30 Sekunden Inaktivität:** Wenn 30 Sekunden lang weder gesprochen noch geantwortet wird, schließt VoCat die Verbindung automatisch.
4. **Manuell:** Ein kurzer Tipp auf den Kopf-Sensor beendet die Session sofort.

---

## 4. Eingebaute Fähigkeiten & Beispiel-Befehle

Die folgenden Werkzeuge stehen der KI automatisch zur Verfügung (lokale MCP-Tools sind über den lokalen Server oder den OpenAI-Proxy verfügbar):

| Kategorie | Beispiel-Sprachbefehle | Genutzte Werkzeuge |
| :--- | :--- | :--- |
| **UPnP / NAS Medien** | *„Spiel mir ein Hörspiel von Edgar Wallace ab.“* · *„Was für Hörbücher liegen auf dem NAS?“* | `upnp_search_audio`, `upnp_browse`, `media_play_url` |
| **Online-Musik (`yt-dlp`)** | *„Spiel First Day of My Life von Melanie C von YouTube.“* | `yt_search_audio`, `media_play_url` (`/yt-audio`) |
| **Internetradio** | *„Mach bitte Deutschlandfunk an.“* · *„Spiel einen Jazz-Radiosender.“* | `radio_search`, `media_play_url` |
| **Wiedergabe steuern** | *„Pause“* · *„Weiter“* · *„Nächster Titel“* · *„Mach etwas leiser“* · *„Stopp“* | `media_control`, `media_set_volume` |
| **Bilder anzeigen** | *„Zeig mir ein Bild von einem Weihnachtsbaum.“* · *„Bild wieder ausblenden.“* | `image_search`, `display_show_image`, `display_clear` |
| **Timer & Wecker** | *„Stell einen Timer auf 5 Minuten für Pasta.“* · *„Weck mich werktags um 7 Uhr.“* · *„Lösch den Pasta-Timer.“* | `time_now`, `timer_schedule`, `timer_manage` |
| **Gerätestatus & Akku** | *„In welchem WLAN bist du?“* · *„Was läuft gerade?“* · *„Wie voll ist dein Akku?“* | `device_status` |
| **Websuche & Browser** | *„Wie wird das Wetter morgen in München?“* · *„Suche nach aktuellen Nachrichten zu…“* | `web_search`, `web_research`, optional `playwright` |
| **Session beenden** | *„Danke, das war alles, tschüss!“* | `end_session` |
