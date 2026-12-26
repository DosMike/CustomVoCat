#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
VERSION="${VERSION:-$(date +%Y%m%d)}"
OUT_ROOT="${REPO_ROOT}/dist"
BUNDLE_NAME="customvocat-server-${VERSION}"
BUNDLE_DIR="${OUT_ROOT}/${BUNDLE_NAME}"
SEARMCP_SRC="${SEARMCP_SRC:-${SCRIPT_DIR}/searmcp}"
BUNDLE_INCLUDE_WHISPER="${BUNDLE_INCLUDE_WHISPER:-0}"

echo "=== Building CustomVoCat Offline Release Bundle (${BUNDLE_NAME}) ==="

# 1. Build self-contained customvocat-server image (Realtime + UPnP/Radio MCP + Piper Voice)
echo "[1/5] Building customvocat-server:latest ..."
docker build -t customvocat-server:latest -t "customvocat-server:${VERSION}" "${SCRIPT_DIR}"

# 2. Build customvocat-searmcp:latest from bundled realtime_server/searmcp/
echo "[2/5] Building customvocat-searmcp:latest from ${SEARMCP_SRC} ..."
if [ -f "${SEARMCP_SRC}/Dockerfile" ]; then
    docker build -t customvocat-searmcp:latest -t "customvocat-searmcp:${VERSION}" "${SEARMCP_SRC}"
elif docker image inspect searmcp-searmcp:latest >/dev/null 2>&1; then
    docker tag searmcp-searmcp:latest customvocat-searmcp:latest
    docker tag searmcp-searmcp:latest "customvocat-searmcp:${VERSION}"
else
    echo "ERROR: Neither Dockerfile at ${SEARMCP_SRC} nor local image 'searmcp-searmcp:latest' found." >&2
    exit 1
fi

# 3. Ensure searxng/searxng:latest is present locally
echo "[3/5] Checking searxng/searxng:latest ..."
if ! docker image inspect searxng/searxng:latest >/dev/null 2>&1; then
    docker pull searxng/searxng:latest
fi

# 4. Assemble bundle directory
echo "[4/5] Assembling ${BUNDLE_DIR} ..."
rm -rf "${BUNDLE_DIR}"
mkdir -p "${BUNDLE_DIR}/searxng" "${BUNDLE_DIR}/cache" "${BUNDLE_DIR}/models"

cp "${SCRIPT_DIR}/docker-compose.release.yml" "${BUNDLE_DIR}/docker-compose.yml"
cp "${SCRIPT_DIR}/.env.example" "${BUNDLE_DIR}/.env.example"
cp "${SCRIPT_DIR}/mcp_servers.json" "${BUNDLE_DIR}/mcp_servers.json"
cp "${SCRIPT_DIR}/searxng/settings.yml" "${BUNDLE_DIR}/searxng/settings.yml"

if [ "${BUNDLE_INCLUDE_WHISPER}" = "1" ] && [ -d "${SCRIPT_DIR}/cache" ]; then
    echo "      Including cached Whisper models from realtime_server/cache ..."
    cp -a "${SCRIPT_DIR}/cache/." "${BUNDLE_DIR}/cache/"
fi

cat > "${BUNDLE_DIR}/load-and-start.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

echo "[1/3] Loading Docker images from images.tar.gz ..."
docker load -i images.tar.gz

if [ ! -f .env ]; then
    echo "[2/3] Creating .env from .env.example (bitte LLM_BASE_URL / LLM_MODEL prüfen!) ..."
    cp .env.example .env
else
    echo "[2/3] Using existing .env"
fi

echo "[3/3] Starting CustomVoCat stack (vocat-realtime, upnp-mcp, searmcp, searxng) ..."
docker compose up -d
echo ""
echo "Fertig! Health-Check: curl -s http://127.0.0.1:${VOCAT_PORT:-8765}/health"
echo "In der VoCat Web-UI als Realtime URL eintragen: ws://<DEINE-HOST-IP>:${VOCAT_PORT:-8765}/v1/realtime"
EOF
chmod +x "${BUNDLE_DIR}/load-and-start.sh"

cat > "${BUNDLE_DIR}/README.md" <<'EOF'
# CustomVoCat Offline Server Bundle

Dieses Paket enthält alle Docker-Images und Konfigurationen für den kompletten CustomVoCat-Backend-Stack:
- `customvocat-server:latest` (Realtime Voice Server mit Whisper STT + Piper TTS + UPnP/Radio-MCP)
- `customvocat-searmcp:latest` (Web-Suche & Web-Research MCP)
- `searxng/searxng:latest` (Lokales Metasuch-Backend)

## Schnellstart auf dem Zielrechner

1. Archiv entpacken und in den Ordner wechseln.
2. `.env.example` nach `.env` kopieren und bei Bedarf anpassen:
   - **LM Studio (Standard):** `LLM_BASE_URL=http://host.docker.internal:1234/v1` und `LLM_MODEL=auto` (Server in LM Studio aktivieren!)
   - **Ollama:** `LLM_BASE_URL=http://host.docker.internal:11434/v1` und `LLM_MODEL=qwen3:8b`
   - **Whisper-Größe:** `WHISPER_MODEL=tiny|base|small|medium|large-v3-turbo`
   - **Piper-Stimme:** `PIPER_VOICE=de_DE-thorsten-medium` (offline enthalten) oder z. B. `de_DE-thorsten-high`
3. Images laden und Stack starten:
   ```bash
   ./load-and-start.sh
   ```
   *(oder manuell: `docker load -i images.tar.gz && docker compose up -d`)*
4. In der ESP-VoCat Web-UI unter **Realtime WebSocket URL** eintragen:
   - **Lokales LLM / LM Studio / Ollama (Whisper + Piper):**
     ```text
     ws://<IP-DIESES-RECHNERS>:8765/v1/realtime
     ```
   - **OpenAI Realtime Cloud (echte OpenAI-Stimme + ALLE lokalen MCPs wie UPnP, Radio, SearMCP):**
     ```text
     ws://<IP-DIESES-RECHNERS>:8765/v1/realtime/proxy
     ```
     *(OpenAI API-Key `sk-...` einfach wie gewohnt in der VoCat Web-UI eintragen oder als `OPENAI_API_KEY` in `.env` setzen!)*
EOF

# 5. Export Docker images into images.tar.gz and package portable archive
echo "[5/5] Exporting Docker images to ${BUNDLE_DIR}/images.tar.gz (this takes ~20-40s) ..."
docker save \
    customvocat-server:latest \
    customvocat-searmcp:latest \
    searxng/searxng:latest \
    | gzip -1 > "${BUNDLE_DIR}/images.tar.gz"

echo "      Creating portable archive ${OUT_ROOT}/${BUNDLE_NAME}.tar ..."
tar -C "${OUT_ROOT}" -cf "${OUT_ROOT}/${BUNDLE_NAME}.tar" "${BUNDLE_NAME}"

echo "      Validating release docker-compose.yml ..."
docker compose -f "${BUNDLE_DIR}/docker-compose.yml" --env-file "${BUNDLE_DIR}/.env.example" config -q

echo ""
echo "=== Release Bundle Ready! ==="
ls -lh "${BUNDLE_DIR}/images.tar.gz" "${OUT_ROOT}/${BUNDLE_NAME}.tar"
