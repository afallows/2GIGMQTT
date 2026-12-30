#!/usr/bin/env python3
"""Inspect GC2 panel <-> monitoring-backend traffic from Tera Term console logs.

The GC2's debug console logs every byte the panel exchanges with its cellular
modem: AT commands as text ("uart_gsm_send:  TX:  AT...", "print_buffer:  RX:")
and the backend data stream as hex ("uart_gsm_send:  TX: [hex] ...",
"radio_modem_task:  RX: [hex] ..."). While the modem is in online data mode
(AT#SO / CONNECT) that hex stream is the payload of the UDP socket the panel
opened with AT#SD, so it is exactly what travels to and from the server.

This tool reassembles both directions into frames and reports framing,
acknowledgement pairing, retries, socket sessions and modem health. It never
decrypts anything: encrypted frames are reported by size and sequence only.

Usage:
    python tools/gc2_modem_inspector.py logs/gc2-72h-*.log
    python tools/gc2_modem_inspector.py LOG --frames      # every frame
    python tools/gc2_modem_inspector.py LOG --at          # AT transcript
    python tools/gc2_modem_inspector.py LOG --csv out.csv # frames as CSV
"""

from __future__ import annotations

import argparse
import csv
import re
import statistics
import sys
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from datetime import datetime
from typing import Iterable

# --------------------------------------------------------------------------
# Wire format. Keep every framing rule here so it can be corrected in one
# place as the firmware analysis firms up.
#
#   7D | L | body (L+1 wire bytes, escaped) |
#   unescaped body = payload ... checksum(last byte)
#
# - 0x7D starts a frame and never appears inside one.
# - 0x7C escapes the following byte: 7C xx -> xx ^ 0xFF (7C 82 -> 7D,
#   7C 83 -> 7C).
# - L counts the escaped wire bytes after it, minus one.
# - Plain frames: checksum = (len(payload) + sum(payload)) & 0xFF over the
#   unescaped bytes, appended last (and escaped like any other byte).
# - Encrypted frames: plaintext header (class byte, sequence number) followed
#   by AES-CBC ciphertext in 16-byte blocks and no checksum of their own.
#
# Confirmed against the V1.19.4 (build 18616) encoder/decoder and every plain
# frame in the captures; message-code names beyond ACK are provisional.
# --------------------------------------------------------------------------
FRAME_START = 0x7D
ESCAPE = 0x7C

# payload[0]: frame class.
CLASS_PLAIN = 0x00
ENCRYPTED_CLASSES = {0xA0: "encrypted", 0x20: "encrypted-legacy"}

# payload[1] of plain frames: channel / direction tag.
CHANNELS = {0x55: "panel->server", 0x50: "server->panel", 0x1C: "server control"}

# payload[2] of plain frames: message code (names are provisional).
PLAIN_CODES = {
    0x03: "event",
    0x05: "msg-05",
    0x06: "ack",
}

LOG_LINE = re.compile(
    r"^(?:\[(?P<wall>\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\] )?"
    r"(?:\[(?P<uptime>[\d:.]+)\] +)?(?P<rest>.*)$"
)
HEX_CHUNK = re.compile(
    r"(?:uart_gsm_send|radio_modem_task):\s+(?P<dir>TX|RX): \[hex\] (?P<hex>[0-9A-Fa-f]+)"
)
AT_TX = re.compile(r"uart_gsm_send:\s+TX:\s{2}(?P<cmd>.+?)\.?\s*$")
AT_RX = re.compile(r"print_buffer:\s+RX:\s{2}(?P<resp>.+?)\s*$")
SOCKET_DIAL = re.compile(
    r'AT#SD=(?P<conn>\d+),(?P<proto>\d+),(?P<rport>\d+),"(?P<host>[^"]+)",'
    r"(?P<closure>\d+),(?P<lport>\d+),(?P<mode>\d+)"
)
CSQ = re.compile(r"\+CSQ: (?P<rssi>\d+),(?P<ber>\d+)")
CGREG = re.compile(r"\+CGREG: (?:\d+,)?(?P<stat>\d+)")
MONI = re.compile(r"#MONI: (?P<op>\S+).*?RSCP:(?P<rscp>-?\d+).*?EcIo:(?P<ecio>-?[\d.]+)")
BOOT = re.compile(r"\[0:00:00\.00\]\s+main:\s+sensor_hardware detected")

REG_STATES = {0: "not registered", 1: "home", 2: "searching", 3: "denied",
              4: "unknown", 5: "roaming"}


@dataclass
class Stamp:
    wall: datetime | None
    uptime: str | None
    line: int
    source: str

    def text(self) -> str:
        if self.wall:
            return self.wall.strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
        return f"[{self.uptime}]" if self.uptime else f"line {self.line}"


@dataclass
class Frame:
    direction: str            # TX = panel->modem->server, RX = server->panel
    stamp: Stamp
    wire: bytes
    payload: bytes
    checksum: int | None
    checksum_ok: bool | None  # None = not checkable (encrypted)
    kind: str
    seq: int | None
    detail: str = ""
    acked_by: "Frame | None" = None
    ack_latency: float | None = None


@dataclass
class Session:
    stamp: Stamp
    host: str
    rport: int
    lport: int
    proto: str
    resumes: int = 0
    connects: int = 0
    no_carrier: int = 0


@dataclass
class Capture:
    frames: list[Frame] = field(default_factory=list)
    at_log: list[tuple[Stamp, str, str]] = field(default_factory=list)
    sessions: list[Session] = field(default_factory=list)
    boots: list[Stamp] = field(default_factory=list)
    csq: list[tuple[Stamp, int]] = field(default_factory=list)
    reg: Counter = field(default_factory=Counter)
    moni: Counter = field(default_factory=Counter)
    stray_bytes: Counter = field(default_factory=Counter)
    text_in_stream: Counter = field(default_factory=Counter)


def parse_wall(text: str | None) -> datetime | None:
    if not text:
        return None
    try:
        return datetime.strptime(text, "%Y-%m-%d %H:%M:%S.%f")
    except ValueError:
        return None


def unescape(body: bytes) -> bytes | None:
    out = bytearray()
    i = 0
    while i < len(body):
        value = body[i]
        if value == ESCAPE:
            if i + 1 >= len(body):
                return None
            out.append(body[i + 1] ^ 0xFF)
            i += 2
        else:
            out.append(value)
            i += 1
    return bytes(out)


def decode_frame(direction: str, stamp: Stamp, wire: bytes) -> Frame:
    body = unescape(wire[2:]) or b""
    payload, checksum = body[:-1], (body[-1] if body else None)
    kind, seq, detail, checksum_ok = "unknown", None, "", None

    if body and body[0] in ENCRYPTED_CLASSES:
        # No checksum: the last byte belongs to the ciphertext.
        payload, checksum = body, None
        kind = ENCRYPTED_CLASSES[body[0]]
        seq = body[1] if len(body) > 1 else None
        size = len(body) - 2
        detail = f"{size} encrypted bytes" + ("" if size % 16 == 0 else " (not a 16-byte multiple)")
    elif len(payload) >= 3 and payload[0] == CLASS_PLAIN:
        checksum_ok = (len(payload) + sum(payload)) & 0xFF == checksum
        channel = CHANNELS.get(payload[1], f"chan {payload[1]:02X}")
        code = payload[2]
        # Message codes apply to the 0x55/0x50 channels; 0x1C carries its own
        # (undecoded) control messages.
        kind = ("control" if payload[1] == 0x1C
                else PLAIN_CODES.get(code, f"code {code:02X}"))
        if code in (0x05, 0x06) and len(payload) >= 4:
            seq = payload[3]
        detail = f"{channel}; data {payload[3:].hex(' ')}" if len(payload) > 3 else channel
    elif payload and payload[0] == CLASS_PLAIN:
        checksum_ok = (len(payload) + sum(payload)) & 0xFF == checksum
        kind = f"plain {payload.hex(' ')}"

    return Frame(direction, stamp, wire, payload, checksum, checksum_ok, kind, seq, detail)


def split_frames(direction: str, chunks: list[tuple[Stamp, bytes]],
                 capture: Capture) -> list[Frame]:
    """Reassemble a direction's hex chunks and cut them into frames."""
    data = bytearray()
    owners: list[Stamp] = []
    for stamp, chunk in chunks:
        data.extend(chunk)
        owners.extend([stamp] * len(chunk))

    frames: list[Frame] = []
    i = 0
    while i < len(data):
        if data[i] != FRAME_START:
            # Bytes outside frames: modem result codes (CONNECT, OK...) or
            # fragments of a frame whose start was not logged.
            j = i
            while j < len(data) and data[j] != FRAME_START:
                j += 1
            text = bytes(data[i:j])
            printable = text.replace(b"\r", b"").replace(b"\n", b"")
            if printable and all(32 <= b < 127 for b in printable):
                for token in re.split(rb"[\r\n]+", text):
                    if token:
                        capture.text_in_stream[(direction, token.decode())] += 1
            else:
                capture.stray_bytes[direction] += j - i
            i = j
            continue
        if i + 1 >= len(data):
            break
        length = data[i + 1]
        end = i + 2 + length + 1
        if end > len(data) or FRAME_START in data[i + 2:end]:
            capture.stray_bytes[direction] += 1
            i += 1
            continue
        frames.append(decode_frame(direction, owners[i], bytes(data[i:end])))
        i = end
    return frames


def read_logs(paths: Iterable[str]) -> Capture:
    capture = Capture()
    chunks: dict[str, list[tuple[Stamp, bytes]]] = defaultdict(list)
    session: Session | None = None

    for path in paths:
        with open(path, encoding="latin-1") as handle:
            for number, raw in enumerate(handle, 1):
                match = LOG_LINE.match(raw.rstrip("\r\n"))
                if not match:
                    continue
                rest = match.group("rest")
                stamp = Stamp(parse_wall(match.group("wall")), match.group("uptime"),
                              number, path)

                if BOOT.search(raw):
                    capture.boots.append(stamp)

                hex_match = HEX_CHUNK.search(rest)
                if hex_match:
                    try:
                        chunks[hex_match.group("dir")].append(
                            (stamp, bytes.fromhex(hex_match.group("hex"))))
                    except ValueError:
                        pass
                    continue

                tx = AT_TX.search(rest)
                if tx and tx.group("cmd").upper().startswith("AT"):
                    cmd = tx.group("cmd")
                    capture.at_log.append((stamp, "TX", cmd))
                    dial = SOCKET_DIAL.search(cmd)
                    if dial:
                        session = Session(
                            stamp, dial.group("host"), int(dial.group("rport")),
                            int(dial.group("lport")),
                            "UDP" if dial.group("proto") == "1" else "TCP")
                        capture.sessions.append(session)
                    elif session and cmd.startswith("AT#SO="):
                        session.resumes += 1
                    continue

                rx = AT_RX.search(rest)
                if rx:
                    resp = rx.group("resp")
                    capture.at_log.append((stamp, "RX", resp))
                    if session and resp == "CONNECT":
                        session.connects += 1
                    elif session and resp == "NO CARRIER":
                        session.no_carrier += 1
                    if (m := CSQ.search(resp)) and int(m.group("rssi")) != 99:
                        capture.csq.append((stamp, int(m.group("rssi"))))
                    if m := CGREG.search(resp):
                        capture.reg[REG_STATES.get(int(m.group("stat")), m.group("stat"))] += 1
                    if m := MONI.search(resp):
                        if m.group("rscp") != "255":
                            capture.moni[(m.group("op"), int(m.group("rscp")),
                                          float(m.group("ecio")))] += 1

    for direction in ("TX", "RX"):
        capture.frames.extend(split_frames(direction, chunks[direction], capture))
    capture.frames.sort(key=lambda f: (f.stamp.source, f.stamp.line))
    pair_acks(capture.frames)
    return capture


def pair_acks(frames: list[Frame]) -> None:
    """Match each encrypted frame to the next ACK from the other side."""
    pending: dict[tuple[str, int], Frame] = {}
    for frame in frames:
        if frame.kind == "encrypted" and frame.seq is not None:
            pending[(frame.direction, frame.seq)] = frame
        elif frame.kind == "ack" and frame.seq is not None:
            other = "RX" if frame.direction == "TX" else "TX"
            original = pending.pop((other, frame.seq), None)
            if original:
                original.acked_by = frame
                if original.stamp.wall and frame.stamp.wall:
                    original.ack_latency = (frame.stamp.wall - original.stamp.wall).total_seconds()


def dbm_from_csq(rssi: int) -> int:
    return -113 + 2 * rssi


def pct(values: list[float], q: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(q * (len(ordered) - 1) + 0.5))]


def report(capture: Capture) -> None:
    frames = capture.frames
    walls = [f.stamp.wall for f in frames if f.stamp.wall]
    print("GC2 backend link inspection")
    print("=" * 60)
    if walls:
        span = max(walls) - min(walls)
        print(f"Span: {min(walls):%Y-%m-%d %H:%M} -> {max(walls):%Y-%m-%d %H:%M} ({span})")
    print(f"Panel boots seen: {len(capture.boots)}")

    print("\nSockets")
    if not capture.sessions:
        print("  no AT#SD socket dial in these logs")
    for s in capture.sessions:
        print(f"  {s.stamp.text()}  {s.proto} {s.host}:{s.rport} (local {s.lport})  "
              f"resumes {s.resumes}, CONNECT {s.connects}, NO CARRIER {s.no_carrier}")

    print("\nFrames")
    by_kind = Counter((f.direction, f.kind) for f in frames)
    for (direction, kind), count in sorted(by_kind.items()):
        arrow = "panel->server" if direction == "TX" else "server->panel"
        print(f"  {arrow:14} {kind:16} {count:6}")
    plain = [f for f in frames if f.checksum_ok is not None]
    bad = [f for f in plain if not f.checksum_ok]
    print(f"  plain-frame checksums: {len(plain) - len(bad)} ok, {len(bad)} bad")
    stray = sum(capture.stray_bytes.values())
    if stray:
        print(f"  bytes outside any frame (unlogged fragments): {dict(capture.stray_bytes)}")
    if capture.text_in_stream:
        top = ", ".join(f"{d} {t!r}x{n}" for (d, t), n in capture.text_in_stream.most_common(5))
        print(f"  modem result codes inside the data stream: {top}")

    for direction, label in (("TX", "Uplink (panel->server)"), ("RX", "Downlink (server->panel)")):
        enc = [f for f in frames if f.direction == direction and f.kind == "encrypted"]
        legacy = [f for f in frames if f.direction == direction and f.kind == "encrypted-legacy"]
        if not enc and not legacy:
            continue
        if legacy:
            print(f"\n{label}: {len(legacy)} legacy-class (0x20) frames at session start "
                  "(not acknowledged with a plain ACK)")
        if not enc:
            continue
        acked = [f for f in enc if f.acked_by]
        lat = [f.ack_latency for f in acked if f.ack_latency is not None]
        print(f"\n{label}: {len(enc)} encrypted frames, {len(acked)} acknowledged "
              f"({100 * len(acked) / len(enc):.1f}%)")
        if lat:
            print(f"  ACK latency s: median {statistics.median(lat):.2f}, "
                  f"p95 {pct(lat, 0.95):.2f}, max {max(lat):.2f}")
        sizes = Counter(len(f.payload) - 2 for f in enc)
        print("  ciphertext sizes: " + ", ".join(f"{s}B x{n}" for s, n in sorted(sizes.items())))
        odd = sum(n for s, n in sizes.items() if s % 16)
        if odd:
            print(f"  {odd} frames are not a whole number of 16-byte blocks "
                  "(truncated in the log, or framing to recheck)")
        seqs = [f.seq for f in enc]
        repeats = sum(1 for a, b in zip(seqs, seqs[1:]) if a == b)
        print(f"  back-to-back repeated sequence numbers (retries): {repeats}")
        missing = [f for f in enc if not f.acked_by]
        for f in missing[:10]:
            print(f"  no ACK: {f.stamp.text()} seq {f.seq:02X} ({len(f.payload) - 2}B)")
        if len(missing) > 10:
            print(f"  ... {len(missing) - 10} more without ACK")

    print("\nCellular")
    if capture.reg:
        print("  +CGREG: " + ", ".join(f"{k} x{v}" for k, v in capture.reg.most_common()))
    if capture.csq:
        dbm = [dbm_from_csq(r) for _, r in capture.csq]
        print(f"  signal (+CSQ) dBm: min {min(dbm)}, median {statistics.median(dbm):.0f}, "
              f"max {max(dbm)}  ({len(dbm)} samples)")
    for (op, rscp, ecio), n in capture.moni.most_common(3):
        print(f"  #MONI {op}: RSCP {rscp} dBm, Ec/Io {ecio} dB  x{n}")


def print_frames(capture: Capture) -> None:
    for f in capture.frames:
        arrow = "->" if f.direction == "TX" else "<-"
        chk = {True: "ok", False: "BAD", None: "n/a"}[f.checksum_ok]
        seq = f"seq {f.seq:02X}" if f.seq is not None else "      "
        ack = ""
        if f.acked_by:
            ack = f"  acked {f.ack_latency:.2f}s" if f.ack_latency is not None else "  acked"
        print(f"{f.stamp.text():23} {arrow} {f.kind:16} {seq} chk {chk:3} {f.detail}{ack}")


def print_at(capture: Capture) -> None:
    for stamp, direction, text in capture.at_log:
        print(f"{stamp.text():23} {'>>' if direction == 'TX' else '<<'} {text}")


def write_csv(capture: Capture, path: str) -> None:
    with open(path, "w", newline="", encoding="utf-8") as handle:
        writer = csv.writer(handle)
        writer.writerow(["time", "uptime", "direction", "kind", "seq", "payload_len",
                         "checksum", "detail", "ack_latency_s", "wire_hex"])
        for f in capture.frames:
            writer.writerow([f.stamp.text(), f.stamp.uptime or "",
                             "panel->server" if f.direction == "TX" else "server->panel",
                             f.kind, "" if f.seq is None else f"{f.seq:02X}", len(f.payload),
                             {True: "ok", False: "bad", None: "n/a"}[f.checksum_ok],
                             f.detail, "" if f.ack_latency is None else f"{f.ack_latency:.3f}",
                             f.wire.hex()])


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("logs", nargs="+", help="Tera Term console capture(s)")
    parser.add_argument("--frames", action="store_true", help="list every frame")
    parser.add_argument("--at", action="store_true", help="print the AT command transcript")
    parser.add_argument("--csv", metavar="PATH", help="write frames to CSV")
    args = parser.parse_args(argv)

    capture = read_logs(args.logs)
    report(capture)
    if args.frames:
        print("\nFrame list\n" + "-" * 60)
        print_frames(capture)
    if args.at:
        print("\nAT transcript\n" + "-" * 60)
        print_at(capture)
    if args.csv:
        write_csv(capture, args.csv)
        print(f"\nWrote {len(capture.frames)} frames to {args.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
