# Security Policy

## Security Architecture Highlights

OBS LKVM (`obs-lkvm.dll`) is designed for local single-host operation with defense-in-depth defaults:

1. **Loopback-Only Control Gateway (`127.0.0.1:24901`)**:
   - Rejects non-IPv4-loopback bind addresses and enforces `SO_EXCLUSIVEADDRUSE` on both TCP and UDP sockets.
   - Immediately disconnects HTTP / browser `fetch()` cross-protocol smuggling attempts and non-JSON first lines.
   - Supports optional constant-time Token authentication (`op: "auth"`), minimizes pre-auth `ping` responses, and denies privileged operations (`force: true`, `set_policy`, `set_passthrough`, `toggle_passthrough`) unless authenticated via Token or explicitly enabled.
   - Caps concurrent TCP clients (`16`), unauthenticated idle sockets (`15 s`), JSON line size (`64 KiB`), nesting depth (`16`), and macro sleep/step budgets.
2. **Owner-Only Shared Memory (`LocalKVM_Frame_v1`)**:
   - Creates the Win32 file mapping and initialization mutex with an explicit protected DACL (`SYSTEM` + current user SID only) and refuses to overwrite mappings owned by another live process PID.
3. **Physical Safety & Anti-Trap Input Hook**:
   - Global `F7` emergency stop locks all arbiter tiers (P1/P2/P3) and unconditionally sends `release_all` to the HID backend.
   - Global `WH_KEYBOARD_LL` passthrough requires foreground focus, no modal/popup widgets, and a connected physical HID backend; pre-held host keys and toggle-hotkey `KEYUP` events are never swallowed.
4. **Hardened Reproducible Binary**:
   - Built with x64 SSE2 baseline, `/GS`, `/sdl`, `/guard:cf` (`/GUARD:CF`), `/CETCOMPAT`, `/DYNAMICBASE`, `/HIGHENTROPYVA`, `/NXCOMPAT`, `/Brepro`, `/DEBUG:NONE` (Release), and `/d1trimfile` path stripping.
   - Verified automatically by `scripts/audit_obs_lkvm_dll.py` on every CI build and release.

## Verifying Release Integrity

Every GitHub Release ships a `SHA256SUMS.txt` file covering all release archives and `obs-lkvm.dll`:

```powershell
# PowerShell
Get-FileHash .\obs-lkvm-v1.0.2-windows-x64.zip -Algorithm SHA256
```

## Reporting a Vulnerability

If you discover a security issue (e.g., local privilege escalation, cross-origin gateway smuggling, stuck-key/mouse trap, or memory safety bug), please open a private Security Advisory on GitHub (or contact the maintainers privately) with minimal reproduction steps before public disclosure.
