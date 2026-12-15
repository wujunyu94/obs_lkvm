#!/usr/bin/env python3
"""Provision the 3 public open-source build dependencies for OBS LKVM (Windows x64):

1. OBS Studio 33.0.3 headers (`libobs/`, `frontend/api/`, `obsconfig.h`) and x64 import libs
   (`obs.lib`, `obs-frontend-api.lib`) generated from official OBS Studio DLLs.
2. OBS official Qt6 x64 SDK (`obsproject/obs-deps`).
3. `nlohmann/json.hpp` single-header library (MIT).

Pure Python 3 standard library — safe for both local contributors and GitHub Actions CI.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUT_DIR = ROOT / "third_party"

OBS_VERSION = "33.0.3"
OBS_SOURCES_URL = f"https://github.com/obsproject/obs-studio/releases/download/{OBS_VERSION}/OBS-Studio-{OBS_VERSION}-Sources.tar.gz"
OBS_WIN_ZIP_URL = f"https://github.com/obsproject/obs-studio/releases/download/{OBS_VERSION}/OBS-Studio-{OBS_VERSION}-Windows-x64.zip"
QT6_DEPS_TAG = "2026-10-23"
QT6_DEPS_URL = f"https://github.com/obsproject/obs-deps/releases/download/{QT6_DEPS_TAG}/windows-deps-qt6-{QT6_DEPS_TAG}-x64.zip"
NLOHMANN_VER = "3.12.0"
NLOHMANN_URL = f"https://github.com/nlohmann/json/releases/download/v{NLOHMANN_VER}/json.hpp"


def _version_sort_key(name: str) -> tuple[int, ...]:
    nums = [int(x) for x in re.findall(r"\d+", name)]
    return tuple(nums) if nums else (0,)


def find_msvc_bin(explicit_dir: str | None = None) -> Path:
    if explicit_dir:
        p = Path(explicit_dir)
        if (p / "dumpbin.exe").is_file() and (p / "lib.exe").is_file():
            return p
    dumpbin = shutil.which("dumpbin.exe") or shutil.which("dumpbin")
    lib_exe = shutil.which("lib.exe") or shutil.which("lib")
    if dumpbin and lib_exe:
        return Path(dumpbin).resolve().parent

    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / (
        r"Microsoft Visual Studio\Installer\vswhere.exe"
    )
    if vswhere.is_file():
        out = subprocess.run(
            [
                str(vswhere),
                "-latest",
                "-products",
                "*",
                "-requires",
                "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-property",
                "installationPath",
            ],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip()
        if out:
            vc_root = Path(out) / "VC" / "Tools" / "MSVC"
            if vc_root.is_dir():
                vers = sorted(os.listdir(vc_root), key=_version_sort_key)
                if vers:
                    cand = vc_root / vers[-1] / "bin" / "Hostx64" / "x64"
                    if (cand / "dumpbin.exe").is_file() and (cand / "lib.exe").is_file():
                        return cand

    raise FileNotFoundError(
        "MSVC dumpbin.exe/lib.exe not found. Run from a Visual Studio Developer Prompt or pass --msvc-bin-dir."
    )


def download_file(url: str, dest: Path) -> Path:
    if dest.is_file() and dest.stat().st_size > 0:
        print(f"[cache] {dest.name}", flush=True)
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".part")
    print(f"[download] {url}", flush=True)
    curl = shutil.which("curl.exe") or shutil.which("curl")
    if curl:
        res = subprocess.run(
            [
                curl,
                "-fL",
                "--retry",
                "3",
                "--retry-delay",
                "2",
                "--connect-timeout",
                "20",
                "-o",
                str(tmp),
                url,
            ],
            check=False,
        )
        if res.returncode == 0 and tmp.is_file() and tmp.stat().st_size > 0:
            os.replace(tmp, dest)
            return dest
        tmp.unlink(missing_ok=True)

    req = urllib.request.Request(url, headers={"User-Agent": "obs-lkvm-sdk-setup/1.0"})
    with urllib.request.urlopen(req, timeout=180) as resp, open(tmp, "wb") as out:
        shutil.copyfileobj(resp, out, length=256 * 1024)
    os.replace(tmp, dest)
    return dest


def safe_dest(base_dir: Path, rel_posix: str) -> Path:
    base_resolved = base_dir.resolve()
    target = (base_resolved / rel_posix.replace("\\", "/")).resolve()
    try:
        target.relative_to(base_resolved)
    except ValueError as exc:
        raise RuntimeError(f"Unsafe archive entry outside target directory: {rel_posix}") from exc
    return target


def generate_import_lib(msvc_bin: Path, dll_path: Path, out_lib: Path) -> None:
    out_lib.parent.mkdir(parents=True, exist_ok=True)
    def_path = out_lib.with_suffix(".def")
    res = subprocess.run(
        [str(msvc_bin / "dumpbin.exe"), "/EXPORTS", str(dll_path)],
        capture_output=True,
        text=True,
        check=True,
    )
    exports: list[str] = []
    in_table = False
    for line in res.stdout.splitlines():
        s = line.strip()
        if s.startswith("ordinal") and "name" in s:
            in_table = True
            continue
        if in_table:
            if s.startswith("Summary"):
                break
            if not s:
                continue
            parts = s.split()
            if len(parts) >= 4 and parts[0].isdigit():
                name = parts[3]
                if name != "[NONAME]":
                    exports.append(name)
    if not exports:
        raise RuntimeError(f"No exported symbols parsed from {dll_path}")
    def_path.write_text(
        f"LIBRARY {dll_path.name}\nEXPORTS\n" + "".join(f"    {sym}\n" for sym in exports),
        encoding="ascii",
    )
    subprocess.run(
        [
            str(msvc_bin / "lib.exe"),
            "/NOLOGO",
            "/MACHINE:X64",
            f"/DEF:{def_path}",
            f"/OUT:{out_lib}",
        ],
        check=True,
    )
    print(f"[obs-sdk] Generated {out_lib.name} ({len(exports)} symbols from {dll_path.name})", flush=True)


def setup_obs_sdk(out_dir: Path, dl_dir: Path, msvc_bin: Path, obs_install_dir: Path | None) -> None:
    sdk_dir = out_dir / f"obs-sdk-{OBS_VERSION}"
    inc_dir = sdk_dir / "include"
    lib_dir = sdk_dir / "lib"
    if (
        (inc_dir / "obs-module.h").is_file()
        and (inc_dir / "obsconfig.h").is_file()
        and (lib_dir / "obs.lib").is_file()
        and (lib_dir / "obs-frontend-api.lib").is_file()
    ):
        print(f"[skip] OBS {OBS_VERSION} SDK already ready at {sdk_dir}", flush=True)
        return

    tgz = download_file(OBS_SOURCES_URL, dl_dir / f"OBS-Studio-{OBS_VERSION}-Sources.tar.gz")
    inc_dir.mkdir(parents=True, exist_ok=True)
    lib_dir.mkdir(parents=True, exist_ok=True)

    print(f"[obs-sdk] Extracting libobs & obs-frontend-api headers -> {inc_dir}", flush=True)
    with tarfile.open(tgz, "r:gz") as tf:
        for member in tf.getmembers():
            if not member.isfile():
                continue
            parts = member.name.replace("\\", "/").lstrip("./").split("/")
            if parts and parts[0].lower().startswith("obs-studio"):
                parts = parts[1:]
            rel = "/".join(parts)
            sub: str | None = None
            if rel.startswith("libobs/") and rel.endswith((".h", ".hpp", ".h.in")):
                sub = rel[len("libobs/") :]
            elif rel.startswith("frontend/api/") and rel.endswith((".h", ".hpp")):
                sub = rel[len("frontend/api/") :]
            if sub:
                dest = safe_dest(inc_dir, sub)
                dest.parent.mkdir(parents=True, exist_ok=True)
                extracted = tf.extractfile(member)
                if extracted is not None:
                    dest.write_bytes(extracted.read())

    obsconfig_in = inc_dir / "obsconfig.h.in"
    obsconfig_h = inc_dir / "obsconfig.h"
    if obsconfig_in.is_file():
        txt = obsconfig_in.read_text(encoding="utf-8")
        for key, val in {
            "@OBS_DATA_PATH@": "../../data",
            "@OBS_INSTALL_PREFIX@": "",
            "@OBS_PLUGIN_DESTINATION@": "obs-plugins/64bit",
            "@OBS_RELEASE_CANDIDATE@": "0",
            "@OBS_BETA@": "0",
            "@OBS_VERSION@": OBS_VERSION,
            "@OBS_VERSION_CANONICAL@": OBS_VERSION,
            "@LIBOBS_IMAGEMAGICK_DIR_STYLE@": "0",
        }.items():
            txt = txt.replace(key, val)
        txt = re.sub(r"#cmakedefine01\s+(\w+)", r"#define \1 0", txt)
        txt = re.sub(r"#cmakedefine\s+(\w+).*", r"/* #undef \1 */", txt)
        obsconfig_h.write_text(txt, encoding="utf-8")
    else:
        obsconfig_h.write_text(
            "#pragma once\n"
            f'#define OBS_VERSION "{OBS_VERSION}"\n'
            '#define OBS_DATA_PATH "../../data"\n'
            '#define OBS_INSTALL_PREFIX ""\n'
            '#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"\n'
            "#define OBS_RELEASE_CANDIDATE 0\n"
            "#define OBS_BETA 0\n",
            encoding="utf-8",
        )

    obs_dll: Path | None = None
    fe_dll: Path | None = None
    search_roots = []
    if obs_install_dir:
        search_roots.append(obs_install_dir)
    for pf_var in ("ProgramFiles", "ProgramW6432"):
        pf = os.environ.get(pf_var)
        if pf:
            search_roots.append(Path(pf) / "obs-studio")
    for root in search_roots:
        c1 = root / "bin" / "64bit" / "obs.dll"
        c2 = root / "bin" / "64bit" / "obs-frontend-api.dll"
        if c1.is_file() and c2.is_file():
            obs_dll, fe_dll = c1, c2
            break

    if obs_dll and fe_dll:
        generate_import_lib(msvc_bin, obs_dll, lib_dir / "obs.lib")
        generate_import_lib(msvc_bin, fe_dll, lib_dir / "obs-frontend-api.lib")
    else:
        win_zip = download_file(OBS_WIN_ZIP_URL, dl_dir / f"OBS-Studio-{OBS_VERSION}-Windows-x64.zip")
        with tempfile.TemporaryDirectory(prefix="obs_lkvm_obsbin_") as tmp_s:
            tmp_dir = Path(tmp_s)
            with zipfile.ZipFile(win_zip, "r") as zf:
                for name in zf.namelist():
                    low = name.replace("\\", "/").lower()
                    if low.endswith("bin/64bit/obs.dll"):
                        obs_dll = tmp_dir / "obs.dll"
                        obs_dll.write_bytes(zf.read(name))
                    elif low.endswith("bin/64bit/obs-frontend-api.dll"):
                        fe_dll = tmp_dir / "obs-frontend-api.dll"
                        fe_dll.write_bytes(zf.read(name))
            if not (obs_dll and fe_dll):
                raise RuntimeError(f"Could not locate obs.dll / obs-frontend-api.dll inside {win_zip.name}")
            generate_import_lib(msvc_bin, obs_dll, lib_dir / "obs.lib")
            generate_import_lib(msvc_bin, fe_dll, lib_dir / "obs-frontend-api.lib")


def setup_qt6(out_dir: Path, dl_dir: Path) -> None:
    qt_dir = out_dir / "qt6"
    if (qt_dir / "lib" / "Qt6Widgets.lib").is_file() and (qt_dir / "bin" / "moc.exe").is_file():
        print(f"[skip] Qt6 SDK already ready at {qt_dir}", flush=True)
        return
    zpath = download_file(QT6_DEPS_URL, dl_dir / f"windows-deps-qt6-{QT6_DEPS_TAG}-x64.zip")
    print(f"[qt6] Extracting {zpath.name} -> {qt_dir}", flush=True)
    qt_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zpath, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            dest = safe_dest(qt_dir, info.filename)
            dest.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(info, "r") as src, open(dest, "wb") as dst:
                shutil.copyfileobj(src, dst, length=256 * 1024)
    if not (qt_dir / "bin" / "moc.exe").is_file():
        raise RuntimeError(f"Expected moc.exe under {qt_dir / 'bin'}")


def setup_nlohmann(out_dir: Path) -> None:
    hdr = out_dir / "nlohmann" / "json.hpp"
    if hdr.is_file() and hdr.stat().st_size > 0:
        print(f"[skip] nlohmann/json.hpp already ready at {hdr}", flush=True)
        return
    download_file(NLOHMANN_URL, hdr)


def main() -> int:
    parser = argparse.ArgumentParser(description="Provision public OBS Studio 33, Qt6, and nlohmann/json SDKs for obs-lkvm.")
    parser.add_argument("--out-dir", default=str(DEFAULT_OUT_DIR), help="Destination SDK root (default: third_party/)")
    parser.add_argument("--obs-install-dir", default="", help="Optional local OBS Studio 33.x install directory")
    parser.add_argument("--msvc-bin-dir", default="", help="Optional MSVC x64 bin directory containing dumpbin.exe & lib.exe")
    parser.add_argument("--clean-downloads", action="store_true", help="Remove downloaded archives after extraction")
    args = parser.parse_args()

    out_dir = Path(args.out_dir).resolve()
    dl_dir = out_dir / "_downloads"
    msvc_bin = find_msvc_bin(args.msvc_bin_dir or None)
    obs_inst = Path(args.obs_install_dir).resolve() if args.obs_install_dir else None

    setup_obs_sdk(out_dir, dl_dir, msvc_bin, obs_inst)
    setup_qt6(out_dir, dl_dir)
    setup_nlohmann(out_dir)

    if args.clean_downloads and dl_dir.exists():
        shutil.rmtree(dl_dir, ignore_errors=True)

    print(f"=== OBS LKVM SDK provisioning complete: {out_dir} ===", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
