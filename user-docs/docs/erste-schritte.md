# Erste Schritte & Einrichtung

Diese Anleitung führt dich Schritt für Schritt vom Flashen der Firmware bis zur ersten Sprachsession im Heimnetz.

## 1. Firmware bauen & auf ESP-VoCat flashen

### Firmware bauen (via Docker, kein lokales ESP-IDF nötig)

```bash
make fw-docker-build
```

Dabei entstehen im Ordner `firmware/build/`:

- `custom_vocat.bin` (App-Image)
- `custom_vocat-16mb.img` (komplettes 16-MB-Image inkl. Bootloader, Partitionstabelle und WakeWord-Modell)
- `flash_args` (Adress-Liste für `esptool`)

### Firmware per USB-C flashen (NVS & WLAN-Daten bleiben erhalten)

Schließe den ESP-VoCat per USB-C an deinen Rechner an (typischerweise `/dev/ttyACM0` unter Linux).

!!! tip "Einstellungen behalten"
    Wenn du über `@flash_args` flashst, werden Bootloader, Partitionstabelle, App und das WakeWord-Modell aktualisiert – die **NVS-Partition** (dein WLAN, API-Key, Zeitzone und gespeicherte Wecker) bleibt dabei **unverändert erhalten**.

```bash
docker run --rm --device=/dev/ttyACM0 \
  -v "$(pwd)/firmware/build:/build" -w /build \
  espressif/idf:release-v5.5 \
  python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  --before default_reset --after hard_reset \
  write_flash "@flash_args"
```

!!! note "Optional: Werks-Backup vor dem ersten Flashen"
    Möchtest du die originale Auslieferungs-Firmware sichern, kannst du vor dem ersten Flashen ein 16-MB-Vollbackup ziehen:
    ```bash
    docker run --rm --device=/dev/ttyACM0 -v "$(pwd):/out" \
      espressif/idf:release-v5.5 \
      python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
      read_flash 0x0 0x1000000 /out/vocat-factory-backup-16mb.bin
    ```

---

## 2. Ersteinrichtung im WLAN (`VoCat-Setup`)

Wenn noch kein WLAN konfiguriert ist (oder die gespeicherte Verbindung nicht erreichbar ist), öffnet VoCat automatisch seinen eigenen **Setup-Access-Point** und zeigt die Zugangsdaten sowie einen **QR-Code** direkt am Display an:

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Setup Access Point mit QR-Code](assets/ui_ap_setup_qr.png)
<figcaption>Setup-Modus: QR-Code scannen verbindet das Smartphone direkt mit <code>VoCat-Setup</code></figcaption>
</figure>
<figure markdown="1">
![WLAN-Info mit Web-UI QR-Code](assets/ui_menu_5_wifi_top.png)
<figcaption>Nach dem Verbinden zeigt <strong>EINSTELLUNGEN → WIFI</strong> die Heimnetz-IP als QR-Code</figcaption>
</figure>
</div>

### Schritt-für-Schritt am Smartphone oder Laptop

1. **Mit `VoCat-Setup` verbinden:** Scanne den QR-Code am Display (oder wähle das offene WLAN **`VoCat-Setup`** manuell aus).
2. **Captive Portal / Web-UI öffnen:** Das Einrichtungsfenster öffnet sich meist automatisch – ansonsten gib **`http://192.168.4.1/`** im Browser ein.
3. **Heimnetz wählen & testen:**
   - Klicke auf **„WLAN scannen“**, wähle dein 2,4-GHz-WLAN aus und gib das Passwort ein.
   - Klicke auf **„WLAN testen & übernehmen“**.
   - VoCat prüft die Zugangsdaten live gegen deinen Router:
     - **Passwort falsch?** Du bekommst sofort eine klare Meldung in der Web-UI und bleibst sicher im Setup-AP.
     - **Verbindung erfolgreich?** VoCat speichert das WLAN, zeigt dir die neue **Heimnetz-IP** (z. B. `192.168.2.191`) und schaltet nach ~1,5 Sekunden den Setup-AP sauber ab (reiner STA-Modus für maximale Sicherheit).
4. **Web-UI im Heimnetz öffnen:**
   - Verbinde Smartphone/PC wieder mit deinem normalen WLAN und öffne `http://<IP>/` oder `http://vocat.local/`.
   - Alternativ kannst du am Display jederzeit von oben nach unten wischen → **`EINSTELLUNGEN`** → **`WIFI`** und den dynamischen **Web-UI-QR-Code** abfotografieren.

---

## 3. KI-Backend, Systemprompt & Zeitzone einstellen

Öffne in deinem Heimnetz die Web-UI (`http://<IP>/`) und stelle folgende Punkte ein:

1. **Zeitzone:** Klicke auf **„Browser-Zeitzone übernehmen“** (z. B. `Europe/Berlin`) und speichere. Die Uhrzeit synchronisiert sich automatisch per SNTP.
2. **KI-Verbindung (Realtime Endpoint):**
   - **OpenAI direkt:** URL leer lassen (oder `wss://api.openai.com/v1/realtime`), Modell `gpt-realtime-1.5` und deinen OpenAI API-Key eintragen.
   - **OpenAI-Proxy (empfohlen für UPnP/Radio/Bilder + OpenAI-Stimme – z. B. auf Synology NAS oder PC):** URL auf `ws://<SERVER-IP>:8765/v1/realtime/proxy` stellen, Modell `gpt-realtime-1.5`, OpenAI API-Key eintragen.
   - **Komplett lokal:** URL auf `ws://<SERVER-IP>:8765/v1/realtime` stellen (API-Key optional leer).
3. **Systemprompt (optional):** Im Textfeld *System Prompt* hast du Platz für bis zu **1023 Zeichen** (mit Live-Zähler `0/1023`), um Persönlichkeit, Sprache und Antwortstil deines VoCat frei festzulegen.

Mehr zu den Server-Modi und zur Einrichtung auf einer Synology NAS findest du unter [Web-UI, KI-Server & Deployment](web-ui-und-server.md).

---

## 4. Erster Test

- Sag deutlich **„Hey, VoCat!“** oder **tippe kurz oben auf den Kopf-Sensor** des Gehäuses.
- Das Display wechselt auf **Grün („Listening…“)** und die grüne LED leuchtet.
- Frag zum Beispiel: *„Wie spät ist es?“*, *„Wie voll ist dein Akku?“* oder *„Zeig mir ein Bild von einem Weihnachtsbaum“*.
