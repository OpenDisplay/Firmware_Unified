#!/usr/bin/env python3
"""Simple-config presets (presets/simple_config/) against the firmware.

- the committed presets/generated/simple_config_presets.json is current;
- every compatible board x display x power choice is composed as the setup tool writes it and
  run through the firmware's own od_config_parse() and od_epd_cfg_load() (harness/preset_check.c),
  built with each target profile's definitions: it parses whole, nothing is dropped at an
  instance cap, display 0 binds its drive data and every mode selects, and it fits the target's
  config cap with room for the user's own Wi-Fi, key and Find My packets;
- ids and indexes match the registry, and an index never changes;
- every panel marked on glass has a display preset that uses it.

Needs PyYAML; the harness cases need a C compiler.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "presets" / "tools"))
import gen_simple_config as G  # noqa: E402
import odcfg  # noqa: E402

HARNESS = Path(__file__).resolve().parent / "harness"
BUILD = Path(os.environ.get("OD_PRESETS_BUILD", str(REPO / "build" / "presets")))
CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
CORE = REPO / "shared" / "core"
SOURCES = ["od_config.c", "od_config_tlv.c", "od_config_store.c", "od_cfg_index.c",
           "od_epd_cfg.c", "od_epd.c", "od_epd_lut.c"]


def cmake_list(path: Path, name: str) -> list[str]:
    """The NAME=VALUE entries of `set(<name> ...)` in a CMake file; ${...} values become 0."""
    text = path.read_text()
    m = re.search(rf"set\({name}\n(.*?)\)\n", text, re.S)
    if not m:
        raise AssertionError(f"{path}: no set({name} ...)")
    out = []
    for line in m.group(1).splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        out.append(re.sub(r"\$\{\w+\}", "0", line))
    return out


def class_defines(cls: str) -> list[str]:
    if cls == "default":
        return []
    if cls == "bg22":
        return cmake_list(REPO / "shared" / "profiles.cmake", "OD_PROFILE_SILABS")
    if cls == "telink":
        return cmake_list(REPO / "targets" / "telink-tlsr" / "CMakeLists.txt", "OD_PROFILE_TELINK")
    if cls == "nrf52811":
        # Firmware_NRF builds od_epd without WINDOW/FILL (panels/tools/gen_nrf52811.py).
        return [f"OD_CONFIG_MAX_SIZE={G.TARGETS['nrf52811']['config_cap']}u", "OD_EPD_WITH_WINDOW=0"]
    raise AssertionError(cls)


def build_harness(cls: str) -> Path:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / f"preset_check-{cls}"
    defs = [f"-D{d}" for d in class_defines(cls)]
    subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", *defs,
                    f"-I{CORE}", f"-I{REPO / 'shared' / 'protocol'}", f"-I{REPO / 'shared' / 'hal'}",
                    f"-I{REPO / 'shared' / 'compress'}", f"-I{REPO / 'tests' / 'host'}",
                    str(HARNESS / "preset_check.c"), *[str(CORE / s) for s in SOURCES],
                    "-o", str(out)], check=True)
    return out


def run_harness(exe: Path, blobs: list[bytes]) -> list[dict]:
    data = b"".join(struct.pack("<I", len(b)) + b for b in blobs)
    r = subprocess.run([str(exe)], input=data, capture_output=True, check=True)
    rows = []
    for line in r.stdout.decode().splitlines():
        parts = line.split()
        rows.append({k: int(v) for k, v in (p.split("=") for p in parts[1:])})
    if len(rows) != len(blobs):
        raise AssertionError(f"{exe.name}: {len(rows)} results for {len(blobs)} configs")
    return rows


class Fixture:
    src = None
    out = None
    views = None

    @classmethod
    def load(cls):
        if cls.src is None:
            cls.src = G.load_sources()
            cls.out = json.loads(G.OUT.read_text())
            ds = G.DriveSources()
            cls.views = {did: ds.views(d["drive"])[0] for did, d in cls.src["displays"].items()}
        return cls


class TestGenerated(unittest.TestCase):
    def test_output_is_current(self):
        r = subprocess.run([sys.executable, str(REPO / "presets" / "tools" / "gen_simple_config.py"),
                            "--check"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_shape(self):
        out = Fixture.load().out
        self.assertEqual(out["schema"], "opendisplay.simple_config_presets")
        self.assertEqual(out["schema_version"], 2)
        for sec in ("boards", "displays", "power"):
            idx = [x["index"] for x in out[sec]]
            self.assertEqual(idx, sorted(idx), sec)
            self.assertEqual(len(set(idx)), len(idx), sec)
        for b in out["boards"]:
            self.assertIn(b["drive_class"], G.CLASSES)
            for p in b["packets"]:
                self.assertEqual(len(bytes.fromhex(p["body_hex"])), odcfg.layout(p["id"]).size)
        for d in out["displays"]:
            for cls, v in d["drive"].items():
                self.assertIn(cls, G.CLASSES)
                self.assertIn(v["verified"], ("glass", "equivalent", "untested"))
                for m in v["modes"]:
                    self.assertIn(m["verified"], ("glass", "equivalent", "untested"), d["id"])
                self.assertEqual(v["drive_bytes"] * 2, len(v["framed_hex"]))

    def test_nor_flash_config_bodies(self):
        expected = {
            "m3-nrf": "00 00 FF 01 0F 0E 0C FF 00 00 00 00 0D FF FF 00",
            "m3-pro-silabs": "00 00 00 01 21 22 23 FF 01 00 00 00 20 FF FF 00",
            "m3-core-silabs": "00 00 00 01 21 22 23 FF 01 00 00 00 20 FF FF 00",
            "nrf54lm20-xiao": "00 00 00 01 22 21 25 FF 01 00 00 00 24 23 20 00",
        }
        boards = {board["id"]: board for board in Fixture.load().out["boards"]}
        for board_id, first_16_bytes in expected.items():
            with self.subTest(board=board_id):
                bodies = [bytes.fromhex(packet["body_hex"])
                          for packet in boards[board_id]["packets"] if packet["id"] == 0x2B]
                self.assertEqual(bodies, [bytes.fromhex(first_16_bytes) + bytes(16)])


class TestEncoder(unittest.TestCase):
    def test_round_trip(self):
        f = {"ic_type": 6, "communication_modes": 1, "device_flags": 3, "pwr_pin": 0x2B}
        self.assertEqual({k: odcfg.decode(0x01, odcfg.encode(0x01, f))[k] for k in f}, f)

    def test_header_defaults(self):
        b = odcfg.encode(0x20, {})
        cs = odcfg.layout(0x20).field("cs_pin")
        self.assertEqual(b[cs.offset], 0xFF)

    def test_unknown_field_is_refused(self):
        with self.assertRaises(ValueError):
            odcfg.encode(0x25, {"inputpin1": 3})

    def test_overflow_is_refused(self):
        with self.assertRaises(ValueError):
            odcfg.encode(0x01, {"pwr_pin": 256})

    def test_crc_and_length(self):
        blob = odcfg.blob([(0x01, odcfg.encode(0x01, {}))])
        self.assertEqual(int.from_bytes(blob[:2], "little"), len(blob))
        head = b"\0\0" + blob[2:-2]
        self.assertEqual(odcfg.crc16_ccitt(head), int.from_bytes(blob[-2:], "little"))


class TestIds(unittest.TestCase):
    def test_registry_matches(self):
        G.check_ids(Fixture.load().src)

    def test_index_change_is_refused(self):
        src = json.loads(json.dumps(Fixture.load().src, default=str))
        bid = next(iter(src["boards"]))
        src["boards"][bid]["index"] += 1000
        with self.assertRaises(G.PresetError):
            G.check_ids(src)

    def test_registry_only_grows(self):
        """Against the merge base: no id removed, no index reassigned."""
        base = os.environ.get("OD_PRESETS_BASE_REF", "origin/main")
        rel = "presets/simple_config/index_registry.json"
        r = subprocess.run(["git", "-C", str(REPO), "show", f"{base}:{rel}"], capture_output=True, text=True)
        if r.returncode != 0:
            self.skipTest(f"{rel} not on {base}")
        old, new = json.loads(r.stdout), json.loads((REPO / rel).read_text())
        for sec, block in old.items():
            for rid, idx in block.items():
                self.assertEqual(new.get(sec, {}).get(rid), idx, f"{sec} {rid}")

    def test_defaults_are_offered(self):
        f = Fixture.load()
        for bid, b in f.src["boards"].items():
            ref = (b.get("defaults") or {}).get("display")
            if ref:
                self.assertTrue(G.compatible(b, f.src["displays"][ref]), f"{bid} -> {ref}")


class TestInstall(unittest.TestCase):
    """Boards that run Firmware_Unified point the setup tool at its releases, not at 2.x files."""

    OTHER_FIRMWARE = {"nrf52811", "telink"}

    def test_install_names_a_release_board(self):
        sys.path.insert(0, str(REPO / "tools" / "release"))
        import collect
        for bid, b in Fixture.load().src["boards"].items():
            inst = b["install"]
            if b["target"] in self.OTHER_FIRMWARE:
                continue
            with self.subTest(board=bid):
                self.assertIn(inst.get("board"), collect.LEGACY_NAMES)
                self.assertEqual(inst.get("githubRepo"),
                                 "https://github.com/OpenDisplay/Firmware_Unified")
                self.assertFalse({"manifest", "downloadFile"} & set(inst))


class TestGlassCoverage(unittest.TestCase):
    def glass_keys(self) -> dict[str, str]:
        main = json.loads((REPO / "panels" / "generated" / "drive_presets.json").read_text())
        nrf = json.loads((REPO / "panels" / "generated" / "drive_presets_nrf52811.json").read_text())
        keys = {}
        for k, e in main["panels"].items():
            if "alias_of" in e:
                continue
            if any(m.get("verified") == "glass" for t in e["targets"].values() for m in t["modes"]):
                keys[k] = e["name"]
        for k, e in nrf["panels"].items():
            if e["status"] == "glass":
                keys[k] = e["name"]
        for r in G._load_yaml(G.SRC / "glass_reports.yaml").get("reports") or []:
            keys[r["panel"]] = r["panel"]
        return keys

    def test_every_glass_panel_has_a_display_preset(self):
        out = Fixture.load().out
        used = {v["key"] for d in out["displays"] for v in d["drive"].values()}
        missing = {k: n for k, n in self.glass_keys().items() if k not in used}
        self.assertEqual(missing, {}, "on-glass panels without a display preset")


class TestProfile(unittest.TestCase):
    RENAME = {"legacy_tagtype": "legacy_tag_type",
              **{f"reserved_pin_{i}": f"aux_pin_{i - 2}" for i in range(3, 9)}}

    def test_r23_01_reproduces_the_tested_profile(self):
        """The composed config is the profile that ran on glass, plus the empty 0x2C."""
        f = Fixture.load()
        b = f.src["boards"]["solum-newton-lite-r23-01"]
        d = f.src["displays"]["solum-r23-01-bwy-168x384"]
        p = f.src["power"]["solum-r23-01-primary"]
        got = G.compose(b, d, p, G.drive_for(b, f.views["solum-r23-01-bwy-168x384"]))
        prof = json.loads((REPO / "panels" / "profiles" / "solum-r23-01-bwy-unified.json").read_text())
        for pkt in prof["packets"]:
            pid = int(pkt["id"])
            fields = {self.RENAME.get(k, k): int(str(v), 0) if not re.fullmatch(r"0\d+", str(v)) else int(str(v))
                      for k, v in pkt["fields"].items() if k != "reserved"}
            self.assertEqual([x for i, x in got if i == pid], [odcfg.encode(pid, fields)], hex(pid))
        want = [(int(x["id"]), bytes.fromhex(x["body"][2:])) for x in prof["length_prefixed_packets"]]
        self.assertEqual([(i, x) for i, x in got if i >= 0x80], want)


@unittest.skipUnless(CC, "no C compiler")
class TestFirmwareParse(unittest.TestCase):
    """Every compatible choice, through the firmware's config and drive binding."""

    def test_every_combination(self):
        f = Fixture.load()
        src = f.src
        by_class: dict[str, list[tuple[str, bytes, dict | None, dict]]] = {}
        for bid, b in src["boards"].items():
            cls = G.TARGETS[b["target"]]["class"]
            for did, d in src["displays"].items():
                if not G.compatible(b, d):
                    continue
                drive = G.drive_for(b, f.views[did])
                for pid_, p in src["power"].items():
                    pk = G.compose(b, d, p, drive, indexes=(b["index"], d["index"], p["index"]))
                    by_class.setdefault(cls, []).append((f"{bid} + {did} + {pid_}", odcfg.blob(pk),
                                                         drive, b))
        failures = []
        total = 0
        for cls, cases in sorted(by_class.items()):
            exe = build_harness(cls)
            rows = run_harness(exe, [c[1] for c in cases])
            for (name, blob, drive, b), r in zip(cases, rows):
                total += 1
                cap = G.TARGETS[b["target"]]["config_cap"]
                why = []
                if r["cap"] != cap:
                    why.append(f"harness cap {r['cap']} != {cap}")
                if r["parse"] != 0 or r["loaded"] != 1 or r["unknown"] != 0:
                    why.append(f"parse={r['parse']} loaded={r['loaded']} unknown=0x{r['unknown']:02X}")
                if r["full"]:
                    why.append(f"{r['full']} packet(s) dropped at an instance cap")
                if r["displays"] != 1:
                    why.append(f"displays={r['displays']}")
                if len(blob) + G.options_bytes(b) > cap:
                    why.append(f"{len(blob)} B + options {G.options_bytes(b)} B > cap {cap} B")
                if drive is not None and drive["status"] != "native":
                    # mode_count is one past the highest index; a left-out mode leaves a gap
                    count = max(m["index"] for m in drive["modes"]) + 1
                    want = len(drive["modes"])
                    if (r["drive"], r["load"], r["modes"], r["selected"]) != (1, 1, count, want):
                        why.append(f"drive={r['drive']} load={r['load']} modes={r['modes']}/{count} "
                                   f"selected={r['selected']}/{want}")
                if why:
                    failures.append(f"[{cls}] {name}: " + "; ".join(why))
        self.assertGreater(total, 0)
        self.assertEqual(failures, [], f"{len(failures)} of {total} configs fail:\n" + "\n".join(failures[:40]))


if __name__ == "__main__":
    unittest.main(verbosity=2)
