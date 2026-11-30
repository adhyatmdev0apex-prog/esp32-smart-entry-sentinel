#!/usr/bin/env bash
# ==============================================================================
# kali-setup.sh — One-Time Kali Linux Server Appliance & Sentinel Setup
# Run this INSIDE Kali Linux (do NOT run on Windows).
#
# Usage:
#   bash kali-setup.sh [--with-npu] [--enable-appliance-mode]
#
# Flags:
#   --with-npu               Install OpenVINO NPU runtime & configure /dev/accel
#                            permissions for Ryzen AI / XDNA / Intel NPU.
#   --enable-appliance-mode  Configure logind (ignore lid close/idle sleep) &
#                            disable NetworkManager Wi-Fi powersave for weeks-long
#                            unattended uptime (~700 MB RAM headless target).
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
VENV_DIR="$SCRIPT_DIR/.venv_kali"
WITH_NPU=0
APPLIANCE_MODE=0

for arg in "$@"; do
  case "$arg" in
    --with-npu) WITH_NPU=1 ;;
    --enable-appliance-mode) APPLIANCE_MODE=1 ;;
    -h|--help)
      sed -n '2,16p' "$0"
      exit 0
      ;;
    *)
      echo "[!] Unknown option: $arg" >&2
      exit 1
      ;;
  esac
done

if [ "$(uname -s)" != "Linux" ]; then
  echo "[!] kali-setup.sh is intended for Kali / Debian Linux (detected: $(uname -s))." >&2
  exit 1
fi

echo "=================================================================="
echo "  Sentinel Smart Door — Kali Linux Appliance Setup"
echo "  Project: $SCRIPT_DIR"
echo "  Venv:    $VENV_DIR"
echo "=================================================================="

echo "[1/4] Installing minimal Linux system packages..."
sudo apt-get update -qq
sudo apt-get install -y --no-install-recommends \
  python3 python3-venv python3-pip \
  libgl1 libglib2.0-0 ffmpeg avahi-daemon \
  network-manager iproute2 iw cpufrequtils || true

echo "[2/4] Creating isolated Python venv ($VENV_DIR)..."
if [ ! -d "$VENV_DIR" ]; then
  python3 -m venv "$VENV_DIR"
fi
"$VENV_DIR/bin/python" -m pip install --upgrade pip wheel setuptools

echo "[3/4] Installing Sentinel Python dependencies..."
"$VENV_DIR/bin/pip" install \
  flask waitress numpy opencv-python-headless pillow requests \
  psutil zeroconf onnxruntime

if [ "$WITH_NPU" -eq 1 ]; then
  echo "[+] --with-npu enabled: installing OpenVINO ONNX Runtime & checking XDNA NPU..."
  "$VENV_DIR/bin/pip" install onnxruntime-openvino || true
  if [ -e /dev/accel/accel0 ]; then
    echo "[+] Detected AMD XDNA NPU device node: /dev/accel/accel0"
    sudo usermod -aG render,video "${USER:-$(whoami)}" 2>/dev/null || true
    sudo tee /etc/udev/rules.d/99-amdxdna.rules >/dev/null <<'EOF'
SUBSYSTEM=="accel", KERNEL=="accel*", MODE="0666"
EOF
    sudo udevadm control --reload-rules 2>/dev/null || true
    sudo udevadm trigger --subsystem-match=accel 2>/dev/null || true
  else
    echo "[i] /dev/accel/accel0 not present yet (install amdxdna driver/XRT if using Ryzen AI NPU on Linux)."
  fi
fi

if [ "$APPLIANCE_MODE" -eq 1 ]; then
  echo "[4/4] Configuring Kali Low-Power Appliance Mode (24/7 Lid-Closed + Wi-Fi Always-On)..."
  sudo mkdir -p /etc/systemd/logind.conf.d /etc/NetworkManager/conf.d
  sudo tee /etc/systemd/logind.conf.d/99-sentinel-appliance.conf >/dev/null <<'EOF'
[Login]
HandleLidSwitch=ignore
HandleLidSwitchExternalPower=ignore
HandleLidSwitchDocked=ignore
IdleAction=ignore
EOF
  sudo tee /etc/NetworkManager/conf.d/99-sentinel-wifi-powersave-off.conf >/dev/null <<'EOF'
[connection]
wifi.powersave = 2
EOF
  sudo systemctl restart systemd-logind 2>/dev/null || true
  sudo systemctl reload NetworkManager 2>/dev/null || true
  echo "[+] Lid-switch sleep disabled & Wi-Fi powersave turned OFF."
  echo "[i] To drop Kali desktop RAM from ~1.5 GB down to ~700 MB anytime, run:"
  echo "      sudo systemctl isolate multi-user.target"
  echo "    (Or pass --headless to kali-start.sh / kali-npu-server.sh)"
else
  echo "[4/4] Skipping appliance systemd tweaks (pass --enable-appliance-mode to configure lid/Wi-Fi)."
fi

chmod +x "$SCRIPT_DIR/kali-setup.sh" "$SCRIPT_DIR/kali-start.sh" "$SCRIPT_DIR/kali-npu-server.sh" 2>/dev/null || true

echo ""
echo "[+] Kali setup complete!"
echo "    Normal balanced server: ./kali-start.sh --headless --powersave"
echo "    Full NPU server:        ./kali-npu-server.sh --headless --powersave"
