# Diagnose, Fehlerbehebung & Emulator

CustomVoCat ist für den produktiven Alltag ohne USB-Kabel ausgelegt: Tritt ein Problem auf, zeigt das Display eine klare Meldung auf Deutsch an und protokolliert alle Details in der Web-UI.

<div class="vocat-gallery" markdown="1">
<figure markdown="1">
![Fehler-Overlay am Display](assets/ui_err_2_http401.png)
<figcaption>Prominentes Fehler-Overlay am Display inkl. Ursache, Web-UI-Adresse &amp; „Tippen: OK“</figcaption>
</figure>
</div>

---

## 1. Fehler am Display & in der Web-UI prüfen

- **Am Display:** Kritische Fehler (z. B. fehlender oder ungültiger API-Key, WLAN-Verbindungsfehler, Stream nicht erreichbar) erscheinen rot pulsierend mit verständlicher deutscher Beschreibung und der eigenen Web-UI-Adresse (`WEB-UI: HTTP://<IP>`). Ein kurzer Tipp aufs Display oder den Kopf-Sensor blendet die Meldung aus.
- **In der Web-UI (`http://<IP>/`):**
  - Ganz oben erscheint bei aktiven Problemen ein rotes **Fehler-Banner** mit Quelle, Fehlercode und Uhrzeit.
  - Ganz unten im Bereich **„Diagnose & Betriebsprotokoll“** findest du die letzten **32 Ereignisse** (Boot, WLAN, Realtime-Session, Medienfehler) inkl. Buttons zum Leeren.

---

## 2. Häufige Fehlercodes & Lösungen

| Fehlercode / Symptom | Ursache | Lösung |
| :--- | :--- | :--- |
| **`API_KEY_MISSING`** | OpenAI Cloud-URL aktiv, aber kein API-Key gespeichert | In der Web-UI unter *Realtime AI* deinen OpenAI API-Key eintragen – oder URL auf den lokalen Server (`ws://…:8765/v1/realtime`) umstellen. |
| **`API_KEY_INVALID`** *(HTTP 401/403)* | OpenAI API-Key ungültig, widerrufen oder vertippt | Neuen Key in der Web-UI (bzw. bei Proxy-Fallback in `realtime_server/.env`) eintragen und speichern. |
| **`API_QUOTA`** *(HTTP 429)* | OpenAI-Guthaben erschöpft oder Rate-Limit erreicht | Guthaben im OpenAI-Dashboard prüfen oder auf den lokalen KI-Server umschalten. |
| **`LLM_UNREACHABLE`** *(z. B. `gaierror`)* | Lokaler KI-Server nicht erreichbar, `REALTIME_UPSTREAM_URL` fehlt/falsch oder Container-DNS auf Synology blockiert | Prüfen, ob `REALTIME_UPSTREAM_URL=wss://api.openai.com/v1/realtime` in `.env` gesetzt ist, Container-Logs (`sudo docker logs vocat-realtime --tail 25`) ansehen und bei Synology das Docker-Subnetz (`172.16.0.0/12`) in der DSM-Firewall freigeben. |
| **`WIFI_AUTH_FAIL` / `NO_NETWORK`** | Router nicht erreichbar oder WLAN-Passwort geändert | Am Gerät von oben nach unten wischen → **`EINSTELLUNGEN`** → **`WIFI`** → nach unten scrollen → **`WLAN ZURÜCKSETZEN`** (2× tippen) und neu über `VoCat-Setup` verbinden. |
| **`MEDIA_OPEN_ERR` / `MEDIA_OOM`** | UPnP-Track oder Radio-Stream nicht erreichbar, Format nicht unterstützt (z. B. `.wma`) oder zu wenig freier RAM | Prüfen, ob der NAS-/UPnP-Server online ist und der Track im MP3- oder WAV-Format vorliegt; bei `MEDIA_OOM` aktuelle Firmware mit PSRAM-Media-Stack flashen. |
| **UPnP-Server wird nicht gefunden** | `upnp-mcp`-Container läuft nicht im Host-Netzwerk oder Firewall blockiert SSDP (UDP `1900`) bzw. Port `8932` | Container `vocat-upnp-mcp` prüfen (`docker logs vocat-upnp-mcp`), sicherstellen dass `network_mode: host` aktiv ist und auf Synology Port `8932` fürs Docker-Subnetz erlauben. |
| **WakeWord („Hey, VoCat!“) reagiert nicht** | Mikrofon ist am Display stummgeschaltet (rotes Mikro-Icon unten) oder WakeWord in Web-UI deaktiviert | Unten auf das rote Mikrofon-Icon tippen (oder Kopf-Sensor ≥ 0,8 s halten), sodass es wieder aktiv ist; ggf. „Hey, VoCat!“ deutlich und ohne lange Pause sprechen. |

---

## 3. Gerät neu starten oder WLAN zurücksetzen

- **Neustart am Gerät:** Von oben nach unten wischen → **`NEUSTART`** → **`NEUSTART`** bestätigen (oder in der Web-UI auf **Reboot** klicken).
- **WLAN zurücksetzen:** Von oben nach unten wischen → **`EINSTELLUNGEN`** → **`WIFI`** → nach unten scrollen → **`WLAN ZURÜCKSETZEN`** zweimal antippen. VoCat löscht die WLAN-Daten und öffnet wieder den Setup-AP **`VoCat-Setup`**.

---

## 4. Testen im QEMU-Hardware-Emulator (ohne echte Hardware)

Du kannst die echte ESP32-S3 Firmware jederzeit direkt auf deinem Linux-PC im **ESP-VoCat QEMU-Emulator** (inkl. rundem 360×360 Touch-Fenster, Mikrofon/Lautsprecher über PortAudio und Web-UI auf Port `8080`) testen:

```bash
# Firmware bauen (falls noch nicht geschehen)
make fw-docker-build

# CustomVoCat im QEMU GUI-Emulator starten
make qemu-run-custom
```

- **Web-UI im Emulator:** `http://127.0.0.1:8080/`
- **WakeWord & Kopf-Sensor im Emulator:** Unser eigenes **„Hey, VoCat!“**-Modell funktioniert auch direkt im QEMU-Emulator über das PC-Mikrofon – zusätzlich startet **Touch Pad 1** im Emulator-Fenster jederzeit sofort eine Sprachsession.
- **Wisch-Menü im Emulator:** Mit der Maus im runden Display von oben nach unten ziehen.
