"""PE64 binary, dependency, string purity, and strict x64 SSE2-only ISA audit for obs-lkvm.dll."""

import argparse
import os
import re
import shutil
import struct
import subprocess

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DEFAULT_BUILD_DIR = os.path.join(ROOT, "build", "Release")

ALLOWED_IMPORT_PREFIXES = (
    "obs.dll",
    "obs-frontend-api.dll",
    "qt6core.dll",
    "qt6gui.dll",
    "qt6widgets.dll",
    "kernel32.dll",
    "user32.dll",
    "advapi32.dll",
    "shell32.dll",
    "ole32.dll",
    "ws2_32.dll",
    "iphlpapi.dll",
    "setupapi.dll",
    "vcruntime",
    "msvcp",
    "api-ms-win-",
    "ucrtbase.dll",
)

EXPECTED_EXPORTS = {
    "obs_module_set_pointer",
    "obs_module_ver",
    "obs_module_load",
    "obs_module_unload",
    "obs_module_name",
    "obs_module_description",
    "obs_module_author",
}

FORBIDDEN_SUBSTRINGS = [
    b"opencv",
    b"directml",
    b"onnxruntime",
    b"c:\\users\\",
    b"c:/users/",
    b"d:\\users\\",
    b"e:\\users\\",
]

# Strictly disallowed mnemonics above x64 SSE2 baseline:
# SSE3, SSSE3, SSE4.1, SSE4.2, AES-NI, PCLMULQDQ, SHA, BMI1/2, ADX, MOVBE, F16C, RDRAND/RDSEED, AVX/AVX2/FMA/AVX-512
FORBIDDEN_MNEMONICS = {
    # SSE3
    "addsubpd", "addsubps", "fisttp", "haddpd", "haddps", "hsubpd", "hsubps",
    "lddqu", "movddup", "movshdup", "movsldup",
    # SSSE3
    "pabsb", "pabsw", "pabsd", "palignr",
    "phaddw", "phaddd", "phaddsw", "phsubw", "phsubd", "phsubsw",
    "pmaddubsw", "pmulhrsw", "pshufb", "psignb", "psignw", "psignd",
    # SSE4.1
    "blendpd", "blendps", "blendvpd", "blendvps", "dppd", "dpps",
    "extractps", "insertps", "movntdqa", "mpsadbw", "packusdw",
    "pblendvb", "pblendw", "pcmpeqq", "pextrb", "pextrd", "pextrq",
    "phminposuw", "pinsrb", "pinsrd", "pinsrq",
    "pmaxsb", "pmaxsd", "pmaxud", "pmaxuw",
    "pminsb", "pminsd", "pminud", "pminuw",
    "pmuldq", "pmulld", "ptest",
    "roundpd", "roundps", "roundsd", "roundss",
    # SSE4.2
    "crc32", "pcmpestri", "pcmpestrm", "pcmpistri", "pcmpistrm", "pcmpgtq", "popcnt",
    # AES-NI / PCLMUL / SHA
    "aesdec", "aesdeclast", "aesenc", "aesenclast", "aesimc", "aeskeygenassist",
    "pclmulqdq", "sha1msg1", "sha1msg2", "sha1nexte", "sha1rnds4",
    "sha256msg1", "sha256msg2", "sha256rnds2",
    # BMI1 / BMI2 / LZCNT / TZCNT / ADX / MOVBE / RDRAND / RDSEED / F16C
    "lzcnt", "tzcnt", "andn", "bextr", "blsi", "blsmsk", "blsr",
    "bzhi", "mulx", "pdep", "pext", "rorx", "sarx", "shlx", "shrx",
    "adcx", "adox", "movbe", "rdrand", "rdseed",
}

FORBIDDEN_MNEMONIC_PREFIXES = ("pmovzx", "pmovsx")


def _version_sort_key(name: str) -> tuple[int, ...]:
    nums = [int(x) for x in re.findall(r"\d+", name)]
    return tuple(nums) if nums else (0,)


def find_dumpbin(third_party_dir: str | None) -> str:
    if third_party_dir:
        vc_root = os.path.join(third_party_dir, "toolchain", "msvc", "VC", "Tools", "MSVC")
        if os.path.isdir(vc_root):
            vers = sorted(os.listdir(vc_root), key=_version_sort_key)
            if vers:
                cand = os.path.join(vc_root, vers[-1], "bin", "Hostx64", "x64", "dumpbin.exe")
                if os.path.isfile(cand):
                    return cand

    in_path = shutil.which("dumpbin.exe") or shutil.which("dumpbin")
    if in_path:
        return in_path

    vswhere = os.path.join(
        os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
        "Microsoft Visual Studio", "Installer", "vswhere.exe",
    )
    if os.path.isfile(vswhere):
        out = subprocess.run(
            [vswhere, "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
             "-property", "installationPath"],
            capture_output=True, text=True, check=False,
        ).stdout.strip()
        if out:
            vc_root = os.path.join(out, "VC", "Tools", "MSVC")
            if os.path.isdir(vc_root):
                vers = sorted(os.listdir(vc_root), key=_version_sort_key)
                if vers:
                    cand = os.path.join(vc_root, vers[-1], "bin", "Hostx64", "x64", "dumpbin.exe")
                    if os.path.isfile(cand):
                        return cand

    raise FileNotFoundError(
        "dumpbin.exe not found. Pass --third-party-dir <path>, set OBS_LKVM_THIRD_PARTY_DIR, or run from a VS Developer Prompt."
    )


def run_dumpbin(dumpbin: str, args: list[str]) -> str:
    res = subprocess.run([dumpbin] + args, capture_output=True, text=True, check=True)
    return res.stdout


def resolve_built_dll(build_dir: str) -> str:
    cfg_hint = os.path.basename(os.path.normpath(build_dir))
    candidates = [
        os.path.join(build_dir, "obs_plugin", "obs-lkvm.dll"),
        os.path.join(build_dir, "obs_plugin", cfg_hint, "obs-lkvm.dll"),
        os.path.join(build_dir, "obs_plugin", "Release", "obs-lkvm.dll"),
        os.path.join(build_dir, "obs_plugin", "RelWithDebInfo", "obs-lkvm.dll"),
        os.path.join(build_dir, "obs_plugin", "Debug", "obs-lkvm.dll"),
    ]
    for p in candidates:
        if os.path.isfile(p):
            return p
    return candidates[0]


def main() -> int:
    parser = argparse.ArgumentParser(description="Audit obs-lkvm.dll PE64 hardening, imports, exports, and SSE2 ISA.")
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR, help="Path to CMake build/<Config> directory")
    parser.add_argument("--third-party-dir", default=os.environ.get("OBS_LKVM_THIRD_PARTY_DIR", ""),
                        help="Optional SDK/toolchain root containing portable MSVC dumpbin.exe")
    parser.add_argument("--extra-forbidden", action="append", default=[],
                        help="Additional case-insensitive ASCII/UTF-16 substrings that must not appear in the DLL")
    args = parser.parse_args()

    dll_path = resolve_built_dll(args.build_dir)
    assert os.path.isfile(dll_path), f"Missing obs-lkvm.dll under {args.build_dir}"
    size = os.path.getsize(dll_path)
    print(f"[1/6] Size check: {size:,} bytes ({size / 1024:.1f} KiB)")
    assert size < 2 * 1024 * 1024, f"DLL exceeds 2 MB limit: {size}"

    # PE64 header & DllCharacteristics check (HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT | GUARD_CF)
    with open(dll_path, "rb") as f:
        raw = f.read()
    e_lfanew = struct.unpack_from("<I", raw, 0x3C)[0]
    assert raw[e_lfanew : e_lfanew + 4] == b"PE\x00\x00"
    opt_off = e_lfanew + 24
    magic = struct.unpack_from("<H", raw, opt_off)[0]
    assert magic == 0x20B, f"Not PE32+: 0x{magic:x}"
    dll_chars = struct.unpack_from("<H", raw, opt_off + 70)[0]
    required_chars = 0x0020 | 0x0040 | 0x0100 | 0x4000
    assert (dll_chars & required_chars) == required_chars, f"Missing PE hardening flags: 0x{dll_chars:04X}"

    dumpbin = find_dumpbin(args.third_party_dir or None)
    hdr_out = run_dumpbin(dumpbin, ["/headers", dll_path])
    assert "cet compatible" in hdr_out.lower(), (
        "Missing /CETCOMPAT (Extended DLL characteristics: CET compatible) in obs-lkvm.dll"
    )
    dbg_idx = hdr_out.lower().find("debug directories")
    dbg_section = hdr_out[dbg_idx:] if dbg_idx >= 0 else ""
    sec_m = re.search(r"\n\s*section header #", dbg_section, re.IGNORECASE)
    if sec_m:
        dbg_section = dbg_section[: sec_m.start()]
    assert re.search(r"\brepro\b", dbg_section, re.IGNORECASE), (
        "Missing /Brepro (IMAGE_DEBUG_TYPE_REPRO) entry in obs-lkvm.dll Debug Directories"
    )
    is_release_cfg = not any(
        tok in os.path.normpath(args.build_dir).lower().split(os.sep)
        for tok in ("debug", "relwithdebinfo")
    )
    if is_release_cfg:
        assert ".pdb" not in hdr_out.lower() and not re.search(
            r"^\s*[0-9A-Fa-f]{8}\s+cv\b", dbg_section, re.IGNORECASE | re.MULTILINE
        ), "Release obs-lkvm.dll must not contain CodeView/.pdb debug directory entries (/DEBUG:NONE)"
    print(
        f"[2/6] PE64 header OK: magic=0x{magic:X}, DllCharacteristics=0x{dll_chars:04X}, "
        f"CETCOMPAT=ON, REPRO=ON, PDB_STRIPPED={'YES' if is_release_cfg else 'N/A'}"
    )

    # Imports check
    dep_out = run_dumpbin(dumpbin, ["/dependents", dll_path])
    imports = []
    for line in dep_out.splitlines():
        s = line.strip()
        if s.lower().endswith(".dll") and " " not in s:
            imports.append(s)
    print(f"[3/6] Imported DLLs ({len(imports)}): {', '.join(imports)}")
    for imp in imports:
        low = imp.lower()
        assert any(low.startswith(p) for p in ALLOWED_IMPORT_PREFIXES), f"Disallowed DLL import: {imp}"

    # Exports check
    exp_out = run_dumpbin(dumpbin, ["/exports", dll_path])
    exports = set()
    for line in exp_out.splitlines():
        m = re.match(r"^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)", line)
        if m:
            exports.add(m.group(1))
    print(f"[4/6] Exported symbols ({len(exports)}): {', '.join(sorted(exports))}")
    assert exports == EXPECTED_EXPORTS, f"Unexpected exports: {exports} != {EXPECTED_EXPORTS}"

    # Binary string purity scan (ASCII + UTF-16LE), including dynamic workspace/SDK path leak checks
    low_raw = raw.lower()
    patterns = list(FORBIDDEN_SUBSTRINGS) + [s.encode("ascii").lower() for s in args.extra_forbidden if s]
    for path_cand in (ROOT, os.path.abspath(args.build_dir), args.third_party_dir):
        if path_cand:
            norm_p = os.path.normpath(path_cand)
            for variant in (norm_p, norm_p.replace("\\", "/")):
                b = variant.encode("ascii", "ignore").lower()
                if len(b) >= 6 and b not in patterns:
                    patterns.append(b)
    hits = []
    for pat in patterns:
        if pat in low_raw:
            hits.append(f"ASCII:{pat.decode('ascii', 'ignore')}")
        utf16_pat = pat.decode("ascii").encode("utf-16le").lower()
        if utf16_pat in low_raw:
            hits.append(f"UTF16:{pat.decode('ascii', 'ignore')}")
    print(f"[5/6] Binary string purity scan: {len(hits)} forbidden hits")
    assert not hits, f"Forbidden strings found in obs-lkvm.dll: {hits}"

    # Strict SSE2-only ISA scan scoped strictly to core/ and obs_plugin/ .obj files
    # (excludes CMake compiler-ID probe objects under <build_dir>/CMakeFiles and tests/).
    obj_files = []
    build_abs = os.path.abspath(args.build_dir)
    for sub in ("core", "obs_plugin"):
        sub_dir = os.path.join(build_abs, sub)
        if not os.path.isdir(sub_dir):
            continue
        for dirpath, _, filenames in os.walk(sub_dir):
            for fn in filenames:
                if fn.endswith(".obj"):
                    obj_files.append(os.path.join(dirpath, fn))
    assert obj_files, f"No production .obj files found under {build_abs}/{{core,obs_plugin}}!"

    isa_violations = []
    guarded_crt_avx2_hits = 0
    for obj in sorted(obj_files):
        dis = run_dumpbin(dumpbin, ["/disasm", obj])
        cur_func = ""
        cur_func_has_avx2_guard = False
        for line in dis.splitlines():
            # In dumpbin /disasm, EVERY function header starts at column 0 and ends with ':'
            # (both plain C symbols like `wmemcmp:` and C++ symbols like `?foo@bar@@YAXXZ (void bar::foo(void)):`).
            if line and not line[0].isspace() and line.rstrip().endswith(":"):
                cur_func = line.strip().split()[0].rstrip(":")
                cur_func_has_avx2_guard = False
                continue
            if "_Avx2WmemEnabled" in line or "__isa_enabled" in line:
                cur_func_has_avx2_guard = True
            m = re.match(r"^\s*[0-9A-Fa-f]{16}:\s+(?:[0-9A-Fa-f]{2}\s+)+(\S+.*)$", line)
            if not m:
                continue
            instr = m.group(1)
            mnemonic = instr.split()[0].lower()
            code_part = instr.split(";")[0]
            is_bad = (
                bool(re.search(r"\b(ymm\d+|zmm\d+)\b", code_part, re.IGNORECASE))
                or (mnemonic.startswith("v") and mnemonic not in ("verr", "verw"))
                or (mnemonic in FORBIDDEN_MNEMONICS)
                or mnemonic.startswith(FORBIDDEN_MNEMONIC_PREFIXES)
                or (mnemonic == "pextrw" and "[" in code_part)  # SSE4.1 mem-dest pextrw (reg-dest is SSE2)
            )
            if is_bad:
                # MSVC CRT's inline wmemcmp has an explicit runtime `_Avx2WmemEnabled` CPUID branch to SSE2.
                if cur_func == "wmemcmp" and cur_func_has_avx2_guard:
                    guarded_crt_avx2_hits += 1
                    continue
                isa_violations.append(f"{os.path.basename(obj)} ({cur_func}): {code_part.strip()}")
                if len(isa_violations) >= 15:
                    break
        if len(isa_violations) >= 15:
            break

    print(
        f"[6/6] Strict SSE2-only ISA scan ({len(obj_files)} .obj files): "
        f"{len(isa_violations)} unguarded violations "
        f"(CRT _Avx2WmemEnabled runtime-guarded wmemcmp instrs: {guarded_crt_avx2_hits})"
    )
    assert not isa_violations, f"Unguarded non-SSE2 instructions found: {isa_violations}"

    print("ALL OBS-LKVM DLL PURITY & SSE2 ISA AUDITS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
