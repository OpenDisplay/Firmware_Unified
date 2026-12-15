#!/usr/bin/env python3
"""Read-only ESP32 USB preflight for a prospective partition table."""

import argparse
import os
from pathlib import Path
import struct
import sys

SECTOR = 0x1000
TABLE_OFFSET = 0x8000
TABLE_SIZE = 0xC00
SLOT_LIMIT = 240


def read_exact(read, offset, size):
    data = read(offset, size)
    if len(data) != size:
        raise ValueError(f"short flash read at {offset:#x}")
    return data


def require_erased(read, start, end, reason):
    while start < end:
        data = read_exact(read, start, min(0x10000, end - start))
        if data != b"\xff" * len(data):
            raise ValueError(f"{reason} contains programmed bytes at or above {start:#x}")
        start += len(data)


def slot_count(size, stride):
    return min(SLOT_LIMIT, (size - SECTOR) // stride)


def check_raw(old, new, proposed, read):
    unchanged = old.to_binary() == new.to_binary()
    following = [p for p in proposed.values() if p.offset > old.offset]
    if unchanged and not following:
        return
    header = read_exact(read, old.offset, 32)
    if unchanged and header[:4] != b"IDIS":
        return
    if header == b"\xff" * len(header):
        require_erased(read, old.offset, old.offset + old.size, "existing RAW")
        if new.offset < old.offset:
            require_erased(read, new.offset, min(old.offset, new.offset + new.size), "prospective RAW")
    else:
        if header[:4] != b"IDIS":
            raise ValueError("cannot preserve unrecognized RAW contents across this layout change")
        if header[4] != 2:
            raise ValueError(f"cannot preserve RAW format version {header[4]}")
        stride, identity = struct.unpack_from("<II", header, 8)
        stored = header[5]
        if stride == 0 or stride % SECTOR or not 1 <= stored <= SLOT_LIMIT:
            raise ValueError("invalid RAW slot count or stride")
        if unchanged:
            end = old.offset + SECTOR + stored * stride
            if any(p.offset < end for p in following):
                raise ValueError("retained RAW slots overlap a prospective partition")
            return
        if stored != slot_count(old.size, stride):
            raise ValueError("RAW header already disagrees with the installed geometry")
        if new.offset != old.offset:
            raise ValueError(f"RAW would move from {old.offset:#x} to {new.offset:#x}")
        count = slot_count(new.size, stride)
        if count != stored:
            raise ValueError(f"RAW geometry conflict: {stored} stored slots, {count} prospective "
                             f"slots of {stride} bytes (display identity {identity:#010x})")
        require_erased(read, new.offset + new.size, old.offset + old.size, "reassigned RAW")
    if new.offset + new.size > old.offset + old.size:
        require_erased(read, max(old.offset + old.size, new.offset),
                       new.offset + new.size, "prospective RAW")


def parse_table(binary, capacity, partition_table):
    if len(binary) != TABLE_SIZE:
        raise ValueError("unexpected partition table size")
    entries = partition_table.from_binary(binary)
    # A valid generated table includes the checksum and only erased bytes after it.
    if binary != entries.to_binary():
        raise ValueError("partition table is missing its checksum or contains unsupported entries")
    # The IDF library defaults to a table offset of zero outside its CLI.
    if any(e.offset < TABLE_OFFSET + SECTOR for e in entries):
        raise ValueError("partition overlaps reserved bootloader or table region")
    entries.verify()
    entries.verify_size_fits(capacity)
    if not entries or any(e.size <= 0 or e.size % SECTOR for e in entries):
        raise ValueError("partition sizes must be positive multiples of 4 KiB")
    return {e.name: e for e in entries}


def preflight(installed, proposed, app_size, read):
    old, new = installed.get("spiffs"), proposed.get("spiffs")
    if any(p is None or (p.type, p.subtype) != (1, 0x82) or p.readonly or p.encrypted
           for p in (old, new)):
        raise ValueError("both tables need one writable unencrypted spiffs data partition")
    check_raw(old, new, proposed, read)

    # OTA app partitions are replaceable. Every other installed data entry must keep its range.
    for name, entry in installed.items():
        if name == "spiffs" or entry.type == 0:
            continue
        replacement = proposed.get(name)
        if replacement is None or replacement.to_binary() != entry.to_binary():
            raise ValueError(f"existing partition {name} would move, change or disappear")
    for name, entry in proposed.items():
        if name not in installed and entry.type != 0:
            require_erased(read, entry.offset, entry.offset + entry.size, f"new partition {name}")

    ota_data = [p for p in proposed.values() if (p.type, p.subtype) == (1, 0)]
    if len(ota_data) != 1 or ota_data[0].readonly or ota_data[0].size != 2 * SECTOR:
        raise ValueError("prospective table needs one writable 8 KiB OTA data partition")
    slots = [p for p in proposed.values() if p.type == 0 and 0x10 <= p.subtype < 0x20]
    if (app_size <= 0 or len(slots) < 2 or len({p.subtype for p in slots}) != len(slots) or
            any(p.readonly or app_size > p.size for p in slots)):
        raise ValueError(f"application ({app_size} bytes) needs two writable OTA slots that fit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--table", type=Path, required=True, help="proposed partition-table.bin")
    parser.add_argument("--app", type=Path, required=True, help="application binary for this build")
    args = parser.parse_args()

    try:
        idf_path = os.environ.get("IDF_PATH")
        if not idf_path:
            raise ValueError("activate the project's ESP-IDF environment first")
        sys.path.insert(0, str(Path(idf_path) / "components" / "partition_table"))
        from gen_esp32part import InputError, PartitionTable
        from esptool.cmds import detect_chip, detect_flash_size
        from esptool.util import FatalError, flash_size_bytes
        from serial import SerialException
    except (ImportError, ValueError) as error:
        parser.exit(1, f"USB layout refused: {error}\n")

    try:
        table = args.table.read_bytes()
        app_size = args.app.stat().st_size
        with detect_chip(port=args.port) as rom:
            if rom.secure_download_mode or rom.get_flash_encryption_enabled():
                raise ValueError("cannot verify encrypted flash with this preflight")
            stub = rom.run_stub()
            flash_size = detect_flash_size(stub)
            if flash_size is None:
                raise ValueError("could not measure physical flash size")
            capacity = flash_size_bytes(flash_size)
            proposed = parse_table(table, capacity, PartitionTable)
            installed = parse_table(read_exact(stub.read_flash, TABLE_OFFSET, TABLE_SIZE),
                                    capacity, PartitionTable)
            preflight(installed, proposed, app_size, stub.read_flash)
    except (FatalError, InputError, OSError, SerialException, ValueError) as error:
        parser.exit(1, f"USB layout refused: {error}\n")
    print("USB layout preflight passed. ESP32 remains in the download session.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
