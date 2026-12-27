#!/usr/bin/env python3
"""End-to-end automated regression suite for Project 1 (linux-serial-test).

Runs:
  1. CMake release build + CMake ASan/UBSan build (strict -Wall -Wextra -Werror on custom modules)
  2. All 6 C unit test suites under ASan + UBSan
  3. Offline --replay regression across all 5 binary fault fixtures with multiple chunk sizes
  4. Live PTY fault-injection fixtures (01..05) + --save-raw -> --replay bit-exact verification
  5. Live PTY --proto-req mixed_diag (normal/timeout/late/dup/unexpected/garbage/crc/bad_ver/bad_len/frag)
  6. Live PTY --proto-req peer disconnect (POLLHUP clean exit) + SIGINT clean exit
  7. strace -c busy-wait regression check on --proto-req
  8. Upstream non---proto compatibility check (-b 115200 -w 64)
"""

import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
import pty_fault_responder as responder  # noqa: E402


def run_cmd(cmd, cwd=ROOT, check=True, timeout=30):
    res = subprocess.run(
        cmd,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if check and res.returncode != 0:
        raise RuntimeError(
            f"Command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{res.stdout}\n--- stderr ---\n{res.stderr}"
        )
    return res


def assert_eq(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: actual={actual!r}, expected={expected!r}")


def open_raw_pty_pair():
    master_fd, slave_fd = os.openpty()
    responder.configure_raw_fd(slave_fd)
    slave_path = os.ttyname(slave_fd)
    return master_fd, slave_fd, slave_path


def start_socat_pair():
    proc = subprocess.Popen(
        ["socat", "-d", "-d", "pty,raw,echo=0", "pty,raw,echo=0"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    pts = []
    deadline = time.monotonic() + 5.0
    while len(pts) < 2 and time.monotonic() < deadline:
        line = proc.stderr.readline()
        if not line:
            break
        m = re.search(r"PTY is (/dev/pts/\d+)", line)
        if m:
            pts.append(m.group(1))
    if len(pts) != 2:
        proc.terminate()
        raise RuntimeError("Failed to create socat PTY pair")
    return proc, pts[0], pts[1]


def stop_proc(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def step_1_build():
    print("[1/8] CMake standard build + ASan/UBSan build ...")
    run_cmd(["cmake", "-S", ".", "-B", "build"])
    run_cmd(["cmake", "--build", "build"])
    run_cmd(["cmake", "-S", ".", "-B", "build-asan", "-DENABLE_SANITIZERS=ON"])
    run_cmd(["cmake", "--build", "build-asan"])
    print("      PASS (both builds clean)")


def step_2_unit_tests():
    print("[2/8] C unit tests under -Wall -Wextra -Werror -fsanitize=address,undefined ...")
    suites = [
        ("test_crc16", ["crc16.c", "tests/test_crc16.c"]),
        ("test_protocol", ["crc16.c", "protocol.c", "tests/test_protocol.c"]),
        ("test_parser", ["crc16.c", "protocol.c", "tests/test_parser.c"]),
        ("test_proto_io", ["crc16.c", "protocol.c", "proto_io.c", "tests/test_proto_io.c"]),
        ("test_proto_txn", ["proto_txn.c", "tests/test_proto_txn.c"]),
        ("test_proto_diag", ["crc16.c", "protocol.c", "proto_diag.c", "tests/test_proto_diag.c"]),
    ]
    for name, srcs in suites:
        out_bin = str(ROOT / "build-asan" / name)
        cmd = [
            "gcc",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-g",
            "-O1",
            "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined",
            "-I.",
            *srcs,
            "-o",
            out_bin,
        ]
        run_cmd(cmd)
        res = run_cmd([out_bin])
        last_line = res.stdout.strip().splitlines()[-1] if res.stdout.strip() else "ok"
        print(f"      PASS {name}: {last_line}")


FIXTURE_EXPECT = [
    ("01_normal_multi.bin", {"rx": 39, "valid_frames": 3, "garbage_bytes": 0, "bad_ver_errors": 0, "bad_len_errors": 0, "crc_errors": 0, "truncated_frames": 0}),
    ("02_fragmented.bin", {"rx": 30, "valid_frames": 2, "garbage_bytes": 0, "bad_ver_errors": 0, "bad_len_errors": 0, "crc_errors": 0, "truncated_frames": 0}),
    ("03_garbage_badcrc_recover.bin", {"rx": 37, "valid_frames": 1, "garbage_bytes": 7, "bad_ver_errors": 0, "bad_len_errors": 0, "crc_errors": 1, "truncated_frames": 0}),
    ("04_bad_ver_and_len.bin", {"rx": 29, "valid_frames": 1, "garbage_bytes": 0, "bad_ver_errors": 1, "bad_len_errors": 1, "crc_errors": 0, "truncated_frames": 0}),
    ("05_truncated_tail.bin", {"rx": 24, "valid_frames": 1, "garbage_bytes": 0, "bad_ver_errors": 0, "bad_len_errors": 0, "crc_errors": 0, "truncated_frames": 1}),
]


def step_3_offline_replay(bin_path, tmpdir):
    print("[3/8] Offline --replay across 5 fixtures (chunk=1, 3, 64) under ASan/UBSan ...")
    for fname, exp in FIXTURE_EXPECT:
        fpath = str(ROOT / "tests" / "fixtures" / fname)
        for chunk in (1, 3, 64):
            rep_path = str(tmpdir / f"replay_{fname}_{chunk}.json")
            run_cmd([str(bin_path), "--replay", fpath, "--replay-chunk", str(chunk), "--report", rep_path])
            data = json.loads(Path(rep_path).read_text())
            assert_eq(data["mode"], "replay", f"{fname} mode")
            assert_eq(data["bytes"]["rx"], exp["rx"], f"{fname} rx")
            for k in ("valid_frames", "garbage_bytes", "bad_ver_errors", "bad_len_errors", "crc_errors", "truncated_frames"):
                assert_eq(data["parser"][k], exp[k], f"{fname} chunk={chunk} parser.{k}")
    print("      PASS (15/15 fixture-chunk replays exact)")


def step_4_pty_fixtures_and_save_raw(bin_path, tmpdir):
    print("[4/8] Live PTY fixtures (01..05) + --save-raw -> --replay equivalence ...")
    for fname, exp in FIXTURE_EXPECT:
        raw_bytes = (ROOT / "tests" / "fixtures" / fname).read_bytes()
        save_path = str(tmpdir / f"captured_{fname}")
        live_rep = str(tmpdir / f"live_{fname}.json")
        re_rep = str(tmpdir / f"re_{fname}.json")

        master_fd, slave_fd, slave_path = open_raw_pty_pair()
        try:
            proc = subprocess.Popen(
                [str(bin_path), "-p", slave_path, "-m", "-n", "-t", "--proto", "-i", "2",
                 "--save-raw", save_path, "--report", live_rep],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            time.sleep(0.12)
            if fname == "02_fragmented.bin":
                for i in range(0, len(raw_bytes), 3):
                    responder.write_all(master_fd, raw_bytes[i : i + 3])
                    time.sleep(0.03)
            else:
                responder.write_all(master_fd, raw_bytes)
            time.sleep(0.1)
            # Close master to trigger clean POLLHUP immediately after bytes are delivered
            os.close(master_fd)
            master_fd = -1
            out, err = proc.communicate(timeout=5)
            assert_eq(proc.returncode, 0, f"live {fname} rc (stderr={err})")
        finally:
            if master_fd >= 0:
                os.close(master_fd)
            os.close(slave_fd)

        assert_eq(Path(save_path).read_bytes(), raw_bytes, f"{fname} --save-raw byte equality")
        live_data = json.loads(Path(live_rep).read_text())
        assert_eq(live_data["bytes"]["rx"], exp["rx"], f"live {fname} rx")
        for k in ("valid_frames", "garbage_bytes", "bad_ver_errors", "bad_len_errors", "crc_errors", "truncated_frames"):
            assert_eq(live_data["parser"][k], exp[k], f"live {fname} parser.{k}")

        # Replay the captured raw file and verify identical parser stats
        run_cmd([str(bin_path), "--replay", save_path, "--replay-chunk", "5", "--report", re_rep])
        re_data = json.loads(Path(re_rep).read_text())
        assert_eq(re_data["parser"], live_data["parser"], f"{fname} live vs replay parser parity")
    print("      PASS (5/5 PTY fixtures + byte-exact raw capture & replay)")


def step_5_proto_req_mixed_diag(bin_path, tmpdir):
    print("[5/8] Live PTY --proto-req mixed_diag (normal/timeout/late/dup/unexpected/faults) under ASan/UBSan ...")
    rep_path = str(tmpdir / "mixed_diag.json")
    raw_path = str(tmpdir / "mixed_diag.raw")
    re_path = str(tmpdir / "mixed_diag_replay.json")

    master_fd, slave_fd, slave_path = open_raw_pty_pair()
    err_holder = []

    def peer_thread():
        try:
            responder.run_responder(master_fd, "mixed_diag", timeout_s=8.0)
        except Exception as exc:  # pragma: no cover
            err_holder.append(exc)

    t = threading.Thread(target=peer_thread, daemon=True)
    t.start()
    try:
        res = run_cmd(
            [
                str(bin_path),
                "-p", slave_path,
                "-m", "-n",
                "--proto-req",
                "--rsp-timeout", "250",
                "--req-count", "6",
                "-a", "50",
                "--save-raw", raw_path,
                "--report", rep_path,
            ],
            timeout=10,
        )
    finally:
        os.close(master_fd)
        t.join(timeout=2)
        os.close(slave_fd)

    if err_holder:
        raise RuntimeError(f"Responder thread failed: {err_holder[0]}")

    data = json.loads(Path(rep_path).read_text())
    assert_eq(data["mode"], "request_response", "mixed_diag mode")
    assert_eq(data["exit_reason"], "req_count_done", "mixed_diag exit_reason")
    assert_eq(data["txn_enabled"], True, "mixed_diag txn_enabled")

    txn = data["txn"]
    assert_eq(txn["requests_sent"], 6, "txn.requests_sent")
    assert_eq(txn["responses_matched"], 4, "txn.responses_matched")
    assert_eq(txn["timeouts"], 2, "txn.timeouts")
    assert_eq(txn["late_responses"], 1, "txn.late_responses")
    assert_eq(txn["duplicate_responses"], 1, "txn.duplicate_responses")
    assert_eq(txn["unexpected_responses"], 1, "txn.unexpected_responses")
    if txn["last_rtt_ms"] < 0 or txn["max_rtt_ms"] < txn["last_rtt_ms"]:
        raise AssertionError(f"Invalid RTT stats: {txn}")

    parser = data["parser"]
    assert_eq(parser["valid_frames"], 7, "parser.valid_frames")
    assert_eq(parser["garbage_bytes"], 4, "parser.garbage_bytes")
    assert_eq(parser["crc_errors"], 1, "parser.crc_errors")
    assert_eq(parser["bad_ver_errors"], 1, "parser.bad_ver_errors")
    assert_eq(parser["bad_len_errors"], 1, "parser.bad_len_errors")
    assert_eq(parser["truncated_frames"], 0, "parser.truncated_frames")

    # Verify offline replay of captured raw stream reproduces exact parser counts
    run_cmd([str(bin_path), "--replay", raw_path, "--replay-chunk", "3", "--report", re_path])
    re_data = json.loads(Path(re_path).read_text())
    assert_eq(re_data["parser"], parser, "mixed_diag live vs replay parser parity")

    print(
        f"      PASS (req=6, matched=4, timeouts=2, late=1, dup=1, unexpected=1, "
        f"crc_err=1, bad_ver=1, bad_len=1, garbage=4, max_rtt={txn['max_rtt_ms']}ms)"
    )


def step_6_disconnect_and_sigint(bin_path, tmpdir):
    print("[6/8] Peer disconnect (POLLHUP) & SIGINT clean exit + leak check under ASan/UBSan ...")
    # 6a. Peer disconnect while WAITING_RSP
    rep_hup = str(tmpdir / "disconnect.json")
    master_fd, slave_fd, slave_path = open_raw_pty_pair()

    def hup_peer():
        responder.run_responder(master_fd, "disconnect", timeout_s=5.0)
        os.close(master_fd)

    t = threading.Thread(target=hup_peer, daemon=True)
    t.start()
    t0 = time.monotonic()
    try:
        res = run_cmd(
            [
                str(bin_path),
                "-p", slave_path,
                "-m", "-n",
                "--proto-req",
                "--rsp-timeout", "2000",
                "--req-count", "5",
                "-a", "30",
                "--report", rep_hup,
            ],
            timeout=5,
        )
        elapsed_ms = (time.monotonic() - t0) * 1000.0
    finally:
        t.join(timeout=2)
        os.close(slave_fd)

    hup_data = json.loads(Path(rep_hup).read_text())
    assert_eq(hup_data["exit_reason"], "peer_hangup", "disconnect exit_reason")
    assert_eq(hup_data["txn"]["responses_matched"], 1, "disconnect matched seq=0 before hangup")
    if elapsed_ms > 1000:
        raise AssertionError(f"disconnect took too long ({elapsed_ms:.1f} ms), expected prompt POLLHUP exit")

    # 6b. SIGINT clean exit
    rep_int = str(tmpdir / "sigint.json")
    master_fd, slave_fd, slave_path = open_raw_pty_pair()
    try:
        proc = subprocess.Popen(
            [
                str(bin_path),
                "-p", slave_path,
                "-m", "-n",
                "--proto-req",
                "--rsp-timeout", "5000",
                "--report", rep_int,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(0.25)
        proc.send_signal(signal.SIGINT)
        out, err = proc.communicate(timeout=3)
        assert_eq(proc.returncode, 0, f"SIGINT rc (stderr={err})")
    finally:
        os.close(master_fd)
        os.close(slave_fd)

    int_data = json.loads(Path(rep_int).read_text())
    assert_eq(int_data["exit_reason"], "sigint", "SIGINT exit_reason")
    assert_eq(int_data["io"]["poll_eintr"] >= 1, True, "SIGINT interrupted poll()")
    print(f"      PASS (POLLHUP exited in {elapsed_ms:.0f}ms; SIGINT rc=0, poll_eintr={int_data['io']['poll_eintr']})")


def step_7_strace_no_busywait(std_bin):
    print("[7/8] strace -c busy-wait verification on --proto-req ...")
    if shutil.which("strace") is None:
        print("      SKIP (strace not installed)")
        return
    master_fd, slave_fd, slave_path = open_raw_pty_pair()
    try:
        # Send 2 requests with 300ms timeout & 100ms delay against silent peer (~700ms total)
        res = run_cmd(
            [
                "strace", "-c",
                str(std_bin),
                "-p", slave_path,
                "-m", "-n",
                "--proto-req",
                "--rsp-timeout", "300",
                "--req-count", "2",
                "-a", "100",
            ],
            timeout=10,
        )
    finally:
        os.close(master_fd)
        os.close(slave_fd)

    # Parse poll/ppoll call count from strace -c stderr table
    poll_calls = 0
    for line in res.stderr.splitlines():
        m = re.match(r"^\s*[\d.]+\s+[\d.]+\s+\d+\s+(\d+)\s+(?:\d+\s+)?p?poll\s*$", line)
        if m:
            poll_calls += int(m.group(1))
    if poll_calls == 0 or poll_calls > 30:
        raise AssertionError(f"Unexpected poll call count={poll_calls}\n{res.stderr}")
    print(f"      PASS (2 silent-timeout requests over ~700ms used only {poll_calls} poll() calls, zero busy-wait)")


def step_8_upstream_compat(std_bin):
    print("[8/8] Monotonic -o/-i accuracy (--proto -a 400 -o 1) + upstream default mode compatibility ...")
    # 8a. Verify --proto fixes upstream's whole-second truncation bug (-a 400 -o 1 always sends >= 2 frames)
    for trial in range(3):
        master_fd, slave_fd, slave_path = open_raw_pty_pair()
        try:
            res = run_cmd(
                [str(std_bin), "-p", slave_path, "-m", "-n", "-r", "--proto", "-a", "400", "-o", "1"],
                timeout=5,
            )
        finally:
            os.close(master_fd)
            os.close(slave_fd)
        m_frames = re.search(r"proto io: tx_frames=(\d+)", res.stdout)
        if not m_frames or int(m_frames.group(1)) < 2:
            raise AssertionError(f"Monotonic -o 1 -a 400 trial {trial} failed:\n{res.stdout}")
        time.sleep(0.17)  # shift sub-second start phase across trials

    # 8b. Upstream default non---proto mode compatibility (matches docs/v1-regression.md section 5)
    socat_proc, pts_rx, pts_tx = start_socat_pair()
    try:
        rx_proc = subprocess.Popen(
            [str(std_bin), "-p", pts_rx, "-b", "115200", "-m", "-n", "-t", "-i", "3"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(0.15)
        tx_res = run_cmd(
            [str(std_bin), "-p", pts_tx, "-b", "115200", "-m", "-n", "-r", "-w", "64", "-a", "400", "-o", "2"],
            timeout=10,
        )
        rx_out, rx_err = rx_proc.communicate(timeout=10)
        assert_eq(rx_proc.returncode, 0, f"upstream rx rc (stderr={rx_err})")
        m_tx = re.search(r"tx=(\d+)", tx_res.stdout)
        m_rx = re.search(r"rx=(\d+), tx=\d+, rx err=(\d+)", rx_out)
        if not m_tx or not m_rx:
            raise AssertionError(f"Missing stats in upstream output:\nTX:\n{tx_res.stdout}\nRX:\n{rx_out}")
        tx_bytes = int(m_tx.group(1))
        rx_bytes = int(m_rx.group(1))
        rx_errs = int(m_rx.group(2))
        assert_eq(tx_bytes > 0, True, "upstream tx_bytes > 0")
        assert_eq(rx_bytes, tx_bytes, "upstream rx == tx")
        assert_eq(rx_errs, 0, "upstream rx err == 0")
        print(f"      PASS (monotonic --proto -o 1 -a 400: 3/3 >=2 frames; upstream default tx={tx_bytes}, rx={rx_bytes}, rx_err=0)")
    finally:
        stop_proc(socat_proc)


def main():
    std_bin = ROOT / "build" / "linux-serial-test"
    asan_bin = ROOT / "build-asan" / "linux-serial-test"

    with tempfile.TemporaryDirectory(prefix="lst_reg_") as td:
        tmpdir = Path(td)
        step_1_build()
        step_2_unit_tests()
        step_3_offline_replay(asan_bin, tmpdir)
        step_4_pty_fixtures_and_save_raw(asan_bin, tmpdir)
        step_5_proto_req_mixed_diag(asan_bin, tmpdir)
        step_6_disconnect_and_sigint(asan_bin, tmpdir)
        step_7_strace_no_busywait(std_bin)
        step_8_upstream_compat(std_bin)

    print("\n=== ALL 8 REGRESSION STAGES PASSED (0 failures, ASan+UBSan clean) ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
