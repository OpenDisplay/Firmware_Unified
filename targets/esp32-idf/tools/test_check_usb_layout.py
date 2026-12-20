"""Synthetic flash fixtures for the read-only ESP32 USB preflight."""

import dataclasses
import os
from pathlib import Path
import struct
import sys
import unittest
import zlib

from check_usb_layout import parse_table, preflight


@dataclasses.dataclass
class Entry:
    type: int
    subtype: int
    offset: int
    size: int
    readonly: bool = False
    encrypted: bool = False

    def to_binary(self):
        return struct.pack("<BBIIBB", self.type, self.subtype, self.offset, self.size,
                           self.readonly, self.encrypted)


class CheckUsbLayoutTest(unittest.TestCase):
    def setUp(self):
        self.raw = Entry(1, 0x82, 0xC90000, 0x35E000)
        self.installed = {
            "nvs": Entry(1, 2, 0x9000, 0x5000),
            "otadata": Entry(1, 0, 0xE000, 0x2000),
            "app0": Entry(0, 0x10, 0x10000, 0x640000),
            "app1": Entry(0, 0x11, 0x650000, 0x640000),
            "spiffs": self.raw,
        }
        self.proposed = dict(self.installed, spiffs=dataclasses.replace(self.raw, size=0x34E000),
                             odstore=Entry(1, 2, 0xFDE000, 0x10000))
        self.flash = bytearray(b"\xff" * self.raw.size)
        self.reads = []

    def read(self, offset, size):
        start = offset - self.raw.offset
        self.assertGreaterEqual(start, 0)
        self.assertLessEqual(start + size, len(self.flash))
        self.reads.append((offset, size))
        return self.flash[start:start + size]

    def recognized(self, version=2, identity=0x164BAB84):
        struct.pack_into("<4sBBxxII", self.flash, 0, b"IDIS", version, 71, 49152, identity)

    def conflict(self):
        with self.assertRaisesRegex(ValueError, "71 stored slots, 70 prospective"):
            preflight(self.installed, self.proposed, 0x170000, self.read)
        self.assertEqual(self.reads, [(self.raw.offset, 32)])

    @unittest.skipUnless(os.environ.get("IDF_PATH"), "requires ESP-IDF partition parser")
    def test_reserved_region(self):
        sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
        from gen_esp32part import PartitionTable

        table = PartitionTable.from_csv("nvs,data,nvs,0x9000,0x3000")
        self.assertIn("nvs", parse_table(table.to_binary(), 0x1000000, PartitionTable))
        for offset in (0x3000, 0x8000):
            table[0].offset = offset
            with self.assertRaisesRegex(ValueError, "reserved bootloader or table"):
                parse_table(table.to_binary(), 0x1000000, PartitionTable)

    @unittest.skipUnless(os.environ.get("IDF_PATH"), "requires ESP-IDF partition parser")
    def test_unchanged_shortened_raw(self):
        sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
        from gen_esp32part import PartitionTable

        def table(app, data):
            entries = PartitionTable.from_csv(f"""nvs,data,nvs,0x9000,0x5000
otadata,data,ota,0xe000,0x2000
app0,app,ota_0,0x10000,0x2f0000
spiffs,data,spiffs,0x300000,0x34e000
app1,app,ota_1,{app:#x},0x640000""")
            entries[1].offset = data
            entries.sort(key=lambda p: p.offset)
            return parse_table(entries.to_binary(), 0x1000000, PartitionTable)

        self.raw = dataclasses.replace(self.raw, offset=0x300000)
        self.recognized()
        installed = table(0x660000, 0xe000)
        with self.assertRaisesRegex(ValueError, "retained RAW slots"):
            preflight(installed, table(0x650000, 0xe000), 0x170000, self.read)
        overlap = table(0x660000, 0x64e000)
        with self.assertRaisesRegex(ValueError, "retained RAW slots"):
            preflight(overlap, overlap, 0x170000, self.read)
        disjoint = table(0x660000, 0x655000)
        preflight(disjoint, disjoint, 0x170000, self.read)
        self.recognized(version=3)
        with self.assertRaisesRegex(ValueError, "RAW format version"):
            preflight(disjoint, disjoint, 0x170000, self.read)
        preflight(self.installed, self.installed, 0x170000, self.read)

    def test_empty_final_slot(self):
        self.recognized()
        self.conflict()

    def test_occupied_final_slot(self):
        self.recognized()
        start = 0x1000 + 70 * 49152
        self.flash[start:start + 4] = b"ODSL"
        self.flash[start + 32:start + 48032] = b"\xA5" * 48000
        self.conflict()

    def test_group_spans_boundary(self):
        self.recognized()
        frame = b"\xA5" * 48000
        digest = zlib.crc32(frame + frame)
        for member in range(2):
            start = 0x1000 + (69 + member) * 49152
            header = struct.pack("<4sBBBBHHIIIBBxx", b"ODM1", 0xFC, 0, 2, member,
                                 800, 480, len(frame), digest, 0x1234, 69, 0)
            self.flash[start:start + 32] = header + struct.pack("<I", zlib.crc32(header))
            self.flash[start + 32:start + 48032] = frame
        self.conflict()

    def test_other_identity_does_not_authorize_migration(self):
        self.recognized(identity=0x23456789)
        self.conflict()

    def test_unsupported_version(self):
        self.recognized(version=3)
        with self.assertRaisesRegex(ValueError, "RAW format version 3"):
            preflight(self.installed, self.proposed, 0x170000, self.read)

    def test_blank_raw_and_unchanged_layout(self):
        preflight(self.installed, self.proposed, 0x170000, self.read)
        self.assertTrue(self.reads)
        self.recognized()
        self.reads.clear()
        preflight(self.installed, self.installed, 0x170000, self.read)
        self.assertFalse(self.reads)

    def test_erased_prefix_with_data_is_refused(self):
        self.flash[-1] = 0
        with self.assertRaisesRegex(ValueError, "existing RAW contains programmed bytes"):
            preflight(self.installed, self.proposed, 0x170000, self.read)

    def test_larger_partition_changes_slot_count(self):
        self.recognized()
        larger = dict(self.installed, spiffs=dataclasses.replace(self.raw, size=0x135E000))
        with self.assertRaisesRegex(ValueError, "71 stored slots, 240 prospective"):
            preflight(self.installed, larger, 0x170000, self.read)

    def test_smaller_inactive_ota_slot_is_refused(self):
        self.recognized()
        small = dict(self.installed, app1=dataclasses.replace(self.installed["app1"], size=0x280000))
        with self.assertRaisesRegex(ValueError, "needs two writable OTA slots that fit"):
            preflight(self.installed, small, 0x280001, self.read)
        self.assertFalse(self.reads)


if __name__ == "__main__":
    unittest.main()
