# Timer, Wecker & Akku

CustomVoCat bringt eine eigenständige Uhr-/Wecker-Engine mit bis zu **3 gleichzeitigen Timern/Weckern** sowie eine Hardware-gestützte **Akku-Überwachung** (TI BQ27220) mit.

---

## 1. Uhrzeit & Zeitzone

- Sobald VoCat im Heimnetz ist, synchronisiert er die Uhrzeit automatisch per **SNTP** (`pool.ntp.org`).
- In der **Web-UI** unter *Zeitzone & Timer* kannst du mit einem Klick auf **„Browser-Zeitzone übernehmen“** die passende POSIX-Zeitzone (inkl. automatischer Sommer-/Winterzeit, z. B. `Europe/Berlin`) setzen und dauerhaft speichern.

---

## 2. Timer & wiederkehrende Wecker

Es können bis zu **3 Timer gleichzeitig** aktiv sein – anlegbar **per Sprache**, in der **Web-UI** oder über **MCP**.

### Unterstützte Timer-Arten

| Typ | Beispiel | Verhalten nach Neustart |
| :--- | :--- | :--- |
| **Countdown (relativ)** | *„Timer auf 5 Minuten für Pasta“* | Flüchtig (läuft im RAM bis zum Ablauf) |
| **Einmalige Uhrzeit** | *„Weck mich um 14:30“* | **Persistent im NVS gespeichert** |
| **Täglich (`daily`)** | *„Wecker jeden Tag um 7 Uhr“* | **Persistent im NVS gespeichert** |
| **Werktags (`weekdays`)** | *„Weck mich Mo–Fr um 06:45“* | **Persistent im NVS gespeichert** |

### Aktionen bei Ablauf

- **`alarm` (Standard):** Spielt den Weckton ab, Display blinkt rot (`ALARM: <Name>`).
- **`wakeup`:** Startet proaktiv eine Sprachsession mit einer hinterlegten Nachricht (z. B. *„Guten Morgen! Sag mir das Wetter und die Nachrichten.“*).
- **`alarm_and_wakeup`:** Kurzer Weckton (~4 s), danach automatischer Start der Sprachsession.

### Weckton & eigener Alarm-Stream

- **Standard-Alarmton:** Klassischer ansteigender 4-fach-Piepton (`♪♪♪♪ 𝄽`), der über die ersten ~16 Sekunden sanft lauter wird und danach gut hörbar bleibt (bis zu 5 Minuten oder bis zum Abschalten).
- **Eigener Alarm-Ton:** In der Web-UI kannst du optional eine **Alarm-Audio-URL** hinterlegen (z. B. ein Internetradio oder eine MP3-Datei von deinem UPnP-Server). Sollte der Stream beim Klingeln nicht erreichbar sein, fällt VoCat automatisch auf den eingebauten Piepton zurück – du verschläfst also nie.
- **Alarm abschalten:** Tippe einfach irgendwo aufs **Display**, tippe auf den **Kopf-Sensor** oder klicke in der Web-UI auf **„Alarm stoppen“**.

### Timer direkt am Gerät ansehen & löschen

Wische am Display von oben nach unten und wähle die Top-Level-Karte **`TIMER`**:

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Timer Top-Level](assets/ui_timers_1_top_card.png)
<figcaption>Top-Level-Karte <strong>TIMER</strong> zeigt live die Anzahl aktiver Timer</figcaption>
</figure>
<figure markdown="1">
![Timer Liste](assets/ui_timers_2_list.png)
<figcaption>Übersicht aller aktiven Countdowns &amp; Wecker inkl. Restzeit und Wiederholung</figcaption>
</figure>
</div>

- Jeder Timer zeigt Countdown (`04:58`) bzw. Weckzeit + Restzeit (`07:00 · IN 56H 17M`) sowie Label und Wiederholungsmodus (`COUNTDOWN`, `MO-FR`, `TÄGLICH`, `EINMALIG`, `WAKEUP`).
- Über das rote **`✕`** rechts an einer Karte kannst du den Timer per **2-Tap-Bestätigung** (*„NOCHMAL TIPPEN: LÖSCHEN“*) direkt am Display entfernen.
- Im normalen Betrieb zeigt außerdem ein kleines **Badge oben am Hauptdisplay** den nächsten anstehenden Countdown an.

---

## 3. Akku-Anzeige & Niedrigstand-Warnung

Auf der ESP-VoCat v1.2 Hardware liest CustomVoCat den eingebauten **TI BQ27220 I2C Fuel-Gauge** (Adresse `0x55`) alle 5 Sekunden aus.

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Akku Top-Level Karte](assets/ui_bat_1_top_card.png)
<figcaption>Top-Level <strong>AKKU</strong>: 4 diagonale Ladeeinheiten, % &amp; Restlaufzeit</figcaption>
</figure>
<figure markdown="1">
![Akku Detailseite](assets/ui_bat_2_detail_ok.png)
<figcaption>Detailansicht: große %-Anzeige, Restlaufzeit (H/M), Spannung, Strom &amp; mAh</figcaption>
</figure>
<figure markdown="1">
![Akku schwach Detail](assets/ui_bat_3_detail_low.png)
<figcaption>Warnzustand unter 20 %: roter Rahmen, rotes Symbol und Restminuten</figcaption>
</figure>
<figure markdown="1">
![Hauptdisplay Akku-Warnung](assets/ui_bat_4_face_low_warn.png)
<figcaption>Bei <strong>&lt; 20 %</strong> (ohne Ladegerät): rotes leeres Akku-Symbol oben am Hauptdisplay</figcaption>
</figure>
</div>

### Bedeutung der 4 diagonalen Ladeeinheiten & Farben

| Ladestand / Zustand | Gefüllte Balken | Farbe | Hinweis |
| :--- | :--- | :--- | :--- |
| **80 – 100 %** | 4 von 4 | Grün | Voll / sehr gut geladen |
| **55 – 79 %** | 3 von 4 | Grün | Gut geladen |
| **30 – 54 %** | 2 von 4 | Grün / Gelb | Mittel |
| **20 – 29 %** | 1 von 4 | Gelb | Bald laden |
| **< 20 % (Akkubetrieb)** | 0–1 von 4 | **Rot** | **Zusätzliches rotes Akku-Symbol oben am Hauptdisplay & auf der Ruhe-Uhr** |
| **Lädt (USB-C)** | aktuell gefüllt | Grün | Zeigt `LÄDT` bzw. `VOLL IN …` |

!!! tip "Per Sprache & in der Web-UI abfragbar"
    Du kannst VoCat jederzeit fragen: *„Wie voll ist dein Akku und wie lange hält er noch?“* – die Werte liegen sowohl im LLM-Werkzeug `device_status` als auch im **System Status** der Web-UI (`/api/status`).
