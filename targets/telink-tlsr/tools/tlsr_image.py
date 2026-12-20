#!/usr/bin/env python3
"""Telink TLSR825x firmware images: seal a raw objcopy output, or check a sealed image.

A sealed image is what the ROM boots, what the legacy firmware's updater accepts and what
src/od_tlsr_ota.c verifies:

  offset 8     "KNLT"  (the byte at 8 is the ROM's boot flag)
  offset 0x18  u32 LE  total length of the sealed file
  body padded with 0xFF to a multiple of 16, then
  u32 LE       CRC-32 of everything before it, without the final inversion
               (zlib.crc32(body) ^ 0xFFFFFFFF), as Telink's tl_check_fw writes it

A boot-flag byte must also not appear at a multi-boot slot. The B85 ROM's fallback slots are
0x20000 and 0x40000 (the SDK's multi_boot_addr_e); an install erases sector 0 first, and if
power is cut then, a 0x4B at slot + 8 inside the image could be booted as an image of its own.

  tlsr_image.py seal  RAW OUT     write OUT from RAW
  tlsr_image.py seal-claim RAW OUT     seal with the stricter R13 budget
  tlsr_image.py check IMAGE...    verify each sealed image; exit 1 on any failure
  tlsr_image.py selftest          check the checks against synthetic images
"""
import struct
import sys
import zlib

MAX_IMAGE = 0x2D000  # src/od_tlsr_layout.h OD_TLSR_IMAGE_MAX
CLAIM_IMAGE_MAX = 182272
BOOT_FLAG = 0x4B
MULTI_BOOT_SLOTS = (0x20000, 0x40000)  # src/od_tlsr_layout.h OD_TLSR_MULTI_BOOT_A/B


def seal(raw: bytes) -> bytes:
    if raw[8:12] != b"KNLT":
        raise ValueError("no KNLT marker at offset 8: not a Telink B85 image")
    body = bytearray(raw)
    while len(body) % 16:
        body.append(0xFF)
    total = len(body) + 4
    struct.pack_into("<I", body, 0x18, total)
    crc = zlib.crc32(bytes(body)) ^ 0xFFFFFFFF
    return bytes(body) + struct.pack("<I", crc)


def check(img: bytes, claim=False) -> str:
    if len(img) < 0x40:
        return "too short"
    if img[8:12] != b"KNLT":
        return "no KNLT marker at offset 8"
    (size,) = struct.unpack_from("<I", img, 0x18)
    if size != len(img):
        return f"size field {size} != file length {len(img)}"
    if len(img) > MAX_IMAGE:
        return f"{len(img)} bytes exceeds the {MAX_IMAGE}-byte image cap"
    if claim and len(img) > CLAIM_IMAGE_MAX:
        return f"{len(img)} bytes exceeds the {CLAIM_IMAGE_MAX}-byte claim budget"
    (crc,) = struct.unpack_from("<I", img, len(img) - 4)
    want = zlib.crc32(img[:-4]) ^ 0xFFFFFFFF
    if crc != want:
        return f"CRC {crc:08x} != {want:08x}"
    for slot in MULTI_BOOT_SLOTS:
        if len(img) > slot + 8 and img[slot + 8] == BOOT_FLAG:
            return f"boot flag 0x{BOOT_FLAG:02X} at 0x{slot + 8:05X}, a multi-boot slot"
    return ""


def selftest() -> int:
    raw = bytearray(b"\x00" * 0x21000)
    raw[8:12] = b"KNLT"
    good = seal(bytes(raw))
    assert check(good) == "", check(good)
    raw[0x20008] = BOOT_FLAG
    assert "multi-boot" in check(seal(bytes(raw))), "flag at 0x20008 not caught"
    raw[0x20008] = BOOT_FLAG - 1
    assert check(seal(bytes(raw))) == ""
    short = bytearray(b"\x00" * 0x1000)
    short[8:12] = b"KNLT"
    assert check(seal(bytes(short))) == ""
    raw[0x20008] = 0
    raw.extend(bytes(CLAIM_IMAGE_MAX - len(raw)))
    assert check(seal(raw[:-16]), claim=True) == ""
    assert check(seal(raw)) == ""
    assert "claim budget" in check(seal(raw), claim=True)
    bad = bytearray(good)
    bad[100] ^= 1
    assert check(bytes(bad)).startswith("CRC")
    print("tlsr_image.py selftest: ok")
    return 0


def main(argv):
    if len(argv) == 4 and argv[1] in ("seal", "seal-claim"):
        raw = open(argv[2], "rb").read()
        out = seal(raw)
        err = check(out, claim=argv[1] == "seal-claim")
        if err:
            print(f"{argv[3]}: {err}", file=sys.stderr)
            return 1
        open(argv[3], "wb").write(out)
        cap = CLAIM_IMAGE_MAX if argv[1] == "seal-claim" else MAX_IMAGE
        print(f"{argv[3]}: {len(out)} bytes sealed ({cap - len(out)} below the cap)")
        return 0
    if len(argv) == 2 and argv[1] == "selftest":
        return selftest()
    if len(argv) >= 3 and argv[1] == "check":
        rc = 0
        for p in argv[2:]:
            err = check(open(p, "rb").read())
            print(f"{p}: {err or 'ok'}")
            rc |= bool(err)
        return rc
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
