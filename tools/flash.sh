#!/usr/bin/env bash
# Compile and upload the firmware over the board's UART (CH343) USB-C port -- never the native USB port.
# Works in WSL (using the Windows arduino-cli.exe), Linux and macOS.
#
#   tools/flash.sh              # find the board, compile, upload (retries: "wrong boot mode" is normal)
#   PORT=COM12 tools/flash.sh   # skip detection (Linux example: PORT=/dev/ttyACM0)
#   DRY_RUN=1 tools/flash.sh    # print what would run, flash nothing
#   COMPILE_ONLY=1 tools/flash.sh
#
# Environment: ARDUINO_CLI (path to arduino-cli), PORT, FQBN, UART_VID_PID (default 1A86:55D3 = CH343),
#              ATTEMPTS (default 10)
set -euo pipefail

cd "$(dirname "$0")/.."
SKETCH_DIR="firmware/on-erator"
FQBN="${FQBN:-esp32:esp32:esp32s3:USBMode=default}"   # USB-OTG (TinyUSB) is required for the native HID keyboard
UART_VID_PID="${UART_VID_PID:-1A86:55D3}"
ATTEMPTS="${ATTEMPTS:-10}"

[ -f "$SKETCH_DIR/config.h" ] || { echo "No $SKETCH_DIR/config.h - run: python3 tools/gen-config.py" >&2; exit 1; }

# --- find arduino-cli ---
CLI="${ARDUINO_CLI:-}"
if [ -z "$CLI" ]; then
  for c in arduino-cli arduino-cli.exe; do command -v "$c" >/dev/null 2>&1 && CLI="$c" && break; done
fi
if [ -z "$CLI" ] && command -v cmd.exe >/dev/null 2>&1; then   # WSL: look in the usual Windows install spot
  LAD="$(cmd.exe /c "echo %LOCALAPPDATA%" 2>/dev/null | tr -d '\r')"
  [ -n "$LAD" ] && [ -x "$(wslpath "$LAD")/arduino-cli/arduino-cli.exe" ] && CLI="$(wslpath "$LAD")/arduino-cli/arduino-cli.exe"
fi
[ -n "$CLI" ] || { echo "arduino-cli not found. Install it (https://arduino.github.io/arduino-cli/) or set ARDUINO_CLI." >&2; exit 1; }

# A Windows arduino-cli.exe run from WSL needs a Windows-style sketch path.
SKETCH="$SKETCH_DIR"
case "$CLI" in *.exe) command -v wslpath >/dev/null 2>&1 && SKETCH="$(wslpath -w "$PWD/$SKETCH_DIR")" ;; esac

run() { if [ "${DRY_RUN:-0}" = "1" ]; then echo "[dry run] $*"; else "$@"; fi; }

echo "==> Compiling ($FQBN)"
run "$CLI" compile --fqbn "$FQBN" "$SKETCH"
[ "${COMPILE_ONLY:-0}" = "1" ] && { echo "==> Compile only - done."; exit 0; }

# --- find the UART port ---
PORT="${PORT:-}"
if [ -z "$PORT" ]; then
  PORT="$("$CLI" board list --format json 2>/dev/null | python3 -c '
import json, sys
want = sys.argv[1].lower().split(":")
try:
    data = json.load(sys.stdin)
except Exception:
    sys.exit(0)
ports = data.get("detected_ports", data) if isinstance(data, dict) else data
for p in ports:
    props = (p.get("port") or {}).get("properties") or {}
    if props.get("vid", "").lower().replace("0x", "") == want[0] and props.get("pid", "").lower().replace("0x", "") == want[1]:
        print(p["port"]["address"]); break
' "$UART_VID_PID" || true)"
fi
if [ -z "$PORT" ]; then
  echo "Couldn't find the UART port (USB ID $UART_VID_PID). Plug in the board's UART USB-C port, or set PORT=..." >&2
  [ "${DRY_RUN:-0}" = "1" ] && PORT="<detected-port>" || exit 1
fi
echo "==> Uploading to $PORT (retries up to $ATTEMPTS times; 'Wrong boot mode' failures are normal)"

n=1
until run "$CLI" upload --fqbn "$FQBN" --port "$PORT" "$SKETCH"; do
  [ "$n" -ge "$ATTEMPTS" ] && { echo "Upload failed after $ATTEMPTS attempts." >&2; exit 1; }
  echo "==> Attempt $n failed, retrying..."; n=$((n + 1)); sleep 1
done
echo "==> Done. The board reboots; find its address on your router or at the portal URL printed on its serial console."
