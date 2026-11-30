#!/usr/bin/env bash
# ==============================================================================
# kali-npu-server.sh — Bit-to-Bit Full NPU Sentinel Server Launcher for Kali
# Offloads object detection + face embeddings to NPU while keeping Kali OS in
# low-power appliance mode (~700 MB OS RAM headless, ~0-2% idle CPU).
#
# Usage:
#   ./kali-npu-server.sh [OPTIONS] [-- extra server.py args]
#
# Options:
#   --strict-npu   Enforce strict NPU-only mode (SENTINEL_NPU_ONLY=1, only_npu).
#   --hybrid       Use 90:10 Hybrid mode (NPU continuous obj + GPU face).
#   --with-cc      Also launch Control Center (:5001) alongside Sentinel (:5000).
#   --headless     Stop GUI display manager & drop clean caches (~700 MB OS RAM).
#   --powersave    Set Linux CPU governor to 'powersave'.
#   --daemon       Run in background (logs -> logs/kali-npu-server.log).
#   --status       Show NPU server PID, RSS MB, CPU%, and system free RAM.
#   --stop         Stop background NPU server (and Control Center if started).
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
LOG_DIR="$SCRIPT_DIR/logs"
PID_FILE="$LOG_DIR/kali-npu-server.pid"
CC_PID_FILE="$LOG_DIR/kali-cc.pid"
LOG_FILE="$LOG_DIR/kali-npu-server.log"
CC_LOG_FILE="$LOG_DIR/kali-cc.log"

HEADLESS=0
POWERSAVE=0
DAEMON=0
WITH_CC=0
ACTION="start"
EXEC_PROFILE="npu_cpu"
NPU_ONLY=0
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
  case "$1" in
    --strict-npu) EXEC_PROFILE="only_npu"; NPU_ONLY=1; shift ;;
    --hybrid) EXEC_PROFILE="hybrid_90_10"; NPU_ONLY=0; shift ;;
    --with-cc) WITH_CC=1; shift ;;
    --headless) HEADLESS=1; shift ;;
    --powersave) POWERSAVE=1; shift ;;
    --daemon) DAEMON=1; shift ;;
    --status) ACTION="status"; shift ;;
    --stop) ACTION="stop"; shift ;;
    -h|--help)
      sed -n '2,20p' "$0"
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
  echo "=== System Memory & NPU Device ==="
  free -m || true
  [ -e /dev/accel/accel0 ] && echo "[+] XDNA NPU node: /dev/accel/accel0" || echo "[i] /dev/accel/accel0 not present"
  if [ -f "$PID_FILE" ]; then
    PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
      echo "=== Sentinel NPU Server (PID $PID) ==="
      ps -p "$PID" -o pid,ppid,%cpu,%mem,rss,etime,cmd
      return 0
    fi
  fi
  echo "[i] Sentinel NPU background server is not running."
  return 1
}

stop_server() {
  for pf in "$PID_FILE" "$CC_PID_FILE"; do
    if [ -f "$pf" ]; then
      PID="$(cat "$pf" 2>/dev/null || true)"
      if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        echo "[*] Stopping PID $PID ($pf)..."
        kill "$PID" || true
        sleep 1
        kill -9 "$PID" 2>/dev/null || true
      fi
      rm -f "$pf"
    fi
  done
  echo "[+] Stopped."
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

# Auto-discover Linux XRT / Ryzen AI NPU runtime if installed
if [ -f /opt/xilinx/xrt/setup.sh ]; then
  # shellcheck disable=SC1091
  source /opt/xilinx/xrt/setup.sh >/dev/null 2>&1 || true
fi
for d in /opt/ryzen-ai* /opt/ryzen_ai* /usr/local/ryzen-ai*; do
  if [ -d "$d" ]; then
    export RYZEN_AI_INSTALLATION_PATH="$d"
    [ -d "$d/lib" ] && export LD_LIBRARY_PATH="$d/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    break
  fi
done

# Low-memory & low-idle-CPU runtime tuning for weeks-long NPU appliance runs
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
export SENTINEL_NPU_ONLY="$NPU_ONLY"
export PYTHONPATH="$SCRIPT_DIR/.npu_pkgs:$SCRIPT_DIR${PYTHONPATH:+:$PYTHONPATH}"

PY_BIN=""
for cand in \
  "${RYZEN_AI_PYTHON:-}" \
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
  echo "[!] No Python interpreter found. Run ./kali-setup.sh --with-npu inside Kali first." >&2
  exit 1
fi

cd "$SCRIPT_DIR"
mkdir -p "$LOG_DIR"

echo "[*] Pre-flight NPU / ONNX Runtime provider check:"
"$PY_BIN" - <<'PY' || true
import onnxruntime as ort
from npu import get_accelerator_summary
s = get_accelerator_summary(ort.get_available_providers())
print("    Available EPs:", s.get("available_providers"))
print("    Active Target:", s.get("active_target"))
print("    XDNA Node:    ", s.get("amd_ryzen_ai", {}).get("xdna_device_node"))
PY

INHIBIT_PREFIX=()
if command -v systemd-inhibit >/dev/null 2>&1; then
  INHIBIT_PREFIX=(systemd-inhibit --what=sleep:idle:handle-lid-switch --who="Sentinel NPU Server" --why="24/7 Smart Door NPU Monitoring")
fi

echo "[*] Launching Sentinel Bit-to-Bit NPU Server (os_backend=kali, profile=$SENTINEL_EXEC_PROFILE, npu_only=$SENTINEL_NPU_ONLY)..."
if [ "$DAEMON" -eq 1 ]; then
  if [ "$WITH_CC" -eq 1 ] && [ -f "$SCRIPT_DIR/control_center.py" ]; then
    nohup "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/control_center.py" >"$CC_LOG_FILE" 2>&1 &
    echo $! > "$CC_PID_FILE"
    echo "[+] Control Center (:5001) started in background (PID $(cat "$CC_PID_FILE"))"
  fi
  nohup "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/server.py" --os-backend kali "${EXTRA_ARGS[@]}" >"$LOG_FILE" 2>&1 &
  echo $! > "$PID_FILE"
  echo "[+] Sentinel NPU Server (:5000) started in background (PID $(cat "$PID_FILE")) -> $LOG_FILE"
  sleep 1
  show_status || true
else
  if [ "$WITH_CC" -eq 1 ] && [ -f "$SCRIPT_DIR/control_center.py" ]; then
    "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/control_center.py" >"$CC_LOG_FILE" 2>&1 &
    echo $! > "$CC_PID_FILE"
    trap 'stop_server' EXIT INT TERM
  fi
  exec "${INHIBIT_PREFIX[@]}" "$PY_BIN" "$SCRIPT_DIR/server.py" --os-backend kali "${EXTRA_ARGS[@]}"
fi
