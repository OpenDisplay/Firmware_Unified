#!/usr/bin/env python3
"""Check an OM6626 application image before it is flashed.

The ROM boots the app partition at flash offset 0x4000, mapped at LINK_BASE, and runs it in
place (XIP) only when vector-table word 10 holds XIP_FLAG; otherwise it copies the image to
SRAM first, which an image linked for flash does not survive. The app slot ends where the
staging area for a later over-the-air update begins.

Usage: om_image.py check IMAGE... | selftest
"""
import struct
import sys

LINK_BASE = 0x00404000
APP_MAX = 0x51000
RAM_BASE = 0x20000000
RAM_END = 0x20013EA0       # the SDK's __RAM_SIZE: the rest of SRAM belongs to the ROM
XIP_FLAG = 0x46533252      # "R2SF"


def check(data: bytes) -> list:
    """Every reason the image must not be flashed; empty when it may be."""
    if len(data) < 64:
        return ["image shorter than its vector table"]
    errs = []
    sp, reset = struct.unpack_from("<2I", data, 0)
    if not RAM_BASE < sp <= RAM_END:
        errs.append("initial SP outside RAM")
    if not reset & 1:
        errs.append("reset vector not Thumb")
    elif not LINK_BASE <= (reset & ~1) < LINK_BASE + len(data):
        errs.append("reset vector outside image")
    if struct.unpack_from("<I", data, 40)[0] != XIP_FLAG:
        errs.append("missing XIP flag (VT[10])")
    if len(data) > APP_MAX:
        errs.append(f"image larger than {APP_MAX:#x}")
    return errs


def _image(sp=0x20012000, reset=0x404101, xip=0x46533252, size=0x1000):
    vt = [sp, reset] + [0x404201] * 8 + [xip] + [0x404201] * 5
    data = struct.pack("<16I", *vt)
    return data + bytes(size - len(data))


def selftest_sp_outside_ram():
    assert check(_image(sp=0x20014000)) == ["initial SP outside RAM"]


def selftest_reset_not_thumb():
    assert check(_image(reset=0x404100)) == ["reset vector not Thumb"]


def selftest_reset_outside_image():
    assert check(_image(reset=0x300001)) == ["reset vector outside image"]


def selftest_missing_xip_flag():
    assert check(_image(xip=0)) == ["missing XIP flag (VT[10])"]


def selftest_too_large():
    assert check(_image(size=0x51001)) == ["image larger than 0x51000"]


def selftest_valid():
    assert check(_image()) == []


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


def main(argv: list) -> int:
    if argv == ["selftest"]:
        return selftest()
    if len(argv) < 2 or argv[0] != "check":
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    bad = 0
    for path in argv[1:]:
        data = open(path, "rb").read()
        errs = check(data)
        for e in errs:
            print(f"{path}: {e}", file=sys.stderr)
        if not errs:
            print(f"{path}: ok ({len(data):#x} of {APP_MAX:#x} bytes)")
        bad += bool(errs)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
