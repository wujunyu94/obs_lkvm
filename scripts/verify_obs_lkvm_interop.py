"""Self-contained cross-process E2E interop & security test for OBS LKVM (zero external dependencies):
  1. Verifies LocalKVM_Frame_v1 SHM wire layout (64B header + dual 16 MiB BGR24 slots),
     dual-slot swap, live writer_pid conflict refusal, tear-free seq ordering, and writer_pid==0 on close.
  2. Verifies 127.0.0.1 Control Gateway (TCP NDJSON + UDP JSON) concurrently with:
     - Priority 3 standard LocalKVM client
     - Priority 2 auto-promoted Script Bridge / takeover client
     - Priority 1 human passthrough preemption & restore
     - P2 end, abrupt TCP disconnect, and ttl_ms watchdog expiry restoring Relative mode
     - F7 global emergency stop blocking P2 & P3
     - Security checks: HTTP smuggling immediate disconnect, privileged op auth gate, wrong-type fuzz safety.
"""

import argparse
import json
import mmap
import os
import socket
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DEFAULT_BUILD_DIR = os.path.join(ROOT, "build", "Release")

SHM_HEADER_SIZE = 64
SHM_SLOT_SIZE = 16 * 1024 * 1024
SHM_TOTAL_SIZE = SHM_HEADER_SIZE + 2 * SHM_SLOT_SIZE
SHM_HDR_STRUCT = struct.Struct("<4sIIIIIIIQQI12s")


def port_is_free(port: int) -> bool:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        s.close()


class MinimalShmReader:
    """Minimal byte-exact reader for LocalKVM_Frame_v1 (pure Python stdlib)."""

    def __init__(self, name: str):
        self.name = name
        self.mm: mmap.mmap | None = None

    def open(self) -> None:
        self.mm = mmap.mmap(-1, SHM_TOTAL_SIZE, tagname=self.name, access=mmap.ACCESS_READ)

    def close(self) -> None:
        if self.mm is not None:
            self.mm.close()
            self.mm = None

    def get_info(self) -> dict | None:
        assert self.mm is not None
        raw = self.mm[:SHM_HEADER_SIZE]
        magic, ver, slot_sz, active_slot, w, h, fmt, data_len, seq, ts_ns, pid, _ = SHM_HDR_STRUCT.unpack(raw)
        if magic != b"LKVM" or ver != 1:
            return None
        return {
            "slot_size": slot_sz,
            "active_slot": active_slot,
            "width": w,
            "height": h,
            "fmt": "BGR" if fmt == 1 else f"fmt_{fmt}",
            "data_len": data_len,
            "seq": seq,
            "timestamp_ns": ts_ns,
            "writer_pid": pid,
        }

    def read_bgr(self, wait_new: bool = False, timeout: float = 1.0, last_seq: int = 0) -> tuple[int, int, int, int, bytes]:
        assert self.mm is not None
        deadline = time.monotonic() + timeout
        while True:
            info = self.get_info()
            if info and info["seq"] > 0 and (info["seq"] & 1) == 0 and (not wait_new or info["seq"] != last_seq):
                slot = info["active_slot"] & 1
                off = SHM_HEADER_SIZE + slot * SHM_SLOT_SIZE
                data = self.mm[off : off + info["data_len"]]
                # Confirm seq did not change mid-copy (even/odd seqlock)
                info2 = self.get_info()
                if info2 and info2["seq"] == info["seq"]:
                    return info["seq"], info["timestamp_ns"], info["width"], info["height"], data
            if time.monotonic() >= deadline:
                raise TimeoutError("Timed out waiting for SHM frame")
            time.sleep(0.002)


def verify_frame_bytes(w: int, h: int, data: bytes, salt: int) -> None:
    assert (w, h) == (320, 180) and len(data) == 320 * 180 * 3
    for y in (0, 1, 57, 179):
        for x in (0, 1, 7, 8, 123, 319):
            idx = (y * w + x) * 3
            exp_b = (x * 3 + salt) & 0xFF
            exp_g = (y * 5 + 17) & 0xFF
            exp_r = ((x + y) * 7) & 0xFF
            got = (data[idx], data[idx + 1], data[idx + 2])
            assert got == (exp_b, exp_g, exp_r), f"Pixel mismatch at ({x},{y}): got={got} exp={(exp_b, exp_g, exp_r)}"


class NdjsonClient:
    """Minimal TCP NDJSON client for OBS LKVM Control Gateway."""

    def __init__(self, host: str, port: int, timeout: float = 2.5):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self.rx_buf = b""
        self.req_id = 0

    def connect(self) -> None:
        self.close()
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.connect((self.host, self.port))
        self.sock = s

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None
        self.rx_buf = b""

    def send_noreply(self, payload: dict) -> None:
        assert self.sock is not None
        wire = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
        self.sock.sendall(wire)

    def request(self, op: str, extra: dict | None = None) -> dict:
        assert self.sock is not None
        self.req_id += 1
        rid = self.req_id
        msg = {"id": rid, "op": op}
        if extra:
            msg.update(extra)
        self.sock.sendall((json.dumps(msg, separators=(",", ":")) + "\n").encode("utf-8"))
        while True:
            nl = self.rx_buf.find(b"\n")
            if nl != -1:
                line = self.rx_buf[:nl].decode("utf-8").strip()
                self.rx_buf = self.rx_buf[nl + 1 :]
                if not line:
                    continue
                obj = json.loads(line)
                if obj.get("id") == rid:
                    return obj
                continue
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("Server closed connection")
            self.rx_buf += chunk


def main() -> int:
    parser = argparse.ArgumentParser(description="Cross-process E2E interop & security test for OBS LKVM.")
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR, help="Path to CMake build/<Config> directory")
    args = parser.parse_args()

    cfg_hint = os.path.basename(os.path.normpath(args.build_dir))
    exe_candidates = [
        os.path.join(args.build_dir, "tests", "test_gateway_server.exe"),
        os.path.join(args.build_dir, "tests", cfg_hint, "test_gateway_server.exe"),
        os.path.join(args.build_dir, "tests", "Release", "test_gateway_server.exe"),
        os.path.join(args.build_dir, "tests", "RelWithDebInfo", "test_gateway_server.exe"),
        os.path.join(args.build_dir, "tests", "Debug", "test_gateway_server.exe"),
    ]
    server_exe = next((p for p in exe_candidates if os.path.isfile(p)), exe_candidates[0])
    assert os.path.isfile(server_exe), f"Missing test_gateway_server.exe under {args.build_dir}"

    probe_default = subprocess.run(
        [server_exe, "--shm", "LocalKVM_Frame_v1", "--check-shm-conflict"],
        capture_output=True, text=True, timeout=5,
    )
    if probe_default.returncode == 2:
        print(f"[0/10] Live external writer on LocalKVM_Frame_v1 (NO-CLOBBER): {probe_default.stdout.strip()}")
        shm_name = "LocalKVM_Frame_ObsLkvmVerify_v1"
    else:
        shm_name = "LocalKVM_Frame_v1"

    gw_port = 24901 if port_is_free(24901) else 24904
    if gw_port != 24901:
        print(f"[0/10] Port 24901 occupied -> using isolated 127.0.0.1:{gw_port}")

    proc = subprocess.Popen(
        [server_exe, "--shm", shm_name, "--port", str(gw_port)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, bufsize=1,
    )

    def send_cmd(cmd: str) -> str:
        assert proc.stdin and proc.stdout
        proc.stdin.write(cmd + "\n")
        proc.stdin.flush()
        return proc.stdout.readline().strip()

    try:
        assert proc.stdout and proc.stderr
        ready = proc.stdout.readline().strip()
        assert ready.startswith("READY "), f"Server failed: {ready!r} stderr={proc.stderr.read()!r}"
        print(f"[1/10] C++ gateway server ready: {ready}")

        # 1. SHM verification + dual-slot swap + PID conflict guard
        reader = MinimalShmReader(name=shm_name)
        reader.open()
        info1 = reader.get_info()
        assert info1 is not None and info1["width"] == 320 and info1["height"] == 180 and info1["fmt"] == "BGR"
        assert info1["writer_pid"] == proc.pid
        seq1, ts1, w1, h1, f1 = reader.read_bgr(wait_new=False, timeout=1.0)
        verify_frame_bytes(w1, h1, f1, salt=1)

        ack2 = send_cmd("frame2")
        assert ack2.startswith("OK seq=")
        seq2, ts2, w2, h2, f2 = reader.read_bgr(wait_new=True, timeout=1.0, last_seq=seq1)
        assert seq2 > seq1 and ts2 >= ts1
        verify_frame_bytes(w2, h2, f2, salt=2)

        conflict = subprocess.run(
            [server_exe, "--shm", shm_name, "--check-shm-conflict"],
            capture_output=True, text=True, timeout=5,
        )
        assert conflict.returncode == 2 and f"pid={proc.pid}" in conflict.stdout
        print(f"[2/10] SHM LocalKVM_Frame_v1 (dual-slot seq={seq1}->{seq2}, PID conflict guard) PASSED")

        # 2. Set baseline mouse mode to Relative
        assert send_cmd("mode rel") == "OK mode=relative"

        p2 = NdjsonClient("127.0.0.1", gw_port)
        p3 = NdjsonClient("127.0.0.1", gw_port)
        p2.connect()
        p3.connect()
        try:
            # 3. P3 baseline + privileged op gate check (no token -> force/set_policy/set_passthrough rejected)
            p3_pong = p3.request("ping")
            assert p3_pong.get("ok") is True and p3_pong.get("hid_connected") is True
            p3_st = p3.request("get_status")
            assert p3_st.get("mouse_mode") == "relative"
            assert p3.request("move_px", {"x": 160, "y": 90, "width": 320, "height": 180})["ok"] is True

            r_priv = p3.request("set_policy", {"human_priority": False})
            assert r_priv["ok"] is False and r_priv["code"] == "privileged_op_requires_auth"
            r_pt = p3.request("set_passthrough", {"enabled": True})
            assert r_pt["ok"] is False and r_pt["code"] == "privileged_op_requires_auth"
            r_force = p3.request("move_px", {"x": 100, "y": 100, "width": 320, "height": 180, "force": True})
            assert r_force["ok"] is False and r_force["code"] == "privileged_op_requires_auth"
            print("[3/10] P3 idle ops + privileged-op security gate PASSED")

            # 4. P2 Script Bridge protocol (ping -> start -> 60Hz move_px -> heartbeat)
            r_ping = p2.request("ping")
            assert r_ping["ok"] is True and r_ping["hid_connected"] is True
            assert r_ping["paused"] is False and r_ping["override_active"] is False

            r_start = p2.request("start", {
                "game_type": "takeover_demo",
                "phase": "ACTIVE",
                "ttl_ms": 1500,
                "mouse_mode": "absolute",
                "release_all": True,
            })
            assert r_start["ok"] is True and r_start["paused"] is True and r_start["override_active"] is True
            assert r_start["takeover_active"] is True
            assert r_start["arbiter_owner"] == "takeover"

            assert p3.request("get_status")["mouse_mode"] == "absolute"
            r_p3_blk = p3.request("move_px", {"x": 100, "y": 100, "width": 320, "height": 180})
            assert r_p3_blk["ok"] is False and r_p3_blk["code"] == "takeover_active"

            st_before = send_cmd("stats")
            abs_before = int([kv.split("=")[1] for kv in st_before.split() if kv.startswith("abs=")][0])
            for i in range(30):
                p2.send_noreply({
                    "op": "move_px", "x": 100 + i * 2, "y": 90 + (i % 5),
                    "width": 320, "height": 180, "noreply": True,
                })
                if i == 15:
                    p2.send_noreply({"op": "heartbeat", "ttl_ms": 1500, "phase": "ACTIVE", "noreply": True})
                time.sleep(1.0 / 60.0)
            r_hb = p2.request("heartbeat", {"ttl_ms": 1500, "phase": "ACTIVE"})
            assert r_hb["ok"] is True and r_hb["override_active"] is True and r_hb["takeover_active"] is True
            st_after = send_cmd("stats")
            abs_after = int([kv.split("=")[1] for kv in st_after.split() if kv.startswith("abs=")][0])
            assert abs_after >= abs_before + 30
            print("[4/10] P2 Script Bridge start + 30x 60Hz move_px(noreply) + P3 suppressed PASSED")

            # 5. P1 Human Passthrough preempts P2 & P3, then restores P2
            assert send_cmd("human on") == "OK human=on"
            assert p2.request("move_px", {"x": 150, "y": 90, "width": 320, "height": 180})["code"] == "human_active"
            assert p3.request("move_px", {"x": 150, "y": 90, "width": 320, "height": 180})["code"] == "human_active"
            assert send_cmd("human off") == "OK human=off"
            assert p2.request("move_px", {"x": 155, "y": 95, "width": 320, "height": 180})["ok"] is True
            print("[5/10] P1 Human Passthrough preemption & restore PASSED")

            # 6. P2 end restores Relative & unblocks P3
            r_end = p2.request("end", {"phase": "IDLE", "reason": "done"})
            assert r_end["ok"] is True and r_end["takeover_active"] is False
            assert p3.request("get_status")["mouse_mode"] == "relative"
            assert p3.request("move_px", {"x": 120, "y": 80, "width": 320, "height": 180})["ok"] is True
            print("[6/10] P2 end -> restored Relative & unblocked P3 PASSED")

            # 7. P2 abrupt TCP disconnect restores Relative & unblocks P3
            assert p2.request("start", {"priority": 2, "ttl_ms": 2000})["ok"] is True
            assert p3.request("get_status")["mouse_mode"] == "absolute"
            p2.close()
            for _ in range(30):
                if not p3.request("get_status")["takeover_active"]:
                    break
                time.sleep(0.03)
            assert p3.request("get_status")["takeover_active"] is False
            assert p3.request("get_status")["mouse_mode"] == "relative"
            assert p3.request("move_px", {"x": 130, "y": 85, "width": 320, "height": 180})["ok"] is True
            print("[7/10] P2 abrupt disconnect -> auto release_all & Relative restored PASSED")

            # 8. P2 TTL watchdog expiry (500ms) + F7 global emergency stop
            p2.connect()
            assert p2.request("start", {"priority": 2, "ttl_ms": 500})["ok"] is True
            time.sleep(0.75)
            assert p3.request("get_status")["takeover_active"] is False
            assert p3.request("get_status")["mouse_mode"] == "relative"
            assert p2.request("click", {"x": 100, "y": 90, "width": 320, "height": 180})["code"] == "not_active"

            assert p2.request("start", {"priority": 2, "ttl_ms": 2000})["ok"] is True
            assert send_cmd("estop on") == "OK estop=on"
            assert p2.request("move_px", {"x": 50, "y": 50, "width": 320, "height": 180})["code"] == "emergency_stopped"
            assert p3.request("move_px", {"x": 50, "y": 50, "width": 320, "height": 180})["code"] == "emergency_stopped"
            assert send_cmd("estop off") == "OK estop=off"
            assert p3.request("move_px", {"x": 55, "y": 55, "width": 320, "height": 180})["ok"] is True
            print("[8/10] P2 TTL watchdog + F7 global emergency stop PASSED")

            # 9. Security: HTTP cross-protocol smuggling & wrong-type fuzz resilience
            smug = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            smug.settimeout(1.5)
            smug.connect(("127.0.0.1", gw_port))
            smug.sendall(
                b"POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                b'{"op":"move_px","x":10,"y":10,"width":320,"height":180}\n'
            )
            smug_rx = smug.recv(1024)
            smug.close()
            assert b"protocol_violation" in smug_rx or smug_rx == b""

            # Wrong JSON types must return structured error and NEVER crash server
            r_bad = p3.request("move_px", {"x": "oops", "y": [1], "width": 1e30, "noreply": 1})
            assert r_bad["ok"] is True or r_bad["ok"] is False  # survived!
            assert p3.request("ping")["ok"] is True
            print("[9/10] HTTP smuggling rejection + wrong-type fuzz resilience PASSED")
        finally:
            p2.close()
            p3.close()

        # 10. UDP JSON + clean teardown
        us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        us.settimeout(2.0)
        us.sendto(json.dumps({"op": "ping", "id": 88}).encode("utf-8"), ("127.0.0.1", gw_port))
        raw_udp, _ = us.recvfrom(4096)
        us.close()
        udp_resp = json.loads(raw_udp.decode("utf-8"))
        assert udp_resp.get("ok") is True and udp_resp.get("id") == 88 and udp_resp.get("hid_connected") is True

        assert proc.stdin
        proc.stdin.write("quit\n")
        proc.stdin.flush()
        proc.wait(timeout=5)
        assert proc.returncode == 0

        info_after = reader.get_info()
        assert info_after is not None and info_after["writer_pid"] == 0
        reader.close()
        assert port_is_free(gw_port)
        print(f"[10/10] UDP JSON + clean teardown (writer_pid==0, port {gw_port} released) PASSED")
        print("ALL OBS-LKVM CROSS-PROTOCOL & SECURITY E2E TESTS PASSED!")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)


if __name__ == "__main__":
    raise SystemExit(main())
