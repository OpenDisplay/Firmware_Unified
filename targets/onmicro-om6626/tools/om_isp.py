#!/usr/bin/env python3
"""UART ISP client for the OnMicro OM6626 ROM bootloader.

The protocol is OnMicro's OmBleIspStudio's, recovered from its Rev2.0.4 binary and checked on a
Kodak SlideTag. Only the commands below are ever sent; everything else the ROM understands
includes erase-all (0x00), close-SWD (0x10), read protection (0x11), encryption (0x12) and
unlock-erase (0x16), which this tool refuses by construction.

  link frames  sync 00 01 01; baud 00 05 03 <rate BE32>
  0x01         chip information
  0x02         read  [addr BE32][len BE32], len <= 0x400
  0x03         write [addr BE32][len BE32][data], len <= 0x400, inside the app slot only
  0x0C         declare a partition [type][addr BE32][size BE32]; the ROM writes the MBR entry
               once the whole partition has been streamed in the same session
  0x0D         register read  [0x20][addr BE32]
  0x0E         register write [0x20][addr BE32][value BE32], only the watchdog key

Framing: 10 02 | payload, 0x10 doubled | 10 03 | xor of the payload (doubled if 0x10).
Payload: [seq<<6 | 0x10 | len>>8][len & 0xFF][body] for a command, flags 0x00 for a link frame.

The ROM's watchdog ends an ISP session about 10 s after sync, so every session syncs, moves to
921600 baud and pauses the watchdog first. The MBR entry for the app is only written when the
declared partition is streamed whole in one session: a cut session leaves the chip in ISP mode,
and running flash-app again recovers it.

Usage: om_isp.py [--port P] info | read ADDR LEN OUT | backup OUT | flash-app IMAGE |
       verify IMAGE | selftest
"""
import argparse
import hashlib
import os
import sys
import time
from collections import deque

DLE, STX, ETX = 0x10, 0x02, 0x03

APP_BASE = 0x4000          # below: OPT, MBR, MBR backup, CPFT calibration
APP_MAX = 0x51000          # the app slot, 0x4000-0x54FFF
FLASH_SIZE = 0x100000
MAX_XFER = 0x400
WDT_STATUS = 0x400E0094
WDT_KEY = 0x400E00E8
WDT_PAUSE = 0x6666
PART_APP = 0x60
FAST_BAUD = 921600

OP_INFO, OP_READ, OP_WRITE, OP_PART, OP_REG_RD, OP_REG_WR = 0x01, 0x02, 0x03, 0x0C, 0x0D, 0x0E
ALLOWED = {OP_INFO, OP_READ, OP_WRITE, OP_PART, OP_REG_RD, OP_REG_WR}

NO_SYNC = "no sync: is BOOT on GND and was the adapter unplugged for at least 15 s?"


class IspError(Exception):
    pass


class ForbiddenOpcode(IspError):
    pass


class ForbiddenRange(IspError):
    pass


def frame(payload: bytes) -> bytes:
    out = bytearray([DLE, STX])
    x = 0
    for b in payload:
        out.append(b)
        x ^= b
        if b == DLE:
            out.append(DLE)
    out += bytes([DLE, ETX, x])
    if x == DLE:
        out.append(DLE)
    return bytes(out)


def unframe(stream: bytes) -> bytes:
    """The payload of the first complete frame in stream."""
    start = stream.find(bytes([DLE, STX]))
    if start < 0:
        raise IspError("no frame start")
    body, x, i = bytearray(), 0, start + 2
    while i < len(stream):
        b = stream[i]
        if b == DLE:
            nxt = stream[i + 1]
            if nxt == ETX:
                if stream[i + 2] != x:
                    raise IspError(f"checksum {stream[i + 2]:#04x} != {x:#04x}")
                return bytes(body)
            if nxt != DLE:
                raise IspError(f"bad escape 10 {nxt:02x}")
            i += 1
        body.append(b)
        x ^= b
        i += 1
    raise IspError("truncated frame")


def crc16_xmodem(data: bytes) -> int:
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def check_body(body: bytes) -> None:
    """Refuse anything outside the allow-list before it reaches the port."""
    op = body[0]
    if op not in ALLOWED:
        raise ForbiddenOpcode(f"opcode {op:#04x} is not sent by this tool")
    if op == OP_REG_WR:
        addr, value = int.from_bytes(body[2:6], "big"), int.from_bytes(body[6:10], "big")
        if len(body) != 10 or body[1] != 0x20 or addr != WDT_KEY or value != WDT_PAUSE:
            raise ForbiddenOpcode(f"register write {addr:#x}={value:#x} is not the watchdog pause")
    elif op == OP_WRITE:
        addr, n = int.from_bytes(body[1:5], "big"), int.from_bytes(body[5:9], "big")
        if n > MAX_XFER or addr < APP_BASE or addr + n > APP_BASE + APP_MAX:
            raise ForbiddenRange(f"write {addr:#x}+{n:#x} is outside the app slot")
    elif op == OP_PART:
        ptype, addr, size = body[1], int.from_bytes(body[2:6], "big"), int.from_bytes(body[6:10], "big")
        if ptype != PART_APP or addr != 0 or size > APP_MAX:
            raise ForbiddenRange(f"partition {ptype:#x} {addr:#x}+{size:#x} is not the app slot")
    elif op == OP_READ and int.from_bytes(body[5:9], "big") > MAX_XFER:
        raise ForbiddenRange("read longer than 0x400")


class Isp:
    def __init__(self, port):
        self.port = port
        self.seq = 0

    # -- framing over the port --
    def _send(self, payload: bytes) -> None:
        self.port.write(frame(payload))

    def _read_byte(self, deadline: float) -> int:
        while time.monotonic() < deadline:
            b = self.port.read(1)
            if b:
                return b[0]
        raise TimeoutError("no reply from the ROM")

    def _recv(self, timeout: float) -> bytes:
        deadline = time.monotonic() + timeout
        prev = None
        while True:
            b = self._read_byte(deadline)
            if prev == DLE and b == STX:
                break
            prev = b
        body, x = bytearray(), 0
        while True:
            b = self._read_byte(deadline)
            if b == DLE:
                b2 = self._read_byte(deadline)
                if b2 == ETX:
                    c = self._read_byte(deadline)
                    if c == DLE:
                        self._read_byte(deadline)
                    if c != x:
                        raise IspError(f"checksum {c:#04x} != {x:#04x}")
                    return bytes(body)
                if b2 != DLE:
                    raise IspError(f"bad escape 10 {b2:02x}")
            body.append(b)
            x ^= b

    def _send_command(self, body: bytes) -> None:
        check_body(body)
        n = len(body)
        self._send(bytes([((self.seq & 3) << 6) | 0x10 | ((n >> 8) & 7), n & 0xFF]) + body)
        self.seq += 1

    def _recv_reply(self, op: int, timeout: float) -> bytes:
        rep = self._recv(timeout)
        if ((rep[0] & 7) << 8 | rep[1]) != len(rep) - 2:
            raise IspError(f"reply length mismatch: {rep.hex(' ')}")
        if rep[2] != op:
            raise IspError(f"reply opcode {rep[2]:#04x} != {op:#04x}")
        return rep[2:]

    def command(self, body: bytes, timeout: float = 5.0) -> bytes:
        self._send_command(body)
        return self._recv_reply(body[0], timeout)

    # -- session --
    def sync(self, tries: int = 120) -> None:
        # Alternate the rates: an earlier session in this power-up leaves the ROM at FAST_BAUD.
        for i in range(tries):
            self.port.baudrate = (115200, FAST_BAUD)[i & 1]
            self.port.write(b"\xdb\xde")
            time.sleep(0.3)
            self.port.reset_input_buffer()
            self._send(b"\x00\x01\x01")
            try:
                if self._recv(0.2) == b"\x00\x01\x01":
                    return
            except (TimeoutError, IspError):
                pass
        raise IspError(NO_SYNC)

    def set_baud(self, rate: int) -> None:
        self._send(b"\x00\x05\x03" + rate.to_bytes(4, "big"))
        rep = self._recv(0.5)
        if len(rep) != 7:
            raise IspError(f"baud switch refused: {rep.hex(' ')}")
        time.sleep(0.3)
        self.port.baudrate = int.from_bytes(rep[3:7], "big")
        self.port.reset_input_buffer()
        self._send(b"\x00\x01\x01")
        if self._recv(0.5) != b"\x00\x01\x01":
            raise IspError("no resync after the baud switch")

    def reg_read(self, addr: int) -> int:
        r = self.command(bytes([OP_REG_RD, 0x20]) + addr.to_bytes(4, "big"), 2.0)
        return int.from_bytes(r[1:5], "big")

    def pause_watchdog(self) -> None:
        for _ in range(50):
            if self.reg_read(WDT_STATUS) & 1 == 0:
                break
            time.sleep(0.002)
        else:
            raise IspError("watchdog key register stays busy")
        self.command(bytes([OP_REG_WR, 0x20]) + WDT_KEY.to_bytes(4, "big") + WDT_PAUSE.to_bytes(4, "big"), 2.0)
        time.sleep(0.01)
        key = self.reg_read(WDT_KEY)
        if key != 0x66666666 and key & 0xFFFFF != WDT_PAUSE:
            raise IspError(f"watchdog pause did not take (key reads {key:#010x})")

    def open_session(self) -> None:
        self.sync()
        self.set_baud(FAST_BAUD)
        self.pause_watchdog()

    # -- operations --
    def chip_info(self) -> bytes:
        return self.command(bytes([OP_INFO, 0]) + (6_000_000).to_bytes(4, "big") + bytes(4), 5.0)

    def read(self, addr: int, n: int) -> bytes:
        out = bytearray()
        while len(out) < n:
            k = min(MAX_XFER, n - len(out))
            r = self.command(bytes([OP_READ]) + (addr + len(out)).to_bytes(4, "big") + k.to_bytes(4, "big"))
            got = int.from_bytes(r[1:5], "big", signed=True)
            if got <= 0:
                raise IspError(f"read at {addr + len(out):#x} failed ({got})")
            out += r[5:5 + got]
        return bytes(out)

    def write_partition(self, ptype: int, addr: int, data: bytes) -> None:
        """Declare the partition and stream it whole, two packets in flight."""
        body = bytes([OP_PART, ptype]) + addr.to_bytes(4, "big") + len(data).to_bytes(4, "big")
        check_body(body)
        r = self.command(body)
        base = int.from_bytes(r[1:5], "big", signed=True)
        if base != APP_BASE:
            raise IspError(f"ROM placed the partition at {base:#x}, expected {APP_BASE:#x}")
        pending = deque()
        for off in range(0, len(data), MAX_XFER):
            chunk = data[off:off + MAX_XFER]
            self._send_command(bytes([OP_WRITE]) + (base + off).to_bytes(4, "big")
                               + len(chunk).to_bytes(4, "big") + chunk)
            pending.append(off)
            while len(pending) >= 2:
                self._take_write(pending)
        while pending:
            self._take_write(pending)

    def _take_write(self, pending: deque) -> None:
        r = self._recv_reply(OP_WRITE, 3.0)
        if int.from_bytes(r[1:5], "big", signed=True) <= 0:
            raise IspError(f"write at app offset {pending[0]:#x} failed")
        pending.popleft()


def mbr_app_entry(isp: Isp) -> dict:
    e = isp.read(0x1000 + 0x17E, 16)
    return {"type": e[4], "crc": int.from_bytes(e[6:8], "little"),
            "lba": int.from_bytes(e[8:12], "little"), "len": int.from_bytes(e[12:16], "little")}


def verify_app(isp: Isp, data: bytes) -> list:
    errs = []
    back = isp.read(APP_BASE, len(data))
    if back != data:
        first = next(i for i in range(len(data)) if back[i] != data[i])
        errs.append(f"flash differs from the image at app offset {first:#x}")
    e = mbr_app_entry(isp)
    want = {"type": PART_APP, "lba": APP_BASE // 0x1000, "len": len(data), "crc": crc16_xmodem(data)}
    for k, v in want.items():
        if e[k] != v:
            errs.append(f"MBR app entry {k} is {e[k]:#x}, expected {v:#x}")
    return errs


def load_image(path: str) -> bytes:
    data = open(path, "rb").read()
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    try:
        import om_image
    except ImportError:
        raise IspError("om_image.py missing: cannot check the image, refusing to flash") from None
    errs = om_image.check(data)
    if errs:
        raise IspError("image refused: " + "; ".join(errs))
    return data


def open_port(name: str):
    import serial  # pyserial; imported here so selftest runs without it
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = name, 115200, 0.05
    s.rts = False
    s.dtr = False
    s.open()
    return s


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", default="/dev/cu.usbserial-0001")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("selftest")
    sub.add_parser("info")
    p = sub.add_parser("read")
    p.add_argument("addr", type=lambda v: int(v, 0))
    p.add_argument("len", type=lambda v: int(v, 0))
    p.add_argument("out")
    sub.add_parser("backup").add_argument("out")
    sub.add_parser("flash-app").add_argument("image")
    sub.add_parser("verify").add_argument("image")
    a = ap.parse_args(argv)
    if a.cmd == "selftest":
        return selftest()
    try:
        data = load_image(a.image) if a.cmd in ("flash-app", "verify") else None
        isp = Isp(open_port(a.port))
        isp.open_session()
        if a.cmd == "info":
            r = isp.chip_info()
            print(f"chip {r[1:5].hex(' ')}  flash id {r[6:9].hex(' ')}")
        elif a.cmd == "read":
            open(a.out, "wb").write(isp.read(a.addr, a.len))
            print(f"{a.len:#x} bytes from {a.addr:#x} -> {a.out}")
        elif a.cmd == "backup":
            t0 = time.monotonic()
            img = isp.read(0, FLASH_SIZE)
            open(a.out, "wb").write(img)
            digest = hashlib.sha256(img).hexdigest()
            open(a.out + ".sha256", "w").write(f"{digest}  {os.path.basename(a.out)}\n")
            print(f"backup {a.out} ({len(img):#x} bytes, {time.monotonic() - t0:.0f} s) sha256 {digest}")
        elif a.cmd == "flash-app":
            t0 = time.monotonic()
            isp.write_partition(PART_APP, 0, data)
            errs = verify_app(isp, data)
            if errs:
                raise IspError("; ".join(errs))
            print(f"flashed {len(data):#x} bytes in {time.monotonic() - t0:.0f} s: verified, MBR entry 0x60 ok")
        elif a.cmd == "verify":
            errs = verify_app(isp, data)
            if errs:
                raise IspError("; ".join(errs))
            print("verify: image and MBR entry match")
    except (IspError, TimeoutError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


# ---------------------------------------------------------------------------------- selftest --

class FakePort:
    """A serial port that records what is written and answers every command frame with a
    successful reply carrying the same opcode."""

    def __init__(self, chip_baud=115200):
        self.written = bytearray()
        self.pending = bytearray()
        self.baudrate = 115200
        self.chip_baud = chip_baud

    def write(self, data):
        self.written += data
        if bytes([DLE, STX]) not in data or self.baudrate != self.chip_baud:
            return  # the wake bytes, or a rate the chip is not listening at
        body = unframe(bytes(data))
        if body == b"\x00\x01\x01":
            self.pending += frame(body)
        elif body[0] & 0x10:  # command frame: answer [opcode][status 0]
            rep = bytes([body[2]]) + bytes(4)
            self.pending += frame(bytes([body[0] & 0xC0 | 0x10, len(rep)]) + rep)

    def read(self, n=1):
        out, self.pending = bytes(self.pending[:n]), self.pending[n:]
        return out

    def reset_input_buffer(self):
        self.pending.clear()


def selftest_frame_escapes_dle():
    assert frame(b"\x10\x05") == bytes.fromhex("10 02 10 10 05 10 03 15")


def selftest_frame_doubles_dle_checksum():
    assert frame(b"\x11\x01").endswith(bytes.fromhex("10 03 10 10"))


def selftest_unframe_roundtrip():
    p = bytes(range(256))
    assert unframe(frame(p)) == p


def selftest_refuses_forbidden_opcodes():
    for op in (0x00, 0x10, 0x11, 0x12, 0x16, 0x95):
        port = FakePort()
        try:
            Isp(port).command(bytes([op]) + bytes(8), 0.1)
        except ForbiddenOpcode:
            pass
        else:
            raise AssertionError(f"opcode {op:#04x} was not refused")
        assert not port.written, f"opcode {op:#04x} reached the port"


def selftest_refuses_register_write_elsewhere():
    for addr, value in ((0x400E00E4, 0x6666), (0x400E00E8, 0x6667), (0x20000000, 0x6666)):
        port = FakePort()
        body = bytes([0x0E, 0x20]) + addr.to_bytes(4, "big") + value.to_bytes(4, "big")
        try:
            Isp(port).command(body, 0.1)
        except ForbiddenOpcode:
            pass
        else:
            raise AssertionError(f"register write {addr:#x}={value:#x} was not refused")
        assert not port.written


def selftest_refuses_write_outside_app():
    isp = Isp(FakePort())
    try:
        isp.write_partition(0x60, 0x0, bytes(APP_MAX + 1))
    except ForbiddenRange:
        pass
    else:
        raise AssertionError("oversized app was not refused")
    for addr in (0x0, 0x3FFC, 0xF9000, 0xF8FFE, 0xFE100):
        port = FakePort()
        body = bytes([0x03]) + addr.to_bytes(4, "big") + (4).to_bytes(4, "big") + bytes(4)
        try:
            Isp(port).command(body, 0.1)
        except ForbiddenRange:
            pass
        else:
            raise AssertionError(f"write at {addr:#x} was not refused")
        assert not port.written


def selftest_header_seq():
    port = FakePort()
    isp = Isp(port)
    for i in range(5):
        start = len(port.written)
        isp.command(bytes([0x0D, 0x20]) + (0x400E0094).to_bytes(4, "big"), 0.5)
        body = unframe(bytes(port.written[start:]))
        assert body[0] == ((i & 3) << 6) | 0x10 | (6 >> 8), f"header {body[0]:#04x} at {i}"
        assert body[1] == 6


def selftest_sync_finds_chip_left_at_fast_baud():
    # A previous session in the same power-up left the ROM at FAST_BAUD.
    port = FakePort(chip_baud=FAST_BAUD)
    Isp(port).sync(tries=4)
    assert port.baudrate == FAST_BAUD


SELFTESTS = [f for name, f in sorted(globals().items()) if name.startswith("selftest_")]


def selftest():
    failed = 0
    for t in SELFTESTS:
        try:
            t()
        except Exception as e:  # noqa: BLE001 - report every failure, keep going
            failed += 1
            print(f"FAIL {t.__name__}: {type(e).__name__}: {e}")
    print(f"selftest: {len(SELFTESTS) - failed} passed" + (f", {failed} failed" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
