# Medien, UPnP, Radio & Bilder

CustomVoCat kann MP3- und WAV-Streams direkt über HTTP/HTTPS abspielen, lokale UPnP/DLNA-Bibliotheken durchsuchen, Internetradio streamen und Bilder auf dem runden 360×360 Display darstellen.

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Radio- und Mediensteuerung](assets/ui_new_3_radio_playing.png)
<figcaption>Medien-UI während laufender Wiedergabe (Titel, Zurück, Play/Pause, Weiter, Stopp)</figcaption>
</figure>
<figure markdown="1">
![Bildanzeige auf dem runden Display](assets/ui_christmas_tree.png)
<figcaption>Bildersuche per Sprache: automatisch auf 360×360 zugeschnitten &amp; angezeigt</figcaption>
</figure>
</div>

---

## 1. Lokale Musik & Hörspiele (UPnP / DLNA MediaServer)

Über den mitgelieferten **UPnP-MCP-Server** (`upnp_media`, standardmäßig Port `8932` im Host-Netzwerk) findet CustomVoCat automatisch alle UPnP/DLNA-Server im Heimnetz (z. B. Synology MediaServer, MiniDLNA, Plex DLNA, Jellyfin DLNA).

### Was der UPnP-Index kann

- **Schnellindex (ca. 1–2 Sekunden):** Erfasst automatisch Ordner bis Tiefe 3, alle Alben, Interpreten und Wiedergabelisten.
- **Vollindex im Hintergrund:** Indiziert große Bibliotheken (auch mit > 50.000 Titeln) vollständig im Hintergrund, sodass auch einzelne Tracks nach Titel gefunden werden.
- **Automatische Album-/Hörspiel-Playlist:** Wenn du einen Track aus einem Hörspiel oder Album startest, lädt der Server automatisch die Geschwister-Tracks desselben Ordners/Albums als Playlist (bis 64 Titel) – VoCat spielt dann Kapitel für Kapitel nahtlos weiter und du kannst mit **Weiter / Zurück** blättern.

!!! note "Unterstützte Audioformate"
    Der ESP32-S3 dekodiert nativ **MP3** (inkl. Überspringen großer ID3v2-Cover-Tags) und **WAV (PCM)** mit automatischem Resampling auf 16 kHz. Ältere Formate wie `.wma` oder `.flac` werden aktuell nicht direkt auf dem ESP dekodiert.

---

## 2. Online-Musik & Podcasts (`yt-dlp` Audio-Stream)

Wird ein Song oder Podcast lokal auf dem UPnP-Server nicht gefunden – oder fragst du direkt nach YouTube/SoundCloud (z. B. *„Spiel First Day of My Life von Melanie C von YouTube“*) –, nutzt der Server automatisch das MCP-Werkzeug `yt_search_audio` und streamt den reinen Audio-Teil live als 128-kbps-MP3 über `/yt-audio` an VoCat:

- Unterstützt **YouTube, SoundCloud, ARD Audiothek, Bandcamp, Mixcloud** u. v. m. ohne Browser.
- **Automatischer 24-Stunden-Cache:** Vollständig gestreamte Tracks werden kurzzeitig zwischengespeichert und **strikt nach max. 24 Stunden** (`YT_CACHE_TTL_HOURS=24`, max. `YT_CACHE_MAX_MB=512`) automatisch wieder gelöscht. Vorzeitig abgebrochene Streams hinterlassen keine Restdateien.

---

## 3. Internetradio

Du kannst jeden freien MP3-/WAV-Radiostream direkt per Sprache suchen und starten:

- *„Mach bitte Deutschlandfunk an.“*
- *„Spiel mir einen entspannten Jazz-Sender.“*
- *„Starte SWR3.“*

Der Server sucht über **Radio Browser** (`radio_search`) nach funktionierenden MP3-Streams, und die Firmware folgt automatisch gängigen HTTP-Weiterleitungen (`301`, `302`, `307`, `308`), wie sie bei öffentlich-rechtlichen und privaten Sendern üblich sind.

---

## 4. Wiedergabe steuern

Solange ein Medium läuft und keine Sprachsession aktiv ist, zeigt das Display die **Medien-Steuerleiste** direkt unter dem Gesicht (lange Titel scrollen dabei automatisch als flüssiger **Lauftext**):

| Button / Geste | Wirkung |
| :--- | :--- |
| **`|<`** (links) | Vorheriger Titel (oder Titelanfang, wenn > 4 s gespielt) |
| **`||` / `>`** (Mitte) | Pause / Weiter |
| **`>|`** (rechts) | Nächster Titel in der Playlist |
| **`[]`** (rot) | Wiedergabe komplett stoppen |
| **Kopf-Sensor gedrückt halten (`≥ 0,8 s`)** | Wiedergabe sofort stoppen |
| **Kurze Sprachbefehle** | *„Pause“*, *„Weiter“*, *„Nächster“*, *„Vorheriger“*, *„Lauter“*, *„Leiser“*, *„Stopp“* |

---

## 5. VoCat als UPnP/DLNA MediaRenderer nutzen

CustomVoCat meldet sich zusätzlich selbst als **UPnP AV / DLNA MediaRenderer** im Heimnetz (SSDP Multicast + `/upnp/desc.xml`). Dadurch kannst du Musik auch direkt aus externen Apps (z. B. **BubbleUPnP**, **Symfonium**, **VLC** oder **Home Assistant**) an „CustomVoCat“ senden, pausieren und die Lautstärke regeln.

---

## 6. Bilder anzeigen

### Per Sprache (*„Zeig mir ein Bild von…“*)

1. Sag z. B.: *„Zeig mir ein Bild von einem Weihnachtsbaum“* oder *„Wie sieht ein Roter Panda aus?“*.
2. Der Server sucht passende Bilder über `image_search` (Wikipedia / Wikimedia Commons), skaliert und schneidet das Bild serverseitig über `/image-proxy` sauber als **360×360 JPEG** zu (25–50 KB) und sendet es an VoCat.
3. Das Bild wird für **30 Sekunden** vollflächig im runden Display angezeigt. Durch kurzes **Antippen des Displays** oder des **Kopf-Sensors** blendest du es jederzeit wieder aus.

### Über die Web-UI oder per MCP

- In der Web-UI (`http://<IP>/`) kannst du im Bereich **Bild anzeigen** eine beliebige Bild-URL (JPEG/PNG/BMP) oder eine Bilddatei direkt an VoCat senden.
- Über den MCP-Endpunkt (`http://<IP>/mcp`) steht dasselbe Werkzeug (`display_show_image` / `display_clear`) auch anderen KI-Agenten oder Skripten zur Verfügung.
