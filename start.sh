#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

HOST="127.0.0.1"
PORT="${HAVEN_DASH_PORT:-8080}"
SOCK_PATH="${HAVEN_SOCK_PATH:-/tmp/haven.sock}"
OPEN_BROWSER=1
FORCE_BUILD=0
RUN_TESTS=0

usage() {
    cat <<'EOF'
Usage: ./start.sh [OPTIONS]

Builds Haven Kernel (if needed), starts the Web Dashboard, opens it in your
browser, and launches the interactive Haven Shell + TUI.

Options:
  --port <PORT>    Web dashboard port (default: 8080)
  --no-browser     Do not auto-open the dashboard URL in your browser
  --build          Force clean rebuild before starting
  --test           Run the full verification suite (make test-all) before starting
  -h, --help       Show this help message
EOF
}

while (($# > 0)); do
    case "$1" in
        --port)
            if (($# < 2)) || ! [[ "$2" =~ ^[0-9]+$ ]] || (( $2 < 1 || $2 > 65535 )); then
                echo "Error: --port requires a valid TCP port (1-65535)" >&2
                exit 2
            fi
            PORT="$2"
            shift 2
            ;;
        --no-browser)
            OPEN_BROWSER=0
            shift
            ;;
        --build)
            FORCE_BUILD=1
            shift
            ;;
        --test)
            RUN_TESTS=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

STARTED_DASH=0
DASH_PID=""
DASH_LOG="${TMPDIR:-/tmp}/haven_dash_${PORT}.log"

cleanup() {
    if ((STARTED_DASH == 1)) && [[ -n "$DASH_PID" ]] && kill -0 "$DASH_PID" 2>/dev/null; then
        kill "$DASH_PID" 2>/dev/null || true
        wait "$DASH_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if ((FORCE_BUILD == 1)); then
    echo "[start] Clean building Haven Kernel..."
    make clean
    make all
else
    make -s standalone-shell tools
fi

if ((RUN_TESTS == 1)); then
    echo "[start] Running full test suite..."
    make test-all
fi

DASH_URL="http://${HOST}:${PORT}"

if curl -fsS --noproxy '*' --max-time 1 "${DASH_URL}/api/state" >/dev/null 2>&1; then
    echo "[start] Web Dashboard already active at ${DASH_URL}"
else
    python3 "$SCRIPT_DIR/dash/server.py" --host "$HOST" --port "$PORT" --sock "$SOCK_PATH" >"$DASH_LOG" 2>&1 &
    DASH_PID=$!
    STARTED_DASH=1

    ready=0
    for _ in $(seq 1 30); do
        if ! kill -0 "$DASH_PID" 2>/dev/null; then
            echo "[start] Web Dashboard exited unexpectedly:" >&2
            cat "$DASH_LOG" >&2 || true
            exit 1
        fi
        if curl -fsS --noproxy '*' --max-time 1 "${DASH_URL}/api/state" >/dev/null 2>&1; then
            ready=1
            break
        fi
        sleep 0.1
    done
    if ((ready == 0)); then
        echo "[start] Timed out waiting for Web Dashboard at ${DASH_URL}" >&2
        cat "$DASH_LOG" >&2 || true
        exit 1
    fi
    echo "[start] Web Dashboard started at ${DASH_URL} (log: ${DASH_LOG})"
fi

if ((OPEN_BROWSER == 1)) && [[ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]] && command -v xdg-open >/dev/null 2>&1; then
    nohup xdg-open "$DASH_URL" >/dev/null 2>&1 &
fi

echo "[start] Haven IPC socket : ${SOCK_PATH}"
echo "[start] Inside Haven, press F3 (full menu) or run 'demo' | Type 'exit' to quit."

set +e
HAVEN_SOCK_PATH="$SOCK_PATH" "$SCRIPT_DIR/build/haven"
rc=$?
set -e
exit "$rc"
