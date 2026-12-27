#!/usr/bin/env python3
"""Controllable PTY mock device responder for D13/D14 fault-injection tests.

Implements the exact binary frame protocol defined in docs/protocol.md:
  SOF(0xAA 0x55) | VER(0x01) | TYPE | SEQ | LEN(BE u16) | PAYLOAD | CRC16(CCITT-FALSE, BE u16)

Supports deterministic fault scenarios:
  - normal:     immediately answers every QUERY with a valid telemetry RESPONSE.
  - mixed_diag: scripted 6-request sequence covering matched, timeout, late (arriving
                during next in-flight request), duplicate, unexpected seq, garbage prefix,
                CRC error, bad version, bad length, and 3-byte fragmented RESPONSE.
  - disconnect: answers seq=0 cleanly, then disconnects once seq=1 arrives.
"""

import argparse
import os
import select
import struct
import sys
import termios
import time

SOF0 = 0xAA
SOF1 = 0x55
PROTO_VER = 0x01
TYPE_TELEMETRY = 0x01
TYPE_QUERY = 0x02
TYPE_RESPONSE = 0x03


def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def encode_telemetry(voltage_mv: int, current_ma: int, temp_deci_c: int) -> bytes:
    return struct.pack(">HHh", voltage_mv, current_ma, temp_deci_c)


def encode_frame(frame_type: int, seq: int, payload: bytes = b"", version: int = PROTO_VER) -> bytes:
    header = struct.pack(">BBBBBH", SOF0, SOF1, version, frame_type, seq, len(payload))
    crc = crc16_ccitt_false(header[2:] + payload)
    return header + payload + struct.pack(">H", crc)


def make_response(seq: int) -> bytes:
    payload = encode_telemetry(
        12000 + (seq % 10) * 50,
        1500 + (seq % 5) * 100,
        365 - (seq % 6) * 50,
    )
    return encode_frame(TYPE_RESPONSE, seq, payload)


class FrameStreamParser:
    """Minimal incremental parser used by the mock peer to extract incoming QUERY frames."""

    def __init__(self) -> None:
        self.buf = bytearray()

    def feed(self, data: bytes):
        self.buf.extend(data)
        frames = []
        while len(self.buf) >= 2:
            if self.buf[0] != SOF0:
                del self.buf[0]
                continue
            if self.buf[1] != SOF1:
                del self.buf[0]
                continue
            if len(self.buf) < 7:
                break
            ver = self.buf[2]
            ftype = self.buf[3]
            seq = self.buf[4]
            plen = struct.unpack(">H", self.buf[5:7])[0]
            if ver != PROTO_VER or plen > 256:
                del self.buf[0:2]
                continue
            total = 9 + plen
            if len(self.buf) < total:
                break
            raw = bytes(self.buf[:total])
            del self.buf[:total]
            calc = crc16_ccitt_false(raw[2 : 7 + plen])
            recv = struct.unpack(">H", raw[7 + plen : 9 + plen])[0]
            if calc == recv:
                frames.append((ftype, seq, raw[7 : 7 + plen]))
        return frames


def configure_raw_fd(fd: int) -> None:
    attrs = termios.tcgetattr(fd)
    # cfmakeraw equivalent
    attrs[0] &= ~(
        termios.IGNBRK
        | termios.BRKINT
        | termios.PARMRK
        | termios.ISTRIP
        | termios.INLCR
        | termios.IGNCR
        | termios.ICRNL
        | termios.IXON
    )
    attrs[1] &= ~termios.OPOST
    attrs[2] &= ~(termios.CSIZE | termios.PARENB)
    attrs[2] |= termios.CS8 | termios.CLOCAL | termios.CREAD
    attrs[3] &= ~(
        termios.ECHO
        | termios.ECHONL
        | termios.ICANON
        | termios.ISIG
        | termios.IEXTEN
    )
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    written = 0
    while written < len(view):
        n = os.write(fd, view[written:])
        if n <= 0:
            raise OSError("short/zero write on PTY")
        written += n


def run_responder(fd: int, scenario: str, timeout_s: float = 10.0) -> int:
    parser = FrameStreamParser()
    deadline = time.monotonic() + timeout_s
    delayed_seq1_frame = None
    handled = 0

    while time.monotonic() < deadline:
        rem = max(0.05, min(0.2, deadline - time.monotonic()))
        rlist, _, _ = select.select([fd], [], [], rem)
        if not rlist:
            continue
        try:
            chunk = os.read(fd, 1024)
        except OSError:
            break
        if not chunk:
            break

        for ftype, seq, _ in parser.feed(chunk):
            if ftype != TYPE_QUERY:
                continue
            handled += 1

            if scenario == "normal":
                time.sleep(0.015)
                write_all(fd, make_response(seq))

            elif scenario == "disconnect":
                if seq == 0:
                    time.sleep(0.015)
                    write_all(fd, make_response(0))
                else:
                    # Wait briefly then disconnect immediately so client observes POLLHUP while WAITING_RSP
                    time.sleep(0.02)
                    return handled

            elif scenario == "mixed_diag":
                if seq == 0:
                    # Normal fast matched response
                    time.sleep(0.02)
                    write_all(fd, make_response(0))
                elif seq == 1:
                    # Hold back seq=1 so it times out; deliver it once seq=2 is in-flight!
                    delayed_seq1_frame = make_response(1)
                elif seq == 2:
                    # 1) Deliver late seq=1 while client is WAITING_RSP for seq=2
                    if delayed_seq1_frame is not None:
                        write_all(fd, delayed_seq1_frame)
                        delayed_seq1_frame = None
                    # 2) Wait 20 ms, then deliver valid seq=2 + immediate duplicate seq=2
                    time.sleep(0.02)
                    rsp2 = make_response(2)
                    write_all(fd, rsp2 + rsp2)
                elif seq == 3:
                    # Garbage(4B) + Bad-CRC(seq=3) + Unexpected(seq=99) + Valid(seq=3)
                    garbage = bytes([0xDE, 0xAD, 0xAA, 0x33])
                    bad_crc = bytearray(make_response(3))
                    bad_crc[-1] ^= 0x01
                    unexpected = make_response(99)
                    valid3 = make_response(3)
                    write_all(fd, garbage + bytes(bad_crc) + unexpected)
                    time.sleep(0.015)
                    write_all(fd, valid3)
                elif seq == 4:
                    # Bad-VER frame header (7B) + Bad-LEN=257 frame header (7B), then silence -> timeout
                    bad_ver = bytes([SOF0, SOF1, 0x99, TYPE_RESPONSE, 4, 0x00, 0x00])
                    bad_len = bytes([SOF0, SOF1, PROTO_VER, TYPE_RESPONSE, 4, 0x01, 0x01])
                    write_all(fd, bad_ver + bad_len)
                elif seq == 5:
                    # Valid seq=5 fragmented into 3-byte chunks (5 chunks x 15 ms = 75 ms < 250 ms)
                    rsp5 = make_response(5)
                    for i in range(0, len(rsp5), 3):
                        write_all(fd, rsp5[i : i + 3])
                        time.sleep(0.015)
                    # Wait slightly for client to drain before exiting
                    time.sleep(0.08)
                    return handled
                else:
                    write_all(fd, make_response(seq))

    return handled


def main() -> int:
    ap = argparse.ArgumentParser(description="Controllable PTY mock responder for linux-serial-test")
    ap.add_argument("--port", required=True, help="PTY peer path (e.g. /dev/pts/4)")
    ap.add_argument("--scenario", choices=["normal", "mixed_diag", "disconnect"], default="mixed_diag")
    ap.add_argument("--timeout", type=float, default=10.0, help="Max runtime seconds")
    args = ap.parse_args()

    fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY)
    try:
        configure_raw_fd(fd)
        handled = run_responder(fd, args.scenario, args.timeout)
        print(f"[responder] scenario={args.scenario} handled_queries={handled}", flush=True)
    finally:
        os.close(fd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
