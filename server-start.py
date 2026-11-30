#!/usr/bin/env python3
"""
Cross-platform Sentinel Server launcher (CPU + GPU 50:50 balanced mode).
Works on Windows, Linux, and macOS without requiring Ryzen AI / NPU drivers.
"""

import os
import platform
import subprocess
import sys


def main():
    base_dir = os.path.dirname(os.path.abspath(__file__))
    os.chdir(base_dir)

    os.environ["SENTINEL_EXEC_PROFILE"] = "cpu_gpu_50_50"
    os.environ["SENTINEL_NPU_ONLY"] = "0"
    if not os.environ.get("SENTINEL_OS_BACKEND"):
        os.environ["SENTINEL_OS_BACKEND"] = "windows" if os.name == "nt" else "kali"

    npu_pkgs = os.path.join(base_dir, ".npu_pkgs")
    py_path_parts = [base_dir]
    if os.path.isdir(npu_pkgs):
        py_path_parts.insert(0, npu_pkgs)
    existing_pp = os.environ.get("PYTHONPATH", "")
    if existing_pp:
        py_path_parts.append(existing_pp)
    os.environ["PYTHONPATH"] = os.pathsep.join(py_path_parts)

    print(
        f"[*] Launching Sentinel Server in Hybrid 50:50 (CPU + GPU) mode "
        f"on {platform.system()} ({platform.machine()})..."
    )
    server_script = os.path.join(base_dir, "server.py")
    raise SystemExit(subprocess.call([sys.executable, server_script, *sys.argv[1:]]))


if __name__ == "__main__":
    main()
