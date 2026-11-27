import os
import sys
import socket
import hashlib
import time
import argparse
import shutil
import subprocess
import urllib.request
import re

DEFAULT_IP = "192.168.29.10"
DEFAULT_PORT = 3232

TARGETS = {
    "cam": {"env": "esp32cam", "ip": "192.168.29.10"},
    "wroom": {"env": "esp32wroom", "ip": "192.168.29.20"},
}

def get_project_root():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    return os.path.dirname(script_dir)

def load_cluster_key():
    secrets_path = os.path.join(get_project_root(), "firmware", "esp32-cam", "include", "secrets.h")
    try:
        if os.path.exists(secrets_path):
            with open(secrets_path, "r", encoding="utf-8", errors="ignore") as f:
                m = re.search(r'#define\s+SECRET_CLUSTER_HMAC_KEY\s+"([^"]+)"', f.read())
                if m:
                    return m.group(1)
    except Exception:
        pass
    return "sentinel-hmac-2026-x9k4m7q2v8p1w5z3r6t0y4n8b2c7f1d9"

def find_pio_executable():
    pio = shutil.which("pio")
    if pio:
        return pio
    win_pio = os.path.join(os.path.expanduser("~"), ".platformio", "penv", "Scripts", "pio.exe")
    if os.path.exists(win_pio):
        return win_pio
    return None

def build_firmware(env_name):
    pio = find_pio_executable()
    if not pio:
        print("Error: PlatformIO ('pio') not found in PATH or ~/.platformio/penv/Scripts/pio.exe")
        return False
    fw_dir = os.path.join(get_project_root(), "firmware", "esp32-cam")
    print(f"\n=== Building {env_name} ===")
    res = subprocess.run([pio, "run", "-d", fw_dir, "-e", env_name])
    return res.returncode == 0

def find_firmware_bin(env_name="esp32cam"):
    script_dir = os.path.dirname(os.path.abspath(__file__))
    root_dir = os.path.dirname(script_dir)
    candidates = [
        os.path.join(root_dir, "firmware", "esp32-cam", ".pio", "build", env_name, "firmware.bin"),
        os.path.join(script_dir, "firmware", "esp32-cam", ".pio", "build", env_name, "firmware.bin"),
        os.path.join(script_dir, ".pio", "build", env_name, "firmware.bin"),
    ]
    for c in candidates:
        if os.path.exists(c):
            return c
    return candidates[0]

def get_routed_host_ip(target_ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((target_ip, 80))
        return s.getsockname()[0]
    finally:
        s.close()

def upload_ota(ip=DEFAULT_IP, port=DEFAULT_PORT, bin_path=None):
    if not bin_path:
        bin_path = find_firmware_bin()

    if not os.path.exists(bin_path):
        print(f"Error: Firmware binary not found at:\n  {bin_path}")
        print("Please build first: pio run -d firmware/esp32-cam")
        return False

    cluster_key = load_cluster_key()

    # Ensure clean RF guard-band XCLK (24 MHz) & QQVGA prior to OTA for maximum transfer speed
    try:
        for var_q in ("xclk&val=24", "framesize&val=0"):
            req = urllib.request.Request(
                f"http://{ip}/control?var={var_q}",
                headers={"X-Cluster-Key": cluster_key, "User-Agent": "Sentinel-OTA"},
            )
            urllib.request.urlopen(req, timeout=2.5).read()
    except Exception:
        pass

    host_ip = get_routed_host_ip(ip)
    content_size = os.path.getsize(bin_path)
    with open(bin_path, 'rb') as f:
        file_md5 = hashlib.md5(f.read()).hexdigest()

    print(f"Target: {ip}:{port} (Host listener: {host_ip})")
    print(f"Firmware: {bin_path} ({content_size:,} bytes, MD5: {file_md5})")

    server_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server_sock.bind((host_ip, 0))
    server_sock.listen(1)
    host_port = server_sock.getsockname()[1]

    inv_msg = f"0 {host_port} {content_size} {file_md5}\n"
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.settimeout(3.0)

    print(f"Sending OTA invitation to {ip}:{port}...")
    for attempt in range(12):
        try:
            udp.sendto(inv_msg.encode(), (ip, port))
            resp = udp.recv(128).decode(errors='ignore').strip()
            if resp.startswith("AUTH "):
                nonce = resp.split(" ", 1)[1].strip()
                cnonce = hashlib.md5(f"{time.time()}{os.urandom(8).hex()}".encode()).hexdigest()
                pass_md5 = hashlib.md5(cluster_key.encode("utf-8")).hexdigest()
                result = hashlib.md5(f"{pass_md5}:{nonce}:{cnonce}".encode()).hexdigest()
                auth_msg = f"200 {cnonce} {result}\n"
                udp.sendto(auth_msg.encode(), (ip, port))
                resp = udp.recv(128).decode(errors='ignore').strip()
            if "OK" in resp:
                print(f"ESP32 accepted invitation on attempt {attempt + 1}")
                break
            if "Authentication Failed" in resp:
                print(f"Error: ESP32 OTA rejected credentials ({resp})")
                server_sock.close()
                udp.close()
                return False
        except Exception:
            time.sleep(0.5)
    else:
        print("Error: No response from ESP32 on port 3232.")
        server_sock.close()
        udp.close()
        return False
    udp.close()

    server_sock.settimeout(18.0)
    try:
        conn, client_addr = server_sock.accept()
        print(f"ESP32 connected from {client_addr}")
    except Exception as e:
        print(f"Connection timeout from ESP32: {e}")
        server_sock.close()
        return False

    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    conn.settimeout(25.0)

    offset = 0
    t_start = time.time()
    last_log = t_start
    ota_ok = False

    print("Uploading firmware...")
    with open(bin_path, 'rb') as f:
        while True:
            chunk = f.read(1024)
            if not chunk:
                break
            try:
                conn.sendall(chunk)
                res = conn.recv(32)
                if not res:
                    raise RuntimeError("Connection closed by ESP32")
                if b"OK" in res:
                    ota_ok = True
                offset += len(chunk)
            except Exception as e:
                print(f"\nTransfer error at {offset}/{content_size}: {e}")
                conn.close()
                server_sock.close()
                return False

            now = time.time()
            if now - last_log >= 2.0 or offset >= content_size:
                pct = (offset / content_size) * 100.0
                rate = (offset / 1024.0) / max(now - t_start, 0.001)
                bar = "#" * int(pct // 5) + "-" * (20 - int(pct // 5))
                print(f"  [{bar}] {pct:5.1f}% ({offset:,}/{content_size:,} bytes, {rate:.1f} KB/s)", flush=True)
                last_log = now

    if not ota_ok:
        try:
            conn.settimeout(30.0)
            while True:
                data = conn.recv(64)
                if not data:
                    break
                if b"OK" in data:
                    ota_ok = True
                    break
        except Exception:
            pass

    conn.close()
    server_sock.close()
    elapsed = time.time() - t_start

    if ota_ok:
        print(f"\n>>> OTA Upload Successful in {elapsed:.1f}s! ESP32 is rebooting. <<<")
        return True
    else:
        print(f"\nFlashing ended after {elapsed:.1f}s without final OK.")
        return False

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description="Build and upload ESP32 firmware over Wi-Fi (ArduinoOTA)")
    parser.add_argument("-t", "--target", choices=["cam", "wroom", "both"], default="cam",
                        help="Target device: cam (192.168.29.10), wroom (192.168.29.20), or both (default: cam)")
    parser.add_argument("-b", "--build", action="store_true",
                        help="Build firmware with PlatformIO before OTA uploading")
    parser.add_argument("-i", "--ip", default=None, help="Override target ESP32 IP (single target only)")
    parser.add_argument("-p", "--port", type=int, default=DEFAULT_PORT, help=f"OTA Port (default: {DEFAULT_PORT})")
    parser.add_argument("-f", "--file", default=None, help="Override path to firmware.bin (single target only)")
    args = parser.parse_args()

    selected = ["cam", "wroom"] if args.target == "both" else [args.target]
    all_ok = True

    for name in selected:
        cfg = TARGETS[name]
        env_name = cfg["env"]
        ip = args.ip if (args.ip and len(selected) == 1) else cfg["ip"]
        bin_path = args.file if (args.file and len(selected) == 1) else find_firmware_bin(env_name)

        if args.build:
            if not build_firmware(env_name):
                print(f"Build failed for {env_name} ({name}).")
                all_ok = False
                continue

        print(f"\n=== OTA Uploading {name} ({env_name}) -> {ip}:{args.port} ===")
        ok = False
        for attempt in range(1, 4):
            if attempt > 1:
                print(f"\nRetrying OTA for {name} (attempt {attempt}/3)...")
                time.sleep(2)
            if upload_ota(ip, args.port, bin_path):
                ok = True
                break
        if not ok:
            all_ok = False

    sys.exit(0 if all_ok else 1)
