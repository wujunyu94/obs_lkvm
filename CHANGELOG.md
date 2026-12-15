# Changelog

All notable changes to **OBS LKVM** (`obs-lkvm.dll`) will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.2] - 2026-12-15

### Added
- **Unified Native Hardware HID Layer (`IHidDevice`)**:
  - **CH9329 Serial** (Mode 00 plug-and-play keyboard, absolute mouse, relative mouse, native `0x04` absolute wheel, auto-baud `9600`/`115200` detection).
  - **ESP32-S3 / Custom MCU Open Binary Protocol** over Wi-Fi UDP (`24800`, `<= 512 B` framing, subnet broadcast discovery) and USB-UART Serial (`921600`), with automatic firmware mouse capability detection (`PONG` JSON).
  - **Observe** read-only backend for pure SHM capture without hardware output.
- **3-Tier In-Process Priority Arbiter (`HidArbiter`)**:
  - Priority 1 (Human Passthrough via OBS inline main preview or standalone `obs_display` fullscreen window) > Priority 2 (Automatic Takeover lease with TTL watchdog and automatic mouse-mode restoration) > Priority 3 (Local external script gateway).
  - Global `F7` emergency stop (5 ms monitor + low-level hook instant lock & unconditional `release_all`).
- **Zero-OpenCV `LocalKVM_Frame_v1` Shared Memory Exporter**:
  - 64-byte seqlock header + dual 16 MiB `BGR24` slots, SSE2-baseline `bgra_to_bgr24` (`< 0.5 ms` @ 1080p), owner-only Win32 DACL, dual-writer `writer_pid` guard, zero GPU readback when disabled or non-primary.
- **Loopback Control Gateway (`127.0.0.1:24901`)**:
  - TCP NDJSON (`TCP_NODELAY`) + UDP JSON with `SO_EXCLUSIVEADDRUSE`, cross-protocol HTTP/`fetch()` smuggling rejection, constant-time optional token auth, privileged-op gate (`allow_unauthenticated_privileged = false` by default), macro timing/step budgets, and half-close (`SD_SEND`) pipelining support.
- **Wake-on-LAN (WOL)** with virtual/tunnel adapter filtering and built-in **Diagnostics & Bezier Mouse Test Dialog**.
- **Hardened Deterministic Release Packaging & CI**:
  - Strict x64 SSE2-only baseline (0 unguarded AVX/SSE4 instructions), PE64 `/GUARD:CF`, `/CETCOMPAT`, `/DYNAMICBASE`, `/HIGHENTROPYVA`, `/NXCOMPAT`, `/Brepro`, `/DEBUG:NONE`, `/d1trimfile`, strictly 7 OBS exports, `< 1.1 MB` single DLL.
  - Reproducible release archive builder (`scripts/build_release_package.py`), SDK provisioner (`scripts/setup_sdk.py`), and GitHub Actions CI/Release workflow.
