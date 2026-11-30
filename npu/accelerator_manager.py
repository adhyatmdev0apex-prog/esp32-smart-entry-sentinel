"""
Universal Hardware Accelerator Selector
Priority:
  1. CPU (always present as guaranteed server base)
  2. GPU (CUDA / DirectML when enabled & within duty limits)
  3. NPU (AMD XDNA/XDNA2 VitisAI, Intel OpenVINO NPU, Qualcomm QNN) — ONLY if detected
"""

import os
from .amd_xdna2 import detect_amd_ryzen_ai, get_os_backend


def _select_os_npu_ep(avail, backend):
    if backend == "kali":
        if "VitisAIExecutionProvider" in avail:
            amd_info = detect_amd_ryzen_ai()
            if amd_info.get("install_dir") and not os.environ.get("RYZEN_AI_INSTALLATION_PATH"):
                os.environ["RYZEN_AI_INSTALLATION_PATH"] = amd_info["install_dir"]
            return "VitisAIExecutionProvider", "AMD XDNA NPU (Kali DRM Accel)"
        if "OpenVINOExecutionProvider" in avail:
            return ("OpenVINOExecutionProvider", {"device_type": "NPU"}), "OpenVINO NPU (Kali Linux)"
        if "QNNExecutionProvider" in avail:
            return "QNNExecutionProvider", "Qualcomm NPU (QNN)"
        return None, None
    # Windows API order
    if "VitisAIExecutionProvider" in avail:
        amd_info = detect_amd_ryzen_ai()
        if amd_info.get("install_dir") and not os.environ.get("RYZEN_AI_INSTALLATION_PATH"):
            os.environ["RYZEN_AI_INSTALLATION_PATH"] = amd_info["install_dir"]
        return "VitisAIExecutionProvider", "AMD XDNA/XDNA2 NPU (VitisAI)"
    if "QNNExecutionProvider" in avail:
        return "QNNExecutionProvider", "Qualcomm NPU (QNN)"
    if "OpenVINOExecutionProvider" in avail:
        return ("OpenVINOExecutionProvider", {"device_type": "NPU"}), "Intel NPU (OpenVINO)"
    return None, None


def _select_os_gpu_ep(avail, backend):
    if backend == "kali":
        # Dedicated Linux GPU APIs (never Windows DirectML)
        if "ROCMExecutionProvider" in avail:
            return "ROCMExecutionProvider", "AMD ROCm GPU (Kali Linux)"
        if "MIGraphXExecutionProvider" in avail:
            return "MIGraphXExecutionProvider", "AMD MIGraphX GPU (Kali Linux)"
        if "CUDAExecutionProvider" in avail:
            return "CUDAExecutionProvider", "NVIDIA CUDA GPU (Kali Linux)"
        if "OpenVINOExecutionProvider" in avail:
            return ("OpenVINOExecutionProvider", {"device_type": "GPU"}), "OpenVINO GPU (Kali Linux)"
        return None, None
    # Windows GPU APIs
    if "CUDAExecutionProvider" in avail:
        return "CUDAExecutionProvider", "NVIDIA GPU (CUDA)"
    if "DmlExecutionProvider" in avail:
        return "DmlExecutionProvider", "GPU (DirectML)"
    return None, None


def get_execution_providers(available_providers, use_gpu=True, use_npu=True, npu_only=None, mode=None):
    """Build ordered ONNX Runtime ExecutionProvider list with CPU as guaranteed base (unless npu_only=True).
    mode: 'npu' | 'gpu' | 'hybrid_90_10' | None (auto)
    """
    if mode is None:
        mode = os.environ.get("SENTINEL_EXEC_PROFILE", "").strip() or None
    if npu_only is None:
        npu_only = os.environ.get("SENTINEL_NPU_ONLY", "0").strip().lower() in ("1", "true", "yes")
    if mode == "gpu":
        use_npu = False
        use_gpu = True
        npu_only = False
    elif mode == "cpu_gpu_50_50":
        use_npu = False
        use_gpu = True
        npu_only = False
    elif mode == "npu":
        use_npu = True
        use_gpu = False
    elif mode == "hybrid_90_10":
        # Never mix VitisAI and Dml in the same session (prevents 50/50 subgraph fallback to GPU).
        # Caller routes continuous heavy detection (~90%) to NPU+CPU and occasional face/secondary (~10%) to GPU.
        use_npu = True
        use_gpu = False
    avail = list(available_providers or [])
    backend = get_os_backend()
    providers = []
    active_target = "CPU"

    if use_npu or npu_only:
        npu_ep, npu_label = _select_os_npu_ep(avail, backend)
        if npu_ep is not None:
            providers.append(npu_ep)
            active_target = npu_label

    if npu_only:
        if not providers:
            print("[NPU_ONLY] ERROR: No NPU ExecutionProvider available! Available:", avail)
            return [], "NPU_UNAVAILABLE"
        print(f"[NPU_ONLY] Strict NPU-only providers active ({backend}): {providers} ({active_target})")
        return providers, active_target

    if use_gpu and not (use_npu and "VitisAIExecutionProvider" in avail):
        gpu_ep, gpu_label = _select_os_gpu_ep(avail, backend)
        if gpu_ep is not None:
            providers.append(gpu_ep)
            if active_target == "CPU":
                active_target = gpu_label

    providers.append("CPUExecutionProvider")
    return providers, active_target


def get_providers_for_profile(available_providers, profile):
    """Return (obj_providers, face_providers, label) for explicit testing/runtime profiles."""
    avail = list(available_providers or [])
    backend = get_os_backend()
    npu_ep, _ = _select_os_npu_ep(avail, backend)
    has_npu = npu_ep is not None
    gpu_ep, _ = _select_os_gpu_ep(avail, backend)

    if profile == "only_cpu":
        return ["CPUExecutionProvider"], ["CPUExecutionProvider"], "Only CPU"
    if profile == "only_gpu":
        if not gpu_ep:
            return [], [], "GPU Unavailable"
        gpu_name = gpu_ep[0] if isinstance(gpu_ep, tuple) else gpu_ep
        return [gpu_ep], [gpu_ep], f"Only GPU ({gpu_name})"
    if profile == "only_npu":
        if not has_npu:
            return [], [], "NPU Unavailable"
        npu_name = npu_ep[0] if isinstance(npu_ep, tuple) else npu_ep
        return [npu_ep], [npu_ep], f"Only NPU (Strict {npu_name.replace('ExecutionProvider', '')})"
    if profile == "npu_cpu":
        p = ([npu_ep] if has_npu else []) + ["CPUExecutionProvider"]
        return p, list(p), "NPU + CPU"
    if profile == "npu_gpu":
        p = ([npu_ep] if has_npu else []) + ([gpu_ep] if gpu_ep else [])
        return p or ["CPUExecutionProvider"], p or ["CPUExecutionProvider"], "NPU + GPU"
    if profile == "hybrid_90_10":
        obj_p = ([npu_ep] if has_npu else []) + ["CPUExecutionProvider"]
        face_p = ([gpu_ep] if gpu_ep else []) + ["CPUExecutionProvider"]
        return obj_p, face_p, "Hybrid 90:10 (NPU Obj + GPU Face)"
    if profile == "cpu_gpu_50_50":
        obj_p = ([gpu_ep] if gpu_ep else []) + ["CPUExecutionProvider"]
        return obj_p, ["CPUExecutionProvider"], "Hybrid 50:50 (CPU + GPU)"
    # 'all'
    p = ([npu_ep] if has_npu else []) + ([gpu_ep] if gpu_ep else []) + ["CPUExecutionProvider"]
    return p, list(p), "All (NPU + GPU + CPU)"


def get_accelerator_summary(available_providers):
    """Return human-readable accelerator status for diagnostics & UI."""
    backend = get_os_backend()
    providers, active_target = get_execution_providers(available_providers)
    return {
        "os_backend": backend,
        "active_target": active_target,
        "available_providers": list(available_providers or []),
        "configured_providers": [p[0] if isinstance(p, tuple) else p for p in providers],
        "amd_ryzen_ai": detect_amd_ryzen_ai(),
    }
