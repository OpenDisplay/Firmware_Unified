#!/usr/bin/env python3
"""Update an RTL8752H tag running OpenDisplay over BLE.

    rtk_ota.py [--sec2 [--key-store PATH]] status  ADDRESS
    rtk_ota.py [--sec2 [--key-store PATH]] stage   ADDRESS IMAGE.bin   upload and verify only
    rtk_ota.py [--sec2 [--key-store PATH]] install ADDRESS IMAGE.bin   ... then install, reboot
    rtk_ota.py check IMAGE.bin                                        local checks only

IMAGE.bin is the build's opendisplay_rtk.bin. Wire protocol and the checks the tag runs:
src/od_rtk_ota.h. The image is checked locally first, so a file the tag would refuse is never
sent.

The tag refuses everything but STATUS with `locked` until an authenticated CMD_ENTER_DFU on the
same link; an unclaimed tag cannot send one and takes no update. --sec2 does that through
py-opendisplay (a version with claim v2, CMD_BLE_CLAIM 0x5A, importable on PYTHONPATH): it opens
a SEC2 session with the key from the key store (default ~/.config/opendisplay/sec2_keys.json, as
written by `opendisplay claim --key-store`), sends ENTER_DFU, then runs the updater on that link.
"""
import argparse
import asyncio
import hashlib
import os
import struct
import sys

OTA_CHAR = "6f64f101-1e1e-4c4b-8b5a-7454534c5200"
STATES = ["idle", "erasing", "receiving", "verifying", "verified", "installing", "failed"]
BOOTS = ["power-on", "planned", "other"]
ERRORS = ["ok", "state", "length", "offset", "flash", "header", "hash", "opcode", "locked", "supply"]
ENTER_DFU = b"\x00\x51"

APP_BASE = 0x836000
IMAGE_MIN = 0x800
IMAGE_MAX = 0x1E000          # OTA Tmp below the record store (config/flash_map.h)
HDR_CTRL_FLAG, HDR_EXE_BASE, HDR_IMAGE_BASE = 0x1B4, 0x1CC, 0x1D8


def check(image):
    """None when the tag would accept the image's length and header, else the reason."""
    if not IMAGE_MIN <= len(image) <= IMAGE_MAX:
        return f"length {len(image)} outside {IMAGE_MIN}..{IMAGE_MAX}"
    flag = struct.unpack_from("<H", image, HDR_CTRL_FLAG)[0]
    exe, base = struct.unpack_from("<I", image, HDR_EXE_BASE)[0], struct.unpack_from("<I", image, HDR_IMAGE_BASE)[0]
    if base != APP_BASE:
        return f"image base 0x{base:06X}, not 0x{APP_BASE:06X}"
    if not flag & 1 or flag & 2:
        return f"control flags 0x{flag:04X}: not executed in place, or encrypted"
    if not exe & 1 or not APP_BASE + 0x400 <= exe < APP_BASE + len(image):
        return f"entry point 0x{exe:08X} outside the image"
    return None


def err_name(e):
    return ERRORS[e] if e < len(ERRORS) else f"err{e}"


class Updater:
    def __init__(self, client):
        self.c = client
        self.q = asyncio.Queue()

    async def start(self):
        await self.c.start_notify(OTA_CHAR, lambda _h, d: self.q.put_nowait(bytes(d)))

    async def write(self, data):
        await self.c.write_gatt_char(OTA_CHAR, data, response=True)

    async def reply(self, op, timeout):
        while True:
            r = await asyncio.wait_for(self.q.get(), timeout)
            if r and r[0] == (op | 0x80):
                return r

    async def status(self):
        await self.write(b"\x05")
        r = await self.reply(0x05, 5.0)
        state, nxt, ln, err = r[1], *struct.unpack_from("<II", r, 2), r[10]
        boot = BOOTS[r[11]] if r[11] < len(BOOTS) else f"boot{r[11]}"
        return (STATES[state] if state < len(STATES) else state, nxt, ln, err_name(err), boot)

    async def stage(self, image, chunk):
        await self.write(b"\x01" + struct.pack("<I", len(image)) + hashlib.sha256(image).digest())
        r = await self.reply(0x01, 60.0)
        if r[1] == ERRORS.index("locked"):
            raise RuntimeError("BEGIN refused: locked (claimed tag: run with --sec2)")
        if r[1] != 0:
            raise RuntimeError(f"BEGIN refused: {err_name(r[1])}")
        for off in range(0, len(image), chunk):
            part = image[off:off + chunk]
            await self.write(b"\x02" + struct.pack("<I", off) + part)
            if (off // chunk) % 64 == 0:
                print(f"  {off + len(part)}/{len(image)}", flush=True)
        await self.write(b"\x03")
        r = await self.reply(0x03, 60.0)
        if r[1] != 0:
            st = await self.status()
            raise RuntimeError(f"FINISH refused: {err_name(r[1])} (status {st})")
        print("  staged and verified")

    async def install(self):
        await self.write(b"\x04")
        r = await self.reply(0x04, 5.0)
        if r[1] != 0:
            raise RuntimeError(f"INSTALL refused: {err_name(r[1])}")
        print("  installing; the tag reboots in a few seconds")


async def updater_steps(c, args, image):
    u = Updater(c)
    await u.start()
    mtu = c.mtu_size or 23
    chunk = min(239, mtu - 3 - 5)     # one write is ATT_MTU - 3: the 5-byte DATA header, the chunk
    if args.cmd == "status":
        print(await u.status())
        return
    print(f"MTU {mtu}, {chunk}-byte chunks, {len(image)} bytes")
    await u.stage(image, chunk)
    if args.cmd == "install":
        await u.install()


async def run_sec2(args, image):
    try:
        import opendisplay
        from opendisplay.sec2.keystore import JsonFileKeyStore
    except ImportError as e:
        sys.exit(f"--sec2 needs py-opendisplay with claim v2 on PYTHONPATH ({e})")
    store = JsonFileKeyStore(os.path.expanduser(args.key_store))
    async with opendisplay.connect(args.address, key_store=store,
                                   timeout=30.0) as dev:
        r = await dev.legacy.send_raw(ENTER_DFU, timeout=10.0)
        if r is None or r[:2] != ENTER_DFU:
            sys.exit(f"ENTER_DFU refused: {r.hex() if r else 'no reply'}")
        print("  ENTER_DFU acknowledged; updater unlocked for this link")
        # The updater characteristic sits beside the OpenDisplay one on the same link.
        await updater_steps(dev.legacy._connection._client, args, image)


async def run(args):
    from bleak import BleakClient, BleakScanner
    image = None
    if args.cmd in ("stage", "install"):
        with open(args.image, "rb") as f:
            image = f.read()
        problem = check(image)
        if problem:
            sys.exit(f"{args.image}: {problem}")
    if args.sec2:
        await run_sec2(args, image)
        return
    dev = await BleakScanner.find_device_by_address(args.address, timeout=15.0)
    if dev is None:
        sys.exit(f"{args.address} not seen")
    async with BleakClient(dev, timeout=30.0) as c:
        await updater_steps(c, args, image)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sec2", action="store_true", help="authenticate and send ENTER_DFU first")
    ap.add_argument("--key-store", default="~/.config/opendisplay/sec2_keys.json",
                    help="SEC2 key store (default %(default)s)")
    ap.add_argument("cmd", choices=["status", "stage", "install", "check"])
    ap.add_argument("address", nargs="?")
    ap.add_argument("image", nargs="?")
    args = ap.parse_args()
    if args.cmd == "check":
        path = args.image or args.address
        with open(path, "rb") as f:
            problem = check(f.read())
        print(problem or "ok")
        sys.exit(1 if problem else 0)
    if not args.address or (args.cmd != "status" and not args.image):
        ap.error("an address, and an image for stage/install, are required")
    asyncio.run(run(args))


if __name__ == "__main__":
    main()
