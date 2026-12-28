# Bedienung am Gerät

CustomVoCat lässt sich komplett direkt am Gerät über drei Eingabewege steuern: das **runde Touch-Display**, den **kapazitiven Kopf-Sensor** am Gehäuse und natürlich **per Sprache**.

---

## 1. Hauptbildschirm & Zustände

Das Begleiter-Gesicht zeigt dir jederzeit über Farbe und Mimik, was VoCat gerade tut:

| Farbe / Ansicht | Bedeutung |
| :--- | :--- |
| **Cyan (ruhig, kein Text)** | **Standby / Idle** – wartet auf „Hey, VoCat!“ oder einen Kopf-Tipp |
| **Mintgrün** | **Hört zu** – aktive Sprachsession (`Listening…`) |
| **Violett** | **Denkt nach / Werkzeuge laufen** (`Thinking…`) |
| **Himmelblau** | **Spricht** – Sprachausgabe aktiv (du kannst jederzeit dazwischenreden!) |
| **Warmes Gelb / Amber** | **Medienwiedergabe** – Musik, Hörspiel oder Internetradio läuft |
| **Rot pulsierend (Vollbild)** | **Wecker / Alarm** oder **Fehlermeldung** (Antippen beendet / schließt) |

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Idle mit Mikro-Icon](assets/ui_new_1_idle_mic.png)
<figcaption>Standby: ruhiges Gesicht, unten das kompakte Mikrofon-Icon</figcaption>
</figure>
<figure markdown="1">
![Mikrofon stummgeschaltet](assets/ui_new_2_muted_icon.png)
<figcaption>Mikrofon stumm (rot durchgestrichen): blockiert auch das WakeWord</figcaption>
</figure>
<figure markdown="1">
![Einschlaf-Animation](assets/ui_sleep_2_sleeping.png)
<figcaption>Nach 45 s Inaktivität: Gesicht schläft mit „Zzz“ ein</figcaption>
</figure>
<figure markdown="1">
![Gedimmte Ruhe-Uhr](assets/ui_sleep_3_clock.png)
<figcaption>Nach 60 s: gedimmte Uhr (50 %) oder Display aus (konfigurierbar)</figcaption>
</figure>
</div>

### Mikrofon-Stumm-Taste (unterer Displayrand)

- Das kleine **Mikrofon-Icon** am unteren Rand ist dauerhaft erreichbar.
- **Im Standby (rot durchgestrichen):** Das WakeWord („Hey, VoCat!“) wird temporär ignoriert – ideal, wenn im Raum viel gesprochen wird oder VoCat nicht versehentlich aufwachen soll.
- **Während einer Sprachsession:** Solange das Mikro stummgeschaltet ist, sendet VoCat saubere Stille (`0`) an den Server. So kannst du in lauten Umgebungen kurz „muten“, damit die Spracherkennung (VAD) deinen Satz sauber abschließt und die KI antworten kann. Dabei zeigt das durchgestrichene Mikrofon-Icon unten den Stumm-Status klar an, ohne die Gesichtsfarbe oder den Statustext (`Listening…`, `Thinking…`, `Speaking…`) zu überschreiben.

### Automatischer Ruhemodus & Aufwecken

Im reinen Standby (keine Sprachsession, keine Medienwiedergabe) läuft automatisch eine sanfte Ruhe-Sequenz:

1. **Nach 30 Sekunden:** Augenlider werden langsam schwer (*drowsy*), Helligkeit sinkt leicht.
2. **Nach 45 Sekunden:** Augen schließen sich mit kleiner *Zzz*-Animation (*sleeping*).
3. **Nach 60 Sekunden:** Je nach Einstellung in der Web-UI zeigt das Display eine **gedimmte Uhr bei 50 % Helligkeit** (`clock`, Standard) oder **schaltet sich aus** (`off`). Über `never` bleibt das Gesicht dauerhaft wach.
4. **Aufwecken:** Ein kurzes **Antippen des Displays** (oder Kopf-Sensor / WakeWord) weckt VoCat sofort wieder auf. Der erste Tipp weckt dabei nur auf und löst noch keinen versehentlichen Button aus.

---

## 2. Wisch-Menü (von oben nach unten)

Wische am Display **von oben nach unten**, um das kreisförmige Icon-Menü zu öffnen.

- **Navigation im Karussell:** Nach **links/rechts wischen** (oder auf die Pfeile `<` / `>` tippen) wechselt die Karte; **Mitte antippen** öffnet den Eintrag.
- **Zurück / Schließen:** Oben mittig sitzt immer ein rundes Icon – **`✕`** schließt das Hauptmenü, **`↩`** geht eine Ebene zurück.

### Top-Level-Einträge

Das Hauptmenü bietet **vier Top-Level-Karten**:

1. **`EINSTELLUNGEN`** → Untermenü mit **`WIFI`**, **`LAUTSTÄRKE`** und **`HELLIGKEIT`**
2. **`TIMER`** → Alle aktiven Timer & Wecker ansehen und per 2-Tap löschen
3. **`AKKU`** → Ladestand (%), Restlaufzeit, Spannung, Strom & mAh
4. **`NEUSTART`** → Sicherheitsabfrage (`NEIN` / `NEUSTART`) zum sauberen Reboot

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Menü Einstellungen](assets/ui_menu_1_top_settings.png)
<figcaption>Top-Level 1: <strong>EINSTELLUNGEN</strong></figcaption>
</figure>
<figure markdown="1">
![Menü Timer](assets/ui_timers_1_top_card.png)
<figcaption>Top-Level 2: <strong>TIMER</strong> (zeigt Anzahl aktiver Timer)</figcaption>
</figure>
<figure markdown="1">
![Menü Akku](assets/ui_bat_1_top_card.png)
<figcaption>Top-Level 3: <strong>AKKU</strong> (4 diagonale Einheiten, % &amp; Restzeit)</figcaption>
</figure>
<figure markdown="1">
![Lautstärke-Regler](assets/ui_menu_7_volume.png)
<figcaption><strong>EINSTELLUNGEN → LAUTSTÄRKE</strong> (Slider, −/+, Stumm)</figcaption>
</figure>
<figure markdown="1">
![Helligkeits-Regler](assets/ui_menu_8_brightness.png)
<figcaption><strong>EINSTELLUNGEN → HELLIGKEIT</strong> (speichert dauerhaft)</figcaption>
</figure>
<figure markdown="1">
![WLAN Info und QR](assets/ui_menu_5_wifi_top.png)
<figcaption><strong>EINSTELLUNGEN → WIFI</strong> (IP, RSSI, QR &amp; Reset beim Scrollen)</figcaption>
</figure>
</div>

!!! tip "WLAN zurücksetzen ohne PC"
    In **`EINSTELLUNGEN → WIFI`** kannst du nach unten scrollen. Dort liegt der rote Button **`WLAN ZURÜCKSETZEN`**. Aus Sicherheitsgründen erfordert er eine **2-Tap-Bestätigung** (*„RESET BESTÄTIGEN?“*) – danach löscht VoCat die gespeicherten WLAN-Daten und startet sofort wieder im `VoCat-Setup`-AP.

---

## 3. Kopf-Touchsensor (Gehäuse-Tasten)

Die beiden kapazitiven Sensoren unter dem oberen Gehäuse (CH6 & CH7) liegen konstruktionsbedingt sehr nah beieinander. CustomVoCat nutzt dafür direkt den nativen ESP32-S3-Touch-V2-Treiber mit langsamer Umgebungs-Baseline (friert bei Finger-Annäherung ein) plus Schmitt-Trigger-Hysterese und fasst beide Pads zu **einem einzigen, entprellten Kopf-Sensor** (350 ms Cooldown) zusammen – du musst also nie genau eine bestimmte Stelle treffen:

| Geste | Kontext | Aktion |
| :--- | :--- | :--- |
| **Kurz tippen** (`< 0,8 s`) | Alarm klingelt | **Alarm sofort stoppen** |
| **Kurz tippen** (`< 0,8 s`) | Fehler-Overlay, Bild oder Menü offen | **Overlay / Bild / Menü schließen** |
| **Kurz tippen** (`< 0,8 s`) | Sprachsession aktiv | **Sprachsession beenden** |
| **Kurz tippen** (`< 0,8 s`) | Standby oder Medienwiedergabe | **Neue Sprachsession starten** (Medien pausieren sanft) |
| **Gedrückt halten** (`≥ 0,8 s`) | Medien laufen (keine Sprachsession) | **Medienwiedergabe komplett stoppen** |
| **Gedrückt halten** (`≥ 0,8 s`) | Kein Medium aktiv | **Mikrofon & WakeWord stumm/aktiv umschalten** (mit Bestätigungston) |

---

## 4. Status-LED & Töne

- **Grüne LED (Mikrofon-Board):** Leuchtet bei aktiver Sprachsession (solange Mikro nicht gemutet), bei Medienwiedergabe und bei aktivem Alarm.
- **Aufsteigender Doppelton:** Sprachsession gestartet / Mikrofon wieder aktiviert.
- **Absteigender Doppelton:** Mikrofon stummgeschaltet / Medien gestoppt / Verbindungsfehler.
