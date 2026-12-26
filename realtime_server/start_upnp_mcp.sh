#!/usr/bin/env bash
# Starts/stops the host-side UPnP MediaServer MCP server bound to Docker bridge
# (172.17.0.1:8932/mcp) so SSDP multicast discovers LAN UPnP servers (Synology NAS, MiniDLNA, etc.).
set -euo pipefail

CMD="${1:-start}"
PORT="${UPNP_MCP_PORT:-8932}"
HOST="${UPNP_MCP_HOST:-$(ip -4 -o addr show docker0 2>/dev/null | awk '{print $4}' | cut -d/ -f1 || echo 172.17.0.1)}"
[ -n "$HOST" ] || HOST="172.17.0.1"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SERVER_PY="${SCRIPT_DIR}/upnp_mcp_server.py"
PID_FILE="/tmp/vocat_upnp_mcp.pid"
LOG_FILE="/tmp/vocat_upnp_mcp.log"

is_running() {
    [ -f "$PID_FILE" ] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null
}

case "$CMD" in
    start)
        if is_running; then
            echo "UPnP MediaServer MCP already running (PID $(cat "$PID_FILE")) at http://${HOST}:${PORT}/mcp"
            exit 0
        fi
        nohup python3 "$SERVER_PY" --host "$HOST" --port "$PORT" >"$LOG_FILE" 2>&1 &
        echo $! > "$PID_FILE"
        for _ in $(seq 1 20); do
            if curl -sf "http://${HOST}:${PORT}/health" >/dev/null 2>&1; then
                echo "UPnP MediaServer MCP started: http://${HOST}:${PORT}/mcp (PID $(cat "$PID_FILE"))"
                exit 0
            fi
            sleep 0.2
        done
        echo "Started UPnP MediaServer MCP (PID $(cat "$PID_FILE")); see $LOG_FILE"
        ;;
    stop)
        if is_running; then
            kill "$(cat "$PID_FILE")" 2>/dev/null || true
            rm -f "$PID_FILE"
            echo "UPnP MediaServer MCP stopped."
        else
            rm -f "$PID_FILE"
            echo "UPnP MediaServer MCP is not running."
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
        exec python3 "$SERVER_PY" --host "$HOST" --port "$PORT"
        ;;
    *)
        echo "Usage: $0 {start|stop|status|run}" >&2
        exit 2
        ;;
esac
