#!/usr/bin/env bash
# Starts/stops the headed Playwright MCP server on the host desktop (DISPLAY=:0)
# bound privately to the Docker bridge (172.17.0.1:8931) so vocat-realtime-local
# can drive a visible Chromium window you can watch live.
set -euo pipefail

CMD="${1:-start}"
PORT="${PLAYWRIGHT_MCP_PORT:-8931}"
HOST="${PLAYWRIGHT_MCP_HOST:-$(ip -4 -o addr show docker0 2>/dev/null | awk '{print $4}' | cut -d/ -f1 || echo 172.17.0.1)}"
[ -n "$HOST" ] || HOST="172.17.0.1"

PID_FILE="/tmp/vocat_playwright_mcp.pid"
LOG_FILE="/tmp/vocat_playwright_mcp.log"

find_pw_bin() {
    if command -v playwright-mcp >/dev/null 2>&1; then
        command -v playwright-mcp
        return 0
    fi
    local cand
    cand=$(ls -1 "${HOME}"/.nvm/versions/node/*/bin/playwright-mcp 2>/dev/null | sort -V | tail -n 1 || true)
    if [ -n "$cand" ] && [ -x "$cand" ]; then
        echo "$cand"
        return 0
    fi
    return 1
}

is_running() {
    [ -f "$PID_FILE" ] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null
}

case "$CMD" in
    start)
        if is_running; then
            echo "Playwright MCP already running (PID $(cat "$PID_FILE")) at http://${HOST}:${PORT}/mcp"
            exit 0
        fi
        PW_BIN="$(find_pw_bin)" || {
            echo "WARNING: playwright-mcp not found (install with: npm i -g @playwright/mcp)" >&2
            exit 1
        }
        export DISPLAY="${DISPLAY:-:0}"
        export PATH="$(dirname "$PW_BIN"):$PATH"
        nohup "$PW_BIN" \
            --browser chromium \
            --host "$HOST" \
            --port "$PORT" \
            --allowed-hosts "*" \
            --shared-browser-context \
            --image-responses omit \
            --viewport-size 1280x800 \
            >"$LOG_FILE" 2>&1 &
        echo $! > "$PID_FILE"
        for _ in $(seq 1 20); do
            if grep -q "Listening on" "$LOG_FILE" 2>/dev/null; then
                echo "Playwright MCP (headed, DISPLAY=$DISPLAY) started: http://${HOST}:${PORT}/mcp (PID $(cat "$PID_FILE"))"
                exit 0
            fi
            sleep 0.2
        done
        echo "Started Playwright MCP (PID $(cat "$PID_FILE")); see $LOG_FILE"
        ;;
    stop)
        if is_running; then
            kill "$(cat "$PID_FILE")" 2>/dev/null || true
            rm -f "$PID_FILE"
            echo "Playwright MCP stopped."
        else
            rm -f "$PID_FILE"
            echo "Playwright MCP is not running."
        fi
        ;;
    status)
        if is_running; then
            echo "RUNNING (PID $(cat "$PID_FILE")) http://${HOST}:${PORT}/mcp"
        else
            echo "STOPPED"
            exit 1
        fi
        ;;
    run)
        PW_BIN="$(find_pw_bin)"
        export DISPLAY="${DISPLAY:-:0}"
        export PATH="$(dirname "$PW_BIN"):$PATH"
        exec "$PW_BIN" \
            --browser chromium \
            --host "$HOST" \
            --port "$PORT" \
            --allowed-hosts "*" \
            --shared-browser-context \
            --image-responses omit \
            --viewport-size 1280x800
        ;;
    *)
        echo "Usage: $0 {start|stop|status|run}" >&2
        exit 2
        ;;
esac
