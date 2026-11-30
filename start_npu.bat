:; # Cross-platform polyglot launcher for Windows (cmd) and Linux/macOS (sh/bash)
:; # On Windows, lines starting with ':;' are ignored as labels; on POSIX, ':' is a no-op.
:; SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
:; export PYTHONPATH="$SCRIPT_DIR/.npu_pkgs:$SCRIPT_DIR${PYTHONPATH:+:$PYTHONPATH}"
:; export SENTINEL_OS_BACKEND="${SENTINEL_OS_BACKEND:-kali}"
:; PY_BIN=""
:; for cand in \
:;   "${RYZEN_AI_PYTHON:-}" \
:;   "$SCRIPT_DIR/.venv/bin/python" \
:;   "$SCRIPT_DIR/venv/bin/python" \
:;   "$(command -v python3 2>/dev/null || true)" \
:;   "$(command -v python 2>/dev/null || true)"; do
:;   if [ -n "$cand" ] && [ -x "$cand" ]; then
:;     PY_BIN="$cand"
:;     break
:;   fi
:; done
:; if [ -z "$PY_BIN" ]; then
:;   echo "[!] No Python interpreter found on PATH." >&2
:;   exit 1
:; fi
:; echo "[*] Launching Sentinel Server on $(uname -s) via $PY_BIN..."
:; exec "$PY_BIN" "$SCRIPT_DIR/server.py" "$@"

@echo off
setlocal
if exist "C:\Program Files\RyzenAI\1.9.0" set "RYZEN_AI_INSTALLATION_PATH=C:\Program Files\RyzenAI\1.9.0"
set "PYTHONPATH=%~dp0.npu_pkgs;%~dp0;%PYTHONPATH%"
set "SENTINEL_OS_BACKEND=windows"
set "PY_EXE=C:\Program Files\RyzenAI\ryzen-ai-1.9.0\Scripts\python.exe"
if not exist "%PY_EXE%" set "PY_EXE=%~dp0.venv\Scripts\python.exe"
if not exist "%PY_EXE%" set "PY_EXE=python"
echo [*] Launching Sentinel Server on Windows via %PY_EXE%...
"%PY_EXE%" "%~dp0server.py" %*
endlocal
