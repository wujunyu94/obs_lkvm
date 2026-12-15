#!/usr/bin/env python3
"""Build reproducible, audit-gated GitHub Release packages for OBS LKVM (Windows x64).

Outputs under `dist/`:
  1. `obs-lkvm-<ver>-windows-x64.zip`
       Standard end-user & GitHub Release archive with canonical OBS plugin layout
       (`obs-lkvm/bin/64bit/obs-lkvm.dll`), one-click UAC-aware install/uninstall scripts,
       protocol docs, MIT license, third-party notices, security policy, and `SHA256SUMS.txt`.
  2. `obs-lkvm-<ver>-obs-portable-overlay-x64.zip`
       Drop-in overlay archive for OBS Studio Portable (`obs-plugins/64bit/obs-lkvm.dll`).
  3. `SHA256SUMS.txt`
       Top-level GitHub Release checksums (`sha256sum -c` compatible).
  4. `RELEASE_NOTES.md`
       Ready-to-publish GitHub Release body with verified metrics and checksum table.

Pure Python 3 standard library. Produces bit-for-bit reproducible ZIP archives.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD_DIR = ROOT / "build" / "Release"
DEFAULT_DIST_DIR = ROOT / "dist"
FIXED_ZIP_DATE_TIME = (2026, 1, 1, 0, 0, 0)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def detect_cmake_version() -> str:
    cmake_txt = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\s*\(\s*obs_lkvm\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", cmake_txt)
    if not m:
        raise RuntimeError("Could not parse project(obs_lkvm VERSION X.Y.Z) from CMakeLists.txt")
    return f"v{m.group(1)}"


def resolve_built_dll(build_dir: Path) -> Path:
    cfg_hint = build_dir.name
    candidates = [
        build_dir / "obs_plugin" / "obs-lkvm.dll",
        build_dir / "obs_plugin" / cfg_hint / "obs-lkvm.dll",
        build_dir / "obs_plugin" / "Release" / "obs-lkvm.dll",
    ]
    for p in candidates:
        if p.is_file():
            return p
    raise FileNotFoundError(f"Missing obs-lkvm.dll under {build_dir}. Run scripts/build.ps1 -Config Release first.")


def resolve_unit_test_exe(build_dir: Path) -> Path | None:
    cfg_hint = build_dir.name
    candidates = [
        build_dir / "tests" / "test_lkvm_core.exe",
        build_dir / "tests" / cfg_hint / "test_lkvm_core.exe",
        build_dir / "tests" / "Release" / "test_lkvm_core.exe",
    ]
    for p in candidates:
        if p.is_file():
            return p
    return None


def verify_fresh_release_build(build_dir: Path, dll_path: Path) -> None:
    cache_path = build_dir / "CMakeCache.txt"
    if cache_path.is_file():
        cache_txt = cache_path.read_text(encoding="utf-8", errors="ignore")
        m = re.search(r"^CMAKE_BUILD_TYPE:STRING=(.*)$", cache_txt, re.MULTILINE)
        if m and m.group(1).strip() and m.group(1).strip().lower() != "release":
            raise RuntimeError(
                f"Refusing to package non-Release build (CMAKE_BUILD_TYPE={m.group(1).strip()})."
            )

    dll_mtime = dll_path.stat().st_mtime
    watched_files = [
        ROOT / "CMakeLists.txt",
        ROOT / "core" / "CMakeLists.txt",
        ROOT / "obs_plugin" / "CMakeLists.txt",
        ROOT / "obs_plugin" / "obs-lkvm.def",
    ]
    for wf in watched_files:
        if wf.is_file() and wf.stat().st_mtime > dll_mtime + 1.0:
            raise RuntimeError(
                f"obs-lkvm.dll is older than {wf.relative_to(ROOT)}; rebuild Release before packaging."
            )

    src_exts = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}
    for sub in ("core", "obs_plugin"):
        sub_dir = ROOT / sub
        if not sub_dir.is_dir():
            continue
        for fp in sub_dir.rglob("*"):
            if fp.is_file() and fp.suffix.lower() in src_exts and fp.stat().st_mtime > dll_mtime + 1.0:
                raise RuntimeError(
                    f"obs-lkvm.dll is older than modified source {fp.relative_to(ROOT)}; rebuild Release before packaging."
                )


def run_step(cmd: list[str], label: str) -> None:
    print(f"=== [{label}] {' '.join(cmd)} ===", flush=True)
    res = subprocess.run(cmd, cwd=str(ROOT), check=False)
    if res.returncode != 0:
        raise RuntimeError(f"Gate '{label}' failed with exit code {res.returncode}")


def make_install_bat() -> str:
    # Strictly 7-bit ASCII, NO BOM, CRLF (immune to cmd.exe CP65001 encoding bugs)
    return (
        "@echo off\r\n"
        "setlocal\r\n"
        "set \"SCRIPT=%~dp0scripts\\install.ps1\"\r\n"
        "if not exist \"%SCRIPT%\" (\r\n"
        "    echo [ERROR] Missing scripts\\install.ps1. Please extract the full ZIP archive first.\r\n"
        "    pause\r\n"
        "    exit /b 1\r\n"
        ")\r\n"
        "net session >nul 2>&1\r\n"
        "if %errorlevel% neq 0 (\r\n"
        "    echo Requesting Administrator privileges to install OBS LKVM into C:\\ProgramData\\obs-studio\\plugins ...\r\n"
        "    powershell -NoProfile -ExecutionPolicy Bypass -Command "
        "\"$p = $env:SCRIPT; $proc = Start-Process -FilePath 'powershell.exe' -Verb RunAs -Wait -PassThru "
        "-ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-File',('\"' + $p + '\"'),'-PauseOnExit'); "
        "exit $proc.ExitCode\"\r\n"
        "    exit /b %errorlevel%\r\n"
        ")\r\n"
        "powershell -NoProfile -ExecutionPolicy Bypass -File \"%SCRIPT%\" -PauseOnExit\r\n"
        "exit /b %errorlevel%\r\n"
    )


def make_uninstall_bat() -> str:
    # Strictly 7-bit ASCII, NO BOM, CRLF
    return (
        "@echo off\r\n"
        "setlocal\r\n"
        "set \"SCRIPT=%~dp0scripts\\uninstall.ps1\"\r\n"
        "if not exist \"%SCRIPT%\" (\r\n"
        "    echo [ERROR] Missing scripts\\uninstall.ps1. Please extract the full ZIP archive first.\r\n"
        "    pause\r\n"
        "    exit /b 1\r\n"
        ")\r\n"
        "net session >nul 2>&1\r\n"
        "if %errorlevel% neq 0 (\r\n"
        "    echo Requesting Administrator privileges to uninstall OBS LKVM from C:\\ProgramData\\obs-studio\\plugins ...\r\n"
        "    powershell -NoProfile -ExecutionPolicy Bypass -Command "
        "\"$p = $env:SCRIPT; $proc = Start-Process -FilePath 'powershell.exe' -Verb RunAs -Wait -PassThru "
        "-ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-File',('\"' + $p + '\"'),'-PauseOnExit'); "
        "exit $proc.ExitCode\"\r\n"
        "    exit /b %errorlevel%\r\n"
        ")\r\n"
        "powershell -NoProfile -ExecutionPolicy Bypass -File \"%SCRIPT%\" -PauseOnExit\r\n"
        "exit /b %errorlevel%\r\n"
    )


def make_install_ps1(version: str, dll_sha256: str) -> str:
    return f"""param(
    [string]$PluginsRoot = (Join-Path $env:ProgramData "obs-studio\\plugins"),
    [switch]$PauseOnExit
)

$ErrorActionPreference = "Stop"
$ExitCode = 0

try {{
    $PkgRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
    $SrcDll = Join-Path $PkgRoot "obs-lkvm\\bin\\64bit\\obs-lkvm.dll"
    $DstDir = Join-Path $PluginsRoot "obs-lkvm\\bin\\64bit"
    $DstDll = Join-Path $DstDir "obs-lkvm.dll"
    $ExpectedSha256 = "{dll_sha256.upper()}"

    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host "  OBS LKVM {version} - OBS Studio 33+ x64 Plugin Installer" -ForegroundColor Cyan
    Write-Host "============================================================" -ForegroundColor Cyan

    if (-not (Test-Path $SrcDll)) {{
        throw "Source binary not found: $SrcDll. Please extract the entire ZIP archive before running."
    }}

    $obsProc = Get-Process -Name "obs64" -ErrorAction SilentlyContinue
    if ($obsProc) {{
        $pids = ($obsProc | ForEach-Object {{ $_.Id }}) -join ", "
        Write-Warning "OBS Studio (obs64.exe, PID: $pids) is currently running."
        Write-Warning "Please close OBS Studio first and re-run Install-OBS-LKVM.bat."
        $ExitCode = 2
    }} else {{
        $srcHash = (Get-FileHash -Path $SrcDll -Algorithm SHA256).Hash.ToUpperInvariant()
        if ($srcHash -ne $ExpectedSha256) {{
            throw "Integrity check failed! Package obs-lkvm.dll SHA256 ($srcHash) != expected ($ExpectedSha256)."
        }}

        New-Item -ItemType Directory -Force -Path $DstDir | Out-Null
        Copy-Item -Path $SrcDll -Destination $DstDll -Force

        $dstHash = (Get-FileHash -Path $DstDll -Algorithm SHA256).Hash.ToUpperInvariant()
        if ($dstHash -ne $ExpectedSha256) {{
            throw "Post-copy SHA256 verification failed ($dstHash != $ExpectedSha256)."
        }}

        Write-Host ""
        Write-Host "[OK] Installed OBS LKVM {version} successfully!" -ForegroundColor Green
        Write-Host "     Target : $DstDll"
        Write-Host "     SHA256 : $dstHash"
        Write-Host ""
        Write-Host "Next steps:" -ForegroundColor Yellow
        Write-Host "  1. Launch OBS Studio 33+ (x64)."
        Write-Host "  2. Open menu: Docks -> OBS LKVM (停靠窗口 -> OBS LKVM)."
        Write-Host "  3. Attach 'OBS LKVM (SHM & KVM)' filter to your capture source (keep at top of filter list)."
    }}
}} catch {{
    Write-Host "[ERROR] $($_.Exception.Message)" -ForegroundColor Red
    $ExitCode = 1
}}

if ($PauseOnExit) {{
    Write-Host ""
    Read-Host "Press Enter to exit" | Out-Null
}}
exit $ExitCode
"""


def make_uninstall_ps1(version: str) -> str:
    return f"""param(
    [string]$PluginsRoot = (Join-Path $env:ProgramData "obs-studio\\plugins"),
    [switch]$RemoveConfig,
    [switch]$PauseOnExit
)

$ErrorActionPreference = "Stop"
$ExitCode = 0

try {{
    $PluginRoot = Join-Path $PluginsRoot "obs-lkvm"
    $ConfigRoot = Join-Path $env:LOCALAPPDATA "ObsLkvm"

    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host "  OBS LKVM {version} - Plugin Uninstaller" -ForegroundColor Cyan
    Write-Host "============================================================" -ForegroundColor Cyan

    $obsProc = Get-Process -Name "obs64" -ErrorAction SilentlyContinue
    if ($obsProc) {{
        $pids = ($obsProc | ForEach-Object {{ $_.Id }}) -join ", "
        Write-Warning "OBS Studio (obs64.exe, PID: $pids) is currently running."
        Write-Warning "Please close OBS Studio first and re-run Uninstall-OBS-LKVM.bat."
        $ExitCode = 2
    }} else {{
        if (Test-Path $PluginRoot) {{
            Remove-Item -Path $PluginRoot -Recurse -Force
            Write-Host "[OK] Removed plugin directory: $PluginRoot" -ForegroundColor Green
        }} else {{
            Write-Host "[INFO] Plugin directory not found (already uninstalled): $PluginRoot" -ForegroundColor Yellow
        }}

        if ($RemoveConfig -and (Test-Path $ConfigRoot)) {{
            Remove-Item -Path $ConfigRoot -Recurse -Force
            Write-Host "[OK] Removed local config directory: $ConfigRoot" -ForegroundColor Green
        }} elseif (Test-Path $ConfigRoot) {{
            Write-Host "[INFO] Preserved user config at $ConfigRoot (pass -RemoveConfig to delete)."
        }}
    }}
}} catch {{
    Write-Host "[ERROR] $($_.Exception.Message)" -ForegroundColor Red
    $ExitCode = 1
}}

if ($PauseOnExit) {{
    Write-Host ""
    Read-Host "Press Enter to exit" | Out-Null
}}
exit $ExitCode
"""


def write_deterministic_zip(src_root: Path, zip_path: Path, top_prefix: str = "") -> None:
    """Create a reproducible ZIP archive with sorted entries, fixed timestamp, and normalized attributes."""
    files = sorted((p for p in src_root.rglob("*") if p.is_file()), key=lambda p: p.relative_to(src_root).as_posix())
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for fp in files:
            rel = fp.relative_to(src_root).as_posix()
            arcname = f"{top_prefix}/{rel}" if top_prefix else rel
            zi = zipfile.ZipInfo(filename=arcname, date_time=FIXED_ZIP_DATE_TIME)
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.create_system = 3  # Unix permissions normalized for reproducible headers
            zi.external_attr = 0o100644 << 16
            zf.writestr(zi, fp.read_bytes(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)


def verify_no_host_path_leaks(staging_dir: Path, extra_paths: list[str]) -> None:
    forbidden = [b"c:\\users\\", b"c:/users/", b"d:\\users\\", b"e:\\users\\"]
    for ep in extra_paths:
        if not ep:
            continue
        norm = os.path.normpath(ep)
        for v in (norm, norm.replace("\\", "/")):
            b = v.encode("ascii", "ignore").lower()
            if len(b) >= 6 and b not in forbidden:
                forbidden.append(b)
    for fp in sorted(staging_dir.rglob("*")):
        if not fp.is_file():
            continue
        raw = fp.read_bytes().lower()
        for pat in forbidden:
            if pat in raw:
                raise RuntimeError(
                    f"Host path leak detected in staged file {fp.relative_to(staging_dir)}: {pat.decode('ascii', 'ignore')}"
                )


def make_release_notes(
    version: str,
    dll_size: int,
    dll_sha: str,
    main_zip_name: str,
    main_zip_size: int,
    main_zip_sha: str,
    overlay_zip_name: str,
    overlay_zip_size: int,
    overlay_zip_sha: str,
) -> str:
    return f"""# OBS LKVM {version} (Windows x64 · OBS Studio 33+)

轻量级开源 **OBS Studio 33+ 原生 Local KVM 插件**（CH9329 / ESP32-S3 硬件 HID、进程内三级仲裁、`LocalKVM_Frame_v1` 零 OpenCV 共享内存导出、`127.0.0.1:24901` 本地控制网关、OBS 预览直通与独立 `obs_display` KVM 窗口、Wake-on-LAN）。

## Release Assets & SHA-256 Checksums

| File | Size | SHA-256 | Purpose |
|---|---:|---|---|
| `{main_zip_name}` | `{main_zip_size / 1024:.1f} KiB` | `{main_zip_sha}` | 标准安装包（含一键安装/卸载脚本、协议文档、许可证与校验清单） |
| `{overlay_zip_name}` | `{overlay_zip_size / 1024:.1f} KiB` | `{overlay_zip_sha}` | OBS Portable 绿色覆盖包（直接解压到 OBS Portable 根目录） |
| `obs-lkvm.dll` (inside archives) | `{dll_size:,} B` (`{dll_size / 1024:.1f} KiB`) | `{dll_sha}` | 独立插件二进制 |

完整校验文件见同版发布的 `SHA256SUMS.txt`：
```powershell
Get-FileHash .\\{main_zip_name} -Algorithm SHA256
```

## Binary Security & Compatibility Highlights

- **Zero Heavy Dependencies**: Links only OBS Studio (`obs.dll`, `obs-frontend-api.dll`), OBS-bundled Qt6, and standard Windows system DLLs — **0 OpenCV / 0 DirectML / 0 ONNX Runtime**.
- **Legacy CPU Friendly**: Strict x64 **SSE2-only** baseline (`0` unguarded AVX/AVX2/SSE4 instructions across all 15 production object files).
- **PE64 Hardened & Reproducible**: `DllCharacteristics = 0x4160` (`HIGHENTROPYVA | DYNAMICBASE | NXCOMPAT | GUARD_CF`), `/CETCOMPAT`, `/Brepro`, `/DEBUG:NONE` (stripped PDB), `/d1trimfile` (0 local path leaks), strictly 7 OBS module exports.
- **Security-First Defaults**: Loopback-only `127.0.0.1:24901` gateway with `SO_EXCLUSIVEADDRUSE`, HTTP/`fetch()` smuggling rejection, privileged-op authentication gate, owner-only SHM DACL, and global `F7` emergency stop.

## Quick Install

1. Close **OBS Studio** (`obs64.exe`).
2. Extract `{main_zip_name}` and run `Install-OBS-LKVM.bat` (installs to `C:\\ProgramData\\obs-studio\\plugins\\obs-lkvm\\bin\\64bit\\obs-lkvm.dll` with automatic SHA-256 verification).
   - For **OBS Portable**, extract `{overlay_zip_name}` directly into your OBS Portable folder instead.
3. Launch OBS Studio 33+ and open **Docks → OBS LKVM**.

## Documentation & Licenses

- Open MCU HID Protocol: `docs/ESP32_HID_PROTOCOL.md`
- Changelog: `CHANGELOG.md`
- Security Policy: `SECURITY.md`
- License: [MIT](LICENSE) (see `THIRD_PARTY_NOTICES.md` for upstream attributions)
"""


def main() -> int:
    parser = argparse.ArgumentParser(description="Build reproducible GitHub Release packages for OBS LKVM.")
    parser.add_argument("--build-dir", default=str(DEFAULT_BUILD_DIR), help="CMake Release build directory")
    parser.add_argument("--dist-dir", default=str(DEFAULT_DIST_DIR), help="Output release directory (default: dist/)")
    parser.add_argument("--third-party-dir", default=os.environ.get("OBS_LKVM_THIRD_PARTY_DIR", ""),
                        help="Optional SDK root forwarded to audit_obs_lkvm_dll.py")
    parser.add_argument("--version", default="", help="Override release version tag (e.g. v1.0.2)")
    parser.add_argument("--allow-version-mismatch", action="store_true",
                        help="Allow --version to differ from CMakeLists.txt VERSION")
    parser.add_argument("--skip-tests", action="store_true",
                        help="Skip running test_lkvm_core.exe (PE64/SSE2 audit still runs)")
    parser.add_argument("--with-interop", action="store_true",
                        help="Also run cross-process verify_obs_lkvm_interop.py gate before packaging")
    args = parser.parse_args()

    cmake_ver = detect_cmake_version()
    if args.version:
        version = args.version if args.version.startswith("v") else f"v{args.version}"
        if not re.fullmatch(r"v[0-9A-Za-z._-]+", version):
            raise ValueError(f"Invalid version tag: {version}")
        if not args.allow_version_mismatch and version != cmake_ver:
            raise RuntimeError(
                f"--version ({version}) does not match CMakeLists.txt ({cmake_ver}). "
                "Update CMakeLists.txt VERSION or pass --allow-version-mismatch."
            )
    else:
        version = cmake_ver

    build_dir = Path(args.build_dir).resolve()
    dist_dir = Path(args.dist_dir).resolve()
    dll_path = resolve_built_dll(build_dir)

    # 1. Pre-packaging freshness & quality gates
    verify_fresh_release_build(build_dir, dll_path)

    if not args.skip_tests:
        test_exe = resolve_unit_test_exe(build_dir)
        if not test_exe:
            raise FileNotFoundError(f"Missing test_lkvm_core.exe under {build_dir}/tests")
        run_step([str(test_exe)], "unit-tests")

    audit_cmd = [sys.executable, "-B", str(ROOT / "scripts" / "audit_obs_lkvm_dll.py"), "--build-dir", str(build_dir)]
    if args.third_party_dir:
        audit_cmd.extend(["--third-party-dir", args.third_party_dir])
    run_step(audit_cmd, "dll-audit")

    if args.with_interop:
        run_step(
            [sys.executable, "-B", str(ROOT / "scripts" / "verify_obs_lkvm_interop.py"), "--build-dir", str(build_dir)],
            "interop-e2e",
        )

    dll_sha = sha256_file(dll_path)
    dll_size = dll_path.stat().st_size

    # 2. Stage standard release directory
    pkg_base = f"obs-lkvm-{version}-windows-x64"
    overlay_base = f"obs-lkvm-{version}-obs-portable-overlay-x64"
    main_stage = dist_dir / pkg_base
    overlay_stage = dist_dir / f"._{overlay_base}_staging"
    main_zip = dist_dir / f"{pkg_base}.zip"
    overlay_zip = dist_dir / f"{overlay_base}.zip"

    dist_dir.mkdir(parents=True, exist_ok=True)
    for p in (main_stage, overlay_stage):
        if p.exists():
            shutil.rmtree(p)
    for p in (main_zip, overlay_zip):
        if p.exists():
            p.unlink()

    main_stage.mkdir(parents=True, exist_ok=True)
    overlay_stage.mkdir(parents=True, exist_ok=True)

    # Copy binary
    dst_main_dll = main_stage / "obs-lkvm" / "bin" / "64bit" / "obs-lkvm.dll"
    dst_main_dll.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(dll_path, dst_main_dll)

    # Copy open-source documentation & protocol specs
    doc_files = [
        (ROOT / "README.md", main_stage / "README.md"),
        (ROOT / "LICENSE", main_stage / "LICENSE"),
        (ROOT / "CHANGELOG.md", main_stage / "CHANGELOG.md"),
        (ROOT / "THIRD_PARTY_NOTICES.md", main_stage / "THIRD_PARTY_NOTICES.md"),
        (ROOT / "SECURITY.md", main_stage / "SECURITY.md"),
        (ROOT / "docs" / "ESP32_HID_PROTOCOL.md", main_stage / "docs" / "ESP32_HID_PROTOCOL.md"),
    ]
    for src, dst in doc_files:
        if not src.is_file():
            raise FileNotFoundError(f"Required open-source release document missing: {src}")
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)

    # Generate clean installer/uninstaller scripts
    scripts_dir = main_stage / "scripts"
    scripts_dir.mkdir(parents=True, exist_ok=True)
    (main_stage / "Install-OBS-LKVM.bat").write_bytes(make_install_bat().encode("ascii"))
    (main_stage / "Uninstall-OBS-LKVM.bat").write_bytes(make_uninstall_bat().encode("ascii"))
    (scripts_dir / "install.ps1").write_bytes(
        b"\xef\xbb\xbf" + make_install_ps1(version, dll_sha).replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8")
    )
    (scripts_dir / "uninstall.ps1").write_bytes(
        b"\xef\xbb\xbf" + make_uninstall_ps1(version).replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8")
    )

    # Verify zero host path leaks in staged files
    verify_no_host_path_leaks(main_stage, [str(ROOT), str(build_dir), args.third_party_dir])

    # Generate inner SHA256SUMS.txt
    inner_lines = []
    for fp in sorted((p for p in main_stage.rglob("*") if p.is_file()), key=lambda p: p.relative_to(main_stage).as_posix()):
        rel = fp.relative_to(main_stage).as_posix()
        inner_lines.append(f"{sha256_file(fp)}  {rel}")
    (main_stage / "SHA256SUMS.txt").write_text("\n".join(inner_lines) + "\n", encoding="utf-8", newline="\n")

    # 3. Stage OBS Portable drop-in overlay
    dst_ov_dll = overlay_stage / "obs-plugins" / "64bit" / "obs-lkvm.dll"
    dst_ov_dll.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(dll_path, dst_ov_dll)
    ov_data = overlay_stage / "data" / "obs-plugins" / "obs-lkvm"
    ov_data.mkdir(parents=True, exist_ok=True)
    for fn in ("LICENSE", "THIRD_PARTY_NOTICES.md", "README.md"):
        shutil.copy2(ROOT / fn, ov_data / fn)
    shutil.copy2(ROOT / "docs" / "ESP32_HID_PROTOCOL.md", ov_data / "ESP32_HID_PROTOCOL.md")
    ov_lines = []
    for fp in sorted((p for p in overlay_stage.rglob("*") if p.is_file()), key=lambda p: p.relative_to(overlay_stage).as_posix()):
        rel = fp.relative_to(overlay_stage).as_posix()
        ov_lines.append(f"{sha256_file(fp)}  {rel}")
    (ov_data / "SHA256SUMS.txt").write_text("\n".join(ov_lines) + "\n", encoding="utf-8", newline="\n")

    # 4. Write deterministic reproducible ZIPs
    write_deterministic_zip(main_stage, main_zip, top_prefix=pkg_base)
    write_deterministic_zip(overlay_stage, overlay_zip, top_prefix="")
    shutil.rmtree(overlay_stage)

    main_zip_sha = sha256_file(main_zip)
    overlay_zip_sha = sha256_file(overlay_zip)

    # 5. Write top-level GitHub Release SHA256SUMS.txt & RELEASE_NOTES.md
    top_sums = [
        f"{main_zip_sha}  {main_zip.name}",
        f"{overlay_zip_sha}  {overlay_zip.name}",
        f"{dll_sha}  obs-lkvm.dll",
    ]
    (dist_dir / "SHA256SUMS.txt").write_text("\n".join(top_sums) + "\n", encoding="utf-8", newline="\n")

    notes = make_release_notes(
        version=version,
        dll_size=dll_size,
        dll_sha=dll_sha,
        main_zip_name=main_zip.name,
        main_zip_size=main_zip.stat().st_size,
        main_zip_sha=main_zip_sha,
        overlay_zip_name=overlay_zip.name,
        overlay_zip_size=overlay_zip.stat().st_size,
        overlay_zip_sha=overlay_zip_sha,
    )
    (dist_dir / "RELEASE_NOTES.md").write_text(notes, encoding="utf-8", newline="\n")

    print("\n=== OBS LKVM GitHub Release Packaging SUCCEEDED ===", flush=True)
    print(f"Version       : {version}")
    print(f"Main ZIP      : {main_zip} ({main_zip.stat().st_size / 1024:.1f} KiB) SHA256={main_zip_sha}")
    print(f"Portable ZIP  : {overlay_zip} ({overlay_zip.stat().st_size / 1024:.1f} KiB) SHA256={overlay_zip_sha}")
    print(f"obs-lkvm.dll  : {dll_size:,} bytes SHA256={dll_sha}")
    print(f"Checksums     : {dist_dir / 'SHA256SUMS.txt'}")
    print(f"Release Notes : {dist_dir / 'RELEASE_NOTES.md'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
