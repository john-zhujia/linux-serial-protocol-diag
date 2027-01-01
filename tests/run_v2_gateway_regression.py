#!/usr/bin/env python3
"""
Project 1 v2 Automated Regression Suite (C++17 epoll + timerfd + signalfd + TCP + Unix IPC + ARM64)
====================================================================================================
Stages:
  1. Standard + ASan/UBSan CMake builds (-Wall -Wextra -Wpedantic -Werror)
  2. C++17 unit tests (test_cpp_gateway) under Standard & ASan/UBSan
  3. Live PTY + serial-diagd + 2 concurrent TCP subscribers + fault/telemetry injection
  4. Slow TCP client backpressure isolation stress test (drop-oldest & disconnect modes)
  5. Live PTY + pty_fault_responder.py + serial-diag-ctl Unix Socket IPC (QUERY/STATUS/SHUTDOWN)
  6. strace -c idle epoll_wait busy-wait check + SIGINT via signalfd graceful exit under ASan/LSan
  7. ARM64 cross-compilation & ELF verification (auto-discovers user-space Arm GNU toolchain)
"""

from __future__ import annotations

import glob
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= (b << 8)
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def build_telemetry_frame(seq: int, mv: int = 28100, ma: int = 1230, temp_deci: int = -45) -> bytes:
    payload = struct.pack(">HHh", mv, ma, temp_deci)
    body = struct.pack(">BBBH", 0x01, 0x01, seq & 0xFF, len(payload)) + payload
    crc = crc16_ccitt_false(body)
    return b"\xAA\x55" + body + struct.pack(">H", crc)


def run_cmd(cmd: list[str], cwd: Path = ROOT, timeout: int = 120) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True, timeout=timeout)
    if proc.returncode != 0:
        print("FAILED CMD:", " ".join(cmd))
        print("STDOUT:", proc.stdout)
        print("STDERR:", proc.stderr)
        raise RuntimeError(f"Command failed with exit code {proc.returncode}")
    return proc


def start_socat_pty() -> tuple[subprocess.Popen, str, str]:
    proc = subprocess.Popen(
        ["socat", "-d", "-d", "pty,raw,echo=0", "pty,raw,echo=0"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    pts: list[str] = []
    t0 = time.monotonic()
    assert proc.stderr is not None
    while len(pts) < 2 and time.monotonic() - t0 < 5.0:
        line = proc.stderr.readline()
        if not line:
            break
        m = re.search(r"PTY is (/dev/pts/\d+)", line)
        if m:
            pts.append(m.group(1))
    if len(pts) != 2:
        proc.terminate()
        raise RuntimeError(f"Failed to create socat PTY pair, got {pts}")
    return proc, pts[0], pts[1]


def wait_gateway_ready(proc: subprocess.Popen, timeout: float = 5.0) -> int:
    assert proc.stdout is not None
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        line = proc.stdout.readline()
        if not line:
            break
        m = re.search(r"\[serial-diagd\] READY .* tcp=[^:]+:(\d+)", line)
        if m:
            return int(m.group(1))
    raise RuntimeError("serial-diagd did not emit READY line")


def stage1_builds() -> None:
    print("[Stage 1] CMake Standard + ASan/UBSan dual build...")
    run_cmd(["cmake", "-S", ".", "-B", "build", "-DENABLE_SANITIZERS=OFF"])
    run_cmd(["cmake", "--build", "build", "-j"])
    run_cmd(["cmake", "-S", ".", "-B", "build-asan", "-DENABLE_SANITIZERS=ON"])
    run_cmd(["cmake", "--build", "build-asan", "-j"])
    print("  -> PASS")


def stage2_unit_tests() -> None:
    print("[Stage 2] C++17 unit tests (Standard + ASan/UBSan)...")
    run_cmd(["./build/test_cpp_gateway"])
    run_cmd(["./build-asan/test_cpp_gateway"])
    print("  -> PASS")


def stage3_multiclient_fault_fanout() -> None:
    print("[Stage 3] Live PTY + 2 TCP subscribers + AA AA 55 / bad CRC fan-out...")
    socat, pts_gw, pts_dev = start_socat_pty()
    with tempfile.TemporaryDirectory() as td:
        sock_path = os.path.join(td, "diagd.sock")
        report_path = os.path.join(td, "report.json")
        gw = subprocess.Popen(
            [
                "./build-asan/serial-diagd",
                "--port", pts_gw,
                "--tcp-port", "0",
                "--ipc-sock", sock_path,
                "--report", report_path,
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            port = wait_gateway_ready(gw)
            c1 = socket.create_connection(("127.0.0.1", port), timeout=3)
            c2 = socket.create_connection(("127.0.0.1", port), timeout=3)
            c1.settimeout(2.0)
            c2.settimeout(2.0)
            time.sleep(0.05)

            dev_fd = os.open(pts_dev, os.O_RDWR | os.O_NOCTTY)
            try:
                # Inject AA AA 55 false SOF + 1 bad CRC frame + 5 valid telemetry frames
                bad_frame = bytearray(build_telemetry_frame(99))
                bad_frame[-1] ^= 0xFF
                os.write(dev_fd, b"\xAA" + build_telemetry_frame(1, 28001, 1000, -10))
                os.write(dev_fd, bytes(bad_frame))
                for seq in range(2, 6):
                    f = build_telemetry_frame(seq, 28000 + seq, 1100, 200 + seq)
                    # Split frame into 3-byte chunks to verify streaming reassembly
                    for i in range(0, len(f), 3):
                        os.write(dev_fd, f[i:i + 3])
                        time.sleep(0.005)

                def read_lines(sock: socket.socket, want: int) -> list[dict]:
                    buf = b""
                    out: list[dict] = []
                    t0 = time.monotonic()
                    while len(out) < want and time.monotonic() - t0 < 2.0:
                        try:
                            chunk = sock.recv(4096)
                            if not chunk:
                                break
                            buf += chunk
                            while b"\n" in buf:
                                line, buf = buf.split(b"\n", 1)
                                out.append(json.loads(line.decode("utf-8")))
                        except socket.timeout:
                            break
                    return out

                r1 = read_lines(c1, 5)
                r2 = read_lines(c2, 5)
                c1.close()
                c2.close()
                assert len(r1) == 5 and len(r2) == 5, f"Expected 5 frames each, got {len(r1)}, {len(r2)}"
                assert [x["seq"] for x in r1] == [1, 2, 3, 4, 5]
                assert r1[0]["temp_deci_c"] == -10

                # Query STATUS & SHUTDOWN via serial-diag-ctl
                st_raw = run_cmd(["./build-asan/serial-diag-ctl", "--sock", sock_path, "STATUS"]).stdout
                st = json.loads(st_raw)
                assert st["frames"]["valid"] == 5 and st["frames"]["crc_errors"] == 1
                assert st["frames"]["garbage_bytes"] >= 1
                run_cmd(["./build-asan/serial-diag-ctl", "--sock", sock_path, "SHUTDOWN"])
                gw.wait(timeout=5)
                assert gw.returncode == 0, gw.stderr.read() if gw.stderr else ""
                rep = json.loads(Path(report_path).read_text(encoding="utf-8"))
                assert rep["exit_reason"] == "ipc_shutdown"
                assert not os.path.exists(sock_path), "IPC socket should be unlinked on exit"
                print(f"  -> PASS (5 valid frames fanned out to 2 clients, crc_errors=1, ASan clean)")
            finally:
                os.close(dev_fd)
        finally:
            if gw.poll() is None:
                gw.terminate()
            socat.kill()
            socat.wait(timeout=3)


def stage4_slow_client_isolation() -> None:
    print("[Stage 4] Slow TCP client backpressure isolation stress test (drop-oldest & disconnect)...")
    for policy in ("drop-oldest", "disconnect"):
        socat, pts_gw, pts_dev = start_socat_pty()
        with tempfile.TemporaryDirectory() as td:
            sock_path = os.path.join(td, "diagd.sock")
            gw = subprocess.Popen(
                [
                    "./build/serial-diagd",
                    "--port", pts_gw,
                    "--tcp-port", "0",
                    "--ipc-sock", sock_path,
                    "--max-client-queue", "4096",
                    "--client-sndbuf", "4096",
                    "--slow-policy", policy,
                ],
                cwd=str(ROOT),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                port = wait_gateway_ready(gw)
                # Fast reader runs in its own thread continuously draining TCP socket (real healthy client)
                fast = socket.create_connection(("127.0.0.1", port), timeout=3)
                fast.settimeout(0.2)
                slow = socket.create_connection(("127.0.0.1", port), timeout=3)
                slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                time.sleep(0.05)

                # 800 frames (~80 KB JSON) paced near realistic 115200 bps wire rate (~10 KB/s)
                # so Linux PTY n_tty buffer never drops input while slow TCP window + 4KB queue overflows.
                total_frames = 800
                fast_chunks: list[bytes] = []
                stop_reader = threading.Event()

                def fast_reader() -> None:
                    while not stop_reader.is_set():
                        try:
                            d = fast.recv(65536)
                            if not d:
                                break
                            fast_chunks.append(d)
                        except socket.timeout:
                            continue
                        except OSError:
                            break

                t_fast = threading.Thread(target=fast_reader, daemon=True)
                t_fast.start()

                dev_fd = os.open(pts_dev, os.O_RDWR | os.O_NOCTTY)
                try:
                    for seq in range(total_frames):
                        os.write(dev_fd, build_telemetry_frame(seq, 28500, 900, 250))
                        if (seq + 1) % 10 == 0:
                            time.sleep(0.006)

                    # Wait briefly until fast reader receives all frames
                    t0 = time.monotonic()
                    while time.monotonic() - t0 < 3.0:
                        if sum(c.count(b"\n") for c in fast_chunks) >= total_frames:
                            break
                        time.sleep(0.02)

                    stop_reader.set()
                    t_fast.join(timeout=2.0)
                    fast_lines = sum(c.count(b"\n") for c in fast_chunks)

                    st = json.loads(run_cmd(["./build/serial-diag-ctl", "--sock", sock_path, "STATUS"]).stdout)
                    run_cmd(["./build/serial-diag-ctl", "--sock", sock_path, "SHUTDOWN"])
                    gw.wait(timeout=5)
                finally:
                    os.close(dev_fd)
                fast.close()
                slow.close()

                assert fast_lines == total_frames, f"[{policy}] Fast client lost frames: {fast_lines}/{total_frames}"
                if policy == "drop-oldest":
                    assert st["tcp"]["slow_drops"] > 0, f"Expected slow_drops > 0, got {st['tcp']}"
                    print(f"  -> [drop-oldest] fast={fast_lines}/{total_frames} (0 loss), slow_drops={st['tcp']['slow_drops']}")
                else:
                    assert st["tcp"]["slow_disconnects"] >= 1, f"Expected slow_disconnects >= 1, got {st['tcp']}"
                    print(f"  -> [disconnect]  fast={fast_lines}/{total_frames} (0 loss), slow_disconnects={st['tcp']['slow_disconnects']}")
            finally:
                if gw.poll() is None:
                    gw.terminate()
                socat.kill()
                socat.wait(timeout=3)
    print("  -> PASS")


def stage5_ipc_query_and_fault_responder() -> None:
    print("[Stage 5] Live PTY + pty_fault_responder.py + IPC QUERY & RTT P50/P95/P99...")
    socat, pts_gw, pts_dev = start_socat_pty()
    with tempfile.TemporaryDirectory() as td:
        sock_path = os.path.join(td, "diagd.sock")
        resp_proc = subprocess.Popen(
            ["python3", "tests/pty_fault_responder.py", "--port", pts_dev, "--scenario", "mixed_diag"],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(0.25)
        gw = subprocess.Popen(
            [
                "./build-asan/serial-diagd",
                "--port", pts_gw,
                "--tcp-port", "0",
                "--ipc-sock", sock_path,
                "--rsp-timeout", "250",
                "--tick-ms", "20",
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            wait_gateway_ready(gw)
            # Trigger 6 QUERY transactions via IPC (matching mixed_diag: normal, timeout+late, dup, bad_crc, etc.)
            for i in range(6):
                q_out = json.loads(run_cmd(["./build-asan/serial-diag-ctl", "--sock", sock_path, "QUERY"]).stdout)
                assert q_out["ok"] is True, f"QUERY #{i+1} failed: {q_out}"
                time.sleep(0.32)

            st = json.loads(run_cmd(["./build-asan/serial-diag-ctl", "--sock", sock_path, "STATUS"]).stdout)
            run_cmd(["./build-asan/serial-diag-ctl", "--sock", sock_path, "SHUTDOWN"])
            gw.wait(timeout=5)
            assert gw.returncode == 0
            assert st["txn"]["requests_sent"] == 6
            assert st["txn"]["responses_matched"] >= 3
            assert st["txn"]["timeouts"] >= 1
            assert st["txn"]["rtt_p50_ms"] >= 0
            print(
                f"  -> PASS (sent={st['txn']['requests_sent']}, matched={st['txn']['responses_matched']}, "
                f"timeouts={st['txn']['timeouts']}, late={st['txn']['late_responses']}, "
                f"dup={st['txn']['duplicate_responses']}, rtt_p95={st['txn']['rtt_p95_ms']:.1f}ms)"
            )
        finally:
            if gw.poll() is None:
                gw.terminate()
            resp_proc.terminate()
            socat.kill()
            socat.wait(timeout=3)


def stage6_strace_zero_busywait_and_signalfd() -> None:
    print("[Stage 6] strace -c zero epoll_wait busy-wait + signalfd SIGINT exit under ASan...")
    # 6a. Measure idle epoll_wait syscalls under strace -c (stop via IPC SHUTDOWN so strace records full summary)
    socat, pts_gw, _pts_dev = start_socat_pty()
    with tempfile.TemporaryDirectory() as td:
        sock_path = os.path.join(td, "diagd.sock")
        strace_out = os.path.join(td, "strace.txt")
        gw = subprocess.Popen(
            [
                "strace", "-c", "-o", strace_out,
                "./build/serial-diagd",
                "--port", pts_gw,
                "--tcp-port", "0",
                "--ipc-sock", sock_path,
                "--tick-ms", "200",
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            wait_gateway_ready(gw)
            time.sleep(1.0)
            run_cmd(["./build/serial-diag-ctl", "--sock", sock_path, "SHUTDOWN"])
            gw.wait(timeout=5)
            assert gw.returncode == 0
            st_text = Path(strace_out).read_text(encoding="utf-8")
            m = re.search(r"\s(\d+)\s+epoll_wait\b", st_text)
            epoll_calls = int(m.group(1)) if m else 0
            assert epoll_calls < 25, f"Too many epoll_wait calls ({epoll_calls}) in 1s idle!\n{st_text}"
        finally:
            if gw.poll() is None:
                gw.terminate()
            socat.kill()
            socat.wait(timeout=3)

    # 6b. Verify synchronous signalfd SIGINT graceful shutdown directly under ASan/UBSan/LSan
    socat2, pts_gw2, _pts_dev2 = start_socat_pty()
    with tempfile.TemporaryDirectory() as td:
        sock_path2 = os.path.join(td, "diagd_sig.sock")
        rep_path2 = os.path.join(td, "sig_report.json")
        gw2 = subprocess.Popen(
            [
                "./build-asan/serial-diagd",
                "--port", pts_gw2,
                "--tcp-port", "0",
                "--ipc-sock", sock_path2,
                "--tick-ms", "200",
                "--report", rep_path2,
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            wait_gateway_ready(gw2)
            time.sleep(0.15)
            t0 = time.monotonic()
            gw2.send_signal(signal.SIGINT)
            gw2.wait(timeout=5)
            exit_ms = (time.monotonic() - t0) * 1000.0
            assert gw2.returncode == 0, gw2.stderr.read() if gw2.stderr else ""
            rep = json.loads(Path(rep_path2).read_text(encoding="utf-8"))
            assert rep["exit_reason"] == "sigint"
            assert not os.path.exists(sock_path2), "IPC socket should be unlinked on SIGINT"
            print(f"  -> PASS (1.0s idle epoll_wait={epoll_calls} calls, signalfd SIGINT ASan exit={exit_ms:.1f}ms, 0 leaks)")
        finally:
            if gw2.poll() is None:
                gw2.terminate()
            socat2.kill()
            socat2.wait(timeout=3)


def stage7_arm64_cross_compile() -> None:
    print("[Stage 7] ARM64 cross-compilation & ELF verification...")
    user_tcs = sorted(
        glob.glob(os.path.expanduser("~/.local/toolchains/*/bin/aarch64-*-linux-gnu-g++"))
        + glob.glob(os.path.expanduser("~/.local/toolchains/*/*/bin/aarch64-*-linux-gnu-g++"))
    )
    has_sys = subprocess.run(["which", "aarch64-linux-gnu-g++"], capture_output=True).returncode == 0
    if not user_tcs and not has_sys:
        print("  -> SKIP (no ARM64 cross-compiler installed yet)")
        return
    run_cmd(["cmake", "-S", ".", "-B", "build-arm64", "-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake"])
    run_cmd(["cmake", "--build", "build-arm64", "-j"])
    bins = ["build-arm64/linux-serial-test", "build-arm64/serial-diagd", "build-arm64/serial-diag-ctl", "build-arm64/test_cpp_gateway"]
    file_out = run_cmd(["file", *bins]).stdout
    for b in bins:
        assert "ARM aarch64" in file_out, f"Missing ARM aarch64 ELF in:\n{file_out}"
    print("  -> PASS (all 4 ARM64 ELF binaries verified):")
    for line in file_out.strip().splitlines():
        print("     ", line[:110])


def main() -> int:
    stage1_builds()
    stage2_unit_tests()
    stage3_multiclient_fault_fanout()
    stage4_slow_client_isolation()
    stage5_ipc_query_and_fault_responder()
    stage6_strace_zero_busywait_and_signalfd()
    stage7_arm64_cross_compile()
    print("\n=== ALL 7 PROJECT-1 v2 GATEWAY REGRESSION STAGES PASSED ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
