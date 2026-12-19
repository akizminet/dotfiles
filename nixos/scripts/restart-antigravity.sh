#!/usr/bin/env bash
# Robust Antigravity Desktop Restart Script
# Safely restarts Antigravity even when invoked from inside an active Antigravity session.

set -euo pipefail

LOG_FILE="/tmp/antigravity-restart.log"

# If not already running inside detached systemd-run worker, detach immediately
if [ "${ANTIGRAVITY_RESTART_WORKER:-0}" != "1" ]; then
    echo "🚀 Handing off Antigravity restart to detached systemd user unit..."
    UNIT_NAME="antigravity-restart-$(date +%s)"
    systemd-run --user --unit="${UNIT_NAME}" \
        --setenv=ANTIGRAVITY_RESTART_WORKER=1 \
        --setenv=WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-1}" \
        --setenv=DISPLAY="${DISPLAY:-:0}" \
        --setenv=XDG_CURRENT_DESKTOP="${XDG_CURRENT_DESKTOP:-Hyprland}" \
        --setenv=PATH="${PATH}" \
        "$0" "${@}" >/dev/null 2>&1
    echo "✅ Detached restart job spawned (${UNIT_NAME}). Antigravity will restart in ~2 seconds."
    exit 0
fi

# ==================== DETACHED WORKER PROCESS ====================
exec >> "${LOG_FILE}" 2>&1
echo "=========================================="
echo "Restart initiated at $(date)"

# 1. Wait briefly to allow the calling agent/conversation to finish and flush messages
echo "[1/4] Waiting 2 seconds for active conversation to cleanly flush..."
sleep 2

# 2. Gracefully terminate existing Antigravity desktop & language_server processes
PROCESS_PATTERNS=(
    '[a]ntigravity-bin[^/]*/libexec/antigravity/antigravity(-app)?'
    '[o]pt/antigravity(\.old)?/antigravity(-app)?'
    '(libexec|opt)/antigravity(\.old)?/resources/bin/language_server'
)

terminate_processes() {
    local sig="$1"
    local pattern
    for pattern in "${PROCESS_PATTERNS[@]}"; do
        pkill "-${sig}" -f "${pattern}" || true
    done
}

has_running_processes() {
    local pattern
    for pattern in "${PROCESS_PATTERNS[@]}"; do
        if pgrep -f "${pattern}" >/dev/null; then
            return 0
        fi
    done
    return 1
}

echo "[2/4] Terminating existing Antigravity processes..."
terminate_processes TERM

# 3. Wait for processes to exit (up to 6 seconds)
for i in {1..12}; do
    if ! has_running_processes; then
        echo "All Antigravity processes exited cleanly."
        break
    fi
    sleep 0.5
done

# Force kill if any process is still lingering
if has_running_processes; then
    echo "Force-killing remaining Antigravity processes..."
    terminate_processes 9
fi

sleep 1

# 4. Launch new Antigravity instance
echo "[4/4] Launching Antigravity..."
ANTIGRAVITY_BIN=""
if command -v antigravity >/dev/null 2>&1; then
    candidate="$(command -v antigravity)"
    if [ -x "${candidate}" ]; then
        ANTIGRAVITY_BIN="${candidate}"
    fi
fi

if [ -z "${ANTIGRAVITY_BIN}" ]; then
    for candidate in \
        "/etc/profiles/per-user/${USER}/bin/antigravity" \
        "${HOME}/opt/antigravity/antigravity-app" \
        "${HOME}/opt/antigravity/antigravity"; do
        if [ -x "${candidate}" ]; then
            ANTIGRAVITY_BIN="${candidate}"
            break
        fi
    done
fi

if [ -n "${ANTIGRAVITY_BIN}" ]; then
    # Bypass single-instance check in launcher since we just killed the old instance
    exec "${ANTIGRAVITY_BIN}" "$@"
else
    echo "❌ Antigravity binary not found!" >&2
    exit 1
fi
