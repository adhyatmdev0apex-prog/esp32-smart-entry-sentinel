#!/usr/bin/env bash
# ==============================================================================
# kali-start.sh — Low-Power Kali Appliance Launcher (Normal / Balanced Server)
# Targets ~700 MB OS RAM (headless) and ~0-2% idle CPU for weeks-long uptime.
#
# Usage:
#   ./kali-start.sh [OPTIONS] [-- extra server.py args]
#
# Options:
#   --headless        Stop GUI display manager (lightdm/gdm3/sddm) & drop caches
#                     so Kali sits around ~700 MB RAM instead of ~1.5 GB.
#   --powersave       Set Linux CPU governor to 'powersave' for cool 24/7 runs.
#   --profile <mode>  Execution profile (default: cpu_gpu_50_50).
#   --daemon          Run in background (logs -> logs/kali-server.log).
#   --status          Show running server PID, RSS MB, CPU%, and system free RAM.
#   --stop            Stop background Sentinel server.
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
LOG_DIR="$SCRIPT_DIR/logs"
PID_FILE="$LOG_DIR/kali-server.pid"
LOG_FILE="$LOG_DIR/kali-server.log"

HEADLESS=0
POWERSAVE=0
DAEMON=0
ACTION="start"
EXEC_PROFILE="${SENTINEL_EXEC_PROFILE:-cpu_gpu_50_50}"
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
  case "$1" in
    --headless) HEADLESS=1; shift ;;
    --powersave) POWERSAVE=1; shift ;;
    --daemon) DAEMON=1; shift ;;
    --status) ACTION="status"; shift ;;
    --stop) ACTION="stop"; shift ;;
    --profile)
      EXEC_PROFILE="${2:?Missing profile name}"
      shift 2
      ;;
    -h|--help)
      sed -n '2,18p' "$0"
      exit 0
      ;;
    --)
      shift
      EXTRA_ARGS+=("$@")
      break
      ;;
    *)
      EXTRA_ARGS+=("$1")
      shift
      ;;
  esac
done

show_status() {
  echo "=== System Memory & Idle Footprint ==="
  free -m || true
  if [ -f "$PID_FILE" ]; then
    PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
      echo "=== Sentinel Server (PID $PID) ==="
      ps -p "$PID" -o pid,ppid,%cpu,%mem,rss,etime,cmd
      return 0
    fi
  fi
  echo "[i] Sentinel background server is not running (no active PID in $PID_FILE)."
  return 1
}

stop_server() {
  if [ -f "$PID_FILE" ]; then
    PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
      echo "[*] Stopping Sentinel server (PID $PID)..."
      kill "$PID" || true
      sleep 1
      kill -9 "$PID" 2>/dev/null || true
    fi
    rm -f "$PID_FILE"
    echo "[+] Stopped."
  else
    echo "[i] No PID file found at $PID_FILE."
  fi
}

case "$ACTION" in
  status) show_status; exit $? ;;
  stop) stop_server; exit 0 ;;
esac

if [ "$HEADLESS" -eq 1 ]; then
  echo "[*] Switching Kali to headless multi-user mode (~700 MB OS RAM)..."
  for dm in lightdm gdm3 sddm; do
    if systemctl is-active --quiet "$dm" 2>/dev/null; then
      sudo systemctl stop "$dm" || true
    fi
  done
  sudo systemctl isolate multi-user.target 2>/dev/null || true
  sync
  sudo sh -c 'echo 1 > /proc/sys/vm/drop_caches' 2>/dev/null || true
fi

if [ "$POWERSAVE" -eq 1 ]; then
  echo "[*] Applying low-power CPU governor (powersave)..."
  if command -v cpupower >/dev/null 2>&1; then
    sudo cpupower frequency-set -g powersave >/dev/null 2>&1 || true
  else
    for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
      [ -w "$gov" ] && echo "powersave" > "$gov" 2>/dev/null || true
    done
  fi
fi

# Low-memory & low-idle-CPU runtime tuning for Linux glibc + OpenCV + ONNX
export MALLOC_ARENA_MAX=2
export OMP_NUM_THREADS=2
export OPENBLAS_NUM_THREADS=2
export MKL_NUM_THREADS=2
export NUMEXPR_NUM_THREADS=2
export ORT_INTRA_OP_NUM_THREADS=2
export PYTHONOPTIMIZE=1
export SENTINEL_OS_BACKEND="kali"
export SENTINEL_NPU_API="linux_xdna"
export SENTINEL_HTTP_THREADS="${SENTINEL_HTTP_THREADS:-6}"
export SENTINEL_EXEC_PROFILE="$EXEC_PROFILE"
export SENTINEL_NPU_ONLY=0
export PYTHONPATH="$SCRIPT_DIR/.npu_pkgs:$SCRIPT_DIR${PYTHONPATH:+:$PYTHONPATH}"

PY_BIN=""
for cand in \
  "$SCRIPT_DIR/.venv_kali/bin/python" \
  "$SCRIPT_DIR/.venv/bin/python" \
  "$(command -v python3 2>/dev/null || true)" \
  "$(command -v python 2>/dev/null || true)"; do
  if [ -n "$cand" ] && [ -x "$cand" ]; then
    PY_BIN="$cand"
    break
  fi
done

if [ -z "$PY_BIN" ]; then
  echo "[!] No Python interpreter found. Run ./kali-setup.sh inside Kali first." >&2
  exit 1
fi

cd "$SCRIPT_DIR"
mkdir -p "$LOG_DIR"

INHIBIT_PREFIX=()
if command -v systemd-inhibit >/dev/null 2>&1; then
  INHIBIT_PREFIX=(systemd-inhibit --what=sleep:idle:handle-lid-switch --who="Sentinel Server" --why="24/7 Smart Door Security")
fi

echo "[*] Starting Sentinel Normal Server (os_backend=kali, profile=$SENTINEL_EXEC_PROFILE, python=$PY_BIN)..."
if [ "$DAEMON" -eq 1 ]; then
  nohup "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/server.py" --os-backend kali "${EXTRA_ARGS[@]}" >"$LOG_FILE" 2>&1 &
  echo $! > "$PID_FILE"
  echo "[+] Started in background (PID $(cat "$PID_FILE")) -> $LOG_FILE"
  sleep 1
  show_status || true
else
  exec "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/server.py" --os-backend kali "${EXTRA_ARGS[@]}"
fi
