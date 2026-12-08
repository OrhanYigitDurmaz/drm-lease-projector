#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="${SCRIPT_DIR}/drm-lease-gst"

restore_gnome_display() {
    echo "[run-projector] Restoring HDMI-1 back to GNOME desktop..." >&2
    gdctl set \
        --logical-monitor --monitor eDP-1 --mode 2944x1840@89.999 --primary --scale 2 --color-mode bt2100 \
        --logical-monitor --monitor HDMI-1 --mode 1920x1080@60.000 --right-of eDP-1 || true
}

trap restore_gnome_display EXIT INT TERM

echo "[run-projector] Detaching HDMI-1 from GNOME and advertising it for DRM lease..." >&2
gdctl set \
    --logical-monitor --monitor eDP-1 --mode 2944x1840@89.999 --primary --scale 2 --color-mode bt2100 \
    --for-lease-monitor HDMI-1

exec_rc=0
"${BIN}" --connector HDMI-1 --mode 1920x1080@60 "$@" || exec_rc=$?
exit "${exec_rc}"
