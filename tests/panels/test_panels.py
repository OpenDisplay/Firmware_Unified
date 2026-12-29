#!/usr/bin/env python3
"""Host tests for panels/: schema, packet layout + CRC, od_epd replay, config size budget,
and byte-identity of the glass entries with the website presets.

    python3 tests/panels/test_panels.py            (stdlib unittest; needs a C compiler)
    OD_PANELS_STALE=1 python3 tests/panels/...     also check the tests/host/*.inc copies

The replay tests run the committed packets through shared/core/od_epd.c. The staleness test
regenerates everything from panels/derived_2x.json and panels.yaml and diffs it.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import hashlib
import struct
import sys
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "panels" / "tools"))
import pdlib as P  # noqa: E402
import gen_all as G  # noqa: E402

PRESETS = json.loads((P.GENERATED / "drive_presets.json").read_text())
IDS = json.loads((P.PANELS / "panel_ids.json").read_text())["ids"]
WEB = json.loads((REPO / "tests" / "panels" / "fixtures" / "website_glass_packets.json").read_text())["panels"]
REFRESH = json.loads((P.GENERATED / "refresh_modes.json").read_text())["panels"]


def merged(v: dict) -> dict | None:
    """The view's experimental-mode merge record when gen_refresh_modes.py's set was merged in."""
    x = v.get("experimental") or {}
    return x if x.get("merged") else None
GLASS = {"0x001C", "0x001E", "0x003A", "0x0040", "0x0036", "0x0038", "0x004E"}
# the glass entries that carry the 16-colour LUT modes (wave_colour / wave_edit)
GLASS16 = GLASS - {"0x004E"}
HAVE_CC = shutil.which(os.environ.get("CC", "cc")) is not None or shutil.which("gcc") is not None

ENTRY_KEYS = {"panel_ic_type", "name", "aliases", "legacy", "verified", "status", "blocked_on",
              "packets", "notes", "differences"}
DRIVE_KEYS = {"width", "height", "color_scheme", "controller", "bbep_flags", "modes", "modes_blocked",
              "requires_escapes", "framed_hex", "drive_bytes", "fits", "equivalence", "blocked_detail"}
STATUS = {"equivalent", "differs", "blocked", "glass", "untested", "not_attempted"}
VERIFIED = {"glass", "equivalent", "untested"}
KNOWN_BLOCKERS = {"SEQ_MAX", "MAX_STEPS", "LUT_MAX", "LUT_AFTER_IMAGE", "LUT_SLOTS", "CS_BOTH",
                  "CS_EVERY_BYTE", "DATA_WITHOUT_CMD", "IT8951", "NO_FULL_FLOW", "NO_BBEP_ENUM",
                  "REPLAY_REFUSED"}
CLASSES = PRESETS["target_classes"]
KNOWN_ESCAPES = {"SET_PIN", "CS_SELECT"}
DIFFS = set(re.findall(r"^- \*\*(D\d+) ", (P.PANELS / "README.md").read_text(), re.M))


class TestCandidateEscapes(unittest.TestCase):
    def test_sequence_round_trip(self):
        seq = P.encode_yaml_steps(["@temp_patch a1 -128:00 -1:01 127:fe ff",
                                   "@pixel_xform 0 3 1 2", "23", "@image"], context="alternate")
        self.assertEqual(seq, bytes.fromhex(
            "00 0f a1 03 80 00 ff 01 7f fe ff  00 0e 00 03 01 02  01 23 00 03 00 00"))
        self.assertEqual(P.encode_steps(P.walk_seq(seq)), seq)

    def test_default_sequences_refuse_candidate_steps(self):
        for step in ("@set_pin 10 0", "@read_scratch 14 1", "@pixel_xform 0 3 1 2", "@temp_patch a1 0:80 81"):
            with self.subTest(step=step), self.assertRaisesRegex(ValueError, f"unknown step '{step.split()[0]}'"):
                P.encode_yaml_steps([step, "@image"])

    def test_default_panel_rejects_candidate_syntax_with_website_fallback(self):
        entry = {"busy": {"idle_level": 0}, "init_sequences": {"full": ["@image"]},
                 "modes": [{"name": "full", "init": "full"}]}
        website = [{"number": 0, "id": P.PKT_PANEL, "body_hex": ""}]
        for fields, message in (
            ({"modes": [dict(entry["modes"][0], index=0)]}, "unknown key 'index'"),
            ({"init_sequences": {"full": ["@pixel_xform 0 3 1 2", "@image"]}}, "unknown step '@pixel_xform'"),
            ({"sleep_sequence": ["@temp_patch a1 0:80 81"]}, "unknown step '@temp_patch'"),
        ):
            with self.subTest(fields=fields), self.assertRaisesRegex(ValueError, message):
                G.glass_packets(entry | fields, website)

    def test_refuses_invalid_pixel_transform(self):
        for steps in (
            [("pixel_xform", (0, 1, 2)), ("image",)],
            [("pixel_xform", (0, 1, 2, 4)), ("image",)],
            [("pixel_xform", (0, 1, 2, 3))],
            [("pixel_xform", (0, 1, 2, 3)), *[("image",)] * 3],
            [("pixel_xform", (0, 1, 2, 3)), ("slice", 0, 2), ("image",)],
            [("cs", 1), ("pixel_xform", (0, 1, 2, 3)), ("image",)],
            [("pixel_xform", (0, 1, 2, 3)), ("pixel_xform", (0, 1, 2, 3)), ("image",)],
        ):
            with self.subTest(steps=steps), self.assertRaisesRegex(ValueError, "PIXEL_XFORM"):
                P.encode_steps(steps)

    def test_refuses_invalid_temperature_patch(self):
        for pairs in ([], [(t, 1) for t in range(17)], [(5, 1), (-5, 1)], [(5, 1), (5, 2)],
                      [(-129, 1)], [(128, 1)]):
            with self.subTest(pairs=pairs), self.assertRaisesRegex(ValueError, "TEMP_PATCH"):
                P.encode_steps([("temp_patch", 0xA1, pairs, 0xFF)])


def views(e: dict):
    """(class, view) for every target class of an entry, plus any alternatives (none are emitted
    since schema_minor 2; the field stays in the schema)."""
    for cls, v in (e.get("targets") or {}).items():
        yield cls, v
    for a in e.get("alternatives") or []:
        yield a["target_class"], a


def packets(e: dict) -> list[tuple[int, int, bytes]]:
    return [(p["number"], p["id"], bytes.fromhex(p["body_hex"])) for p in e["packets"]]


class Schema(unittest.TestCase):
    def test_top_level(self):
        self.assertEqual(PRESETS["schema"], "opendisplay.drive_presets")
        self.assertEqual(PRESETS["schema_version"], 1)
        self.assertGreaterEqual(PRESETS["schema_minor"], 2)
        # od_epd streams sequences from storage: one step cap everywhere, WINDOW/FILL everywhere
        self.assertEqual(CLASSES["bg22"]["seq_max"], 512)
        self.assertEqual(CLASSES["bg22"]["max_steps"], 128)
        self.assertTrue(CLASSES["bg22"]["window"])
        self.assertEqual(CLASSES["default"]["seq_max"], 512)
        self.assertEqual(CLASSES["default"]["max_steps"], 128)
        self.assertTrue(CLASSES["default"]["window"])
        for k in ("bg22", "esp32", "nordic", "typical_base_config_bytes", "seq_max", "sleep_max", "lut_max"):
            self.assertIsInstance(PRESETS["caps"][k], int, k)
        self.assertEqual(PRESETS["caps"]["bg22"], 3120)
        self.assertEqual(PRESETS["caps"]["esp32"], 4096)
        self.assertEqual(PRESETS["caps"]["nordic"], 4096)

    def test_every_legacy_id_present(self):
        # A 4-gray id is a mode of its BW panel, and an unused BWR id has no `use`: both listed
        # under `removed`, with no entry.
        self.assertEqual(set(PRESETS["panels"]) | set(PRESETS["removed"]), set(IDS))
        self.assertFalse(set(PRESETS["panels"]) & set(PRESETS["removed"]))
        for key, r in PRESETS["removed"].items():
            if r["use"] is None:
                self.assertEqual(r["modes"], [])
                continue
            with self.subTest(key=key):
                modes = {m["name"] for m in PRESETS["panels"][r["use"]]["modes"]}
                self.assertTrue(set(r["modes"]) <= modes | {"gray4"}, (r, modes))
        self.assertEqual(len(IDS), 79)
        self.assertNotIn("0x0041", IDS)

    def test_panel_ids_omit_obsolete_nordic_map(self):
        for key, entry in IDS.items():
            self.assertNotIn("unified_nordic_map", entry, key)

    def test_entries(self):
        for key, e in PRESETS["panels"].items():
            with self.subTest(key=key):
                self.assertEqual(key, f"0x{e['panel_ic_type']:04X}")
                self.assertTrue(ENTRY_KEYS <= set(e), ENTRY_KEYS - set(e))
                self.assertIn(e["status"], STATUS)
                self.assertIn(e["verified"], VERIFIED)
                self.assertTrue(set(e["blocked_on"]) <= KNOWN_BLOCKERS, e["blocked_on"])
                self.assertTrue(set(e["differences"]) <= DIFFS)
                if e["status"] != "not_attempted":
                    self.assertTrue(DRIVE_KEYS <= set(e), DRIVE_KEYS - set(e))
                    self.assertTrue(set(e["requires_escapes"]) <= KNOWN_ESCAPES)
                if e["status"] == "blocked":
                    self.assertTrue(e["blocked_on"])
                    self.assertEqual(e["packets"], [])
                    self.assertEqual(e["verified"], "untested")
                if e["status"] in ("equivalent", "glass"):
                    self.assertTrue(e["packets"])
                    self.assertTrue(e["modes"])
                # glass = hand-written panels.yaml data, or generated data whose mode 0 has an
                # on-glass report (GlassReports below); status keeps saying where the bytes came from
                seen = bool(e.get("modes")) and e["modes"][0].get("verified") == "glass"
                self.assertEqual(e["verified"] == "glass", e["status"] == "glass" or seen)
                if e["status"] == "equivalent":
                    self.assertEqual(e["verified"], "glass" if seen else "equivalent")

    def test_legacy_identity(self):
        """Old clients pick host-side colour codes from panel_ic_type + colour scheme."""
        for key, e in PRESETS["panels"].items():
            with self.subTest(key=key):
                leg = e["legacy"]
                self.assertEqual(leg["panel_ic_type"], e["panel_ic_type"])
                self.assertIsInstance(leg["color_scheme"], int)
                web = IDS[key]["preset_color_scheme"]
                if web is not None:
                    self.assertEqual(leg["color_scheme"], web)

    def test_target_views(self):
        for key, e in PRESETS["panels"].items():
            if e["status"] == "not_attempted":
                continue
            with self.subTest(key=key):
                self.assertEqual(set(e["targets"]), set(CLASSES))
                d = e["targets"]["default"]
                for k in ("status", "verified", "packets", "framed_hex", "drive_bytes", "modes"):
                    self.assertEqual(e[k], d[k], k)          # top level = the default class
                for cls, v in e["targets"].items():
                    self.assertIn(v["status"], STATUS)
                    self.assertEqual(v["status"] == "blocked", bool(v["blocked_on"]))
                    if v["status"] == "blocked":
                        self.assertEqual(v["packets"], [])
                    for m in v["modes"]:
                        self.assertTrue(m["fits"][cls], (cls, m["name"]))
                self.assertEqual(e["fits_target"]["bg22"],
                                 e["targets"]["bg22"]["packets"] == e["packets"] and e["status"] != "blocked")
                bg = e["targets"]["bg22"]["status"] == "blocked"
                self.assertEqual(key in PRESETS["bg22_unavailable"], bg)
                self.assertFalse(bg)
                self.assertEqual(e.get("alternatives") or [], [])   # field kept, never emitted

    def test_glass_set(self):
        self.assertEqual({k for k, e in PRESETS["panels"].items()
                          if e["status"] == "glass" and not e.get("alias_of")}, GLASS)

    def test_names_unique(self):
        names = PRESETS["names"]
        self.assertEqual(len(set(names.values())), len(names))
        for n, k in names.items():
            self.assertEqual(PRESETS["panels"][k]["name"], n)

    def test_aliases(self):
        for key, e in PRESETS["panels"].items():
            if e.get("alias_of"):
                tgt = PRESETS["panels"][e["alias_of"]]
                self.assertEqual(e["packets"], tgt["packets"])
                self.assertIn(key, tgt["aliases"])


class Layout(unittest.TestCase):
    """Packet bodies against the opendisplay_structs.h layout od_epd_cfg.c parses."""

    def test_framing_and_bodies(self):
        for key, e in PRESETS["panels"].items():
            for cls, v in views(e):
                if v["packets"]:
                    with self.subTest(key=key, cls=cls, variant=v.get("variant")):
                        self.check_view(v, CLASSES[cls])
                        if merged(v):
                            # an experimental set never reaches a class that cannot inflate it
                            self.assertTrue(CLASSES[cls]["inflate"] or not G.compressed_packets(packets(v)))

    def test_ssd16xx_uses_its_own_temperature_sensor(self):
        """After a reset register 0x18 names an outside sensor, which no display has: a refresh that
        loads the temperature (0x22 bit 5) needs 18 80 first."""
        for key, e in PRESETS["panels"].items():
            for cls, v in views(e) if e.get("controller") == "SSD16xx" else ():
                for _, i, b in packets(v):
                    if i != P.PKT_MODE:
                        continue
                    reg = {}
                    for s in P.walk_seq(P.mode_seq(b)[0]):
                        if s[:2] in (("cmd", 0x12), ("pin", P.PINREF_RESET)):
                            reg = {}
                        elif s[0] == "cmd":
                            reg[s[1]] = s[2]
                            if s[1] == 0x20 and reg[0x22][0] & 0x20:
                                with self.subTest(key=key, cls=cls, mode=b[2:14].rstrip(b"\0")):
                                    self.assertEqual(reg.get(0x18), b"\x80")

    def test_first_row_and_gray_planes_of_0x0045(self):
        """A picture starts on the first row of the window, and the gray planes go out as 0x26, 0x24."""
        for cls, v in PRESETS["panels"]["0x0045"]["targets"].items():
            modes = {b[2:14].rstrip(b"\0"): P.walk_seq(P.mode_seq(b)[0])
                     for _, i, b in packets(v) if i == P.PKT_MODE}
            for name, planes in ((b"full", [0x24]), (b"gray4", [0x26, 0x24])):
                with self.subTest(cls=cls, mode=name):
                    steps = modes[name]
                    images = [n for n, s in enumerate(steps) if s[0] == "image"]
                    self.assertEqual([steps[n - 1][1] for n in images], planes)
                    row = {s[1]: s[2][:2] for s in steps[:images[0]] if s[0] == "cmd"}
                    self.assertEqual(row[0x4F], row[0x45])

    def test_full_of_0x003b_sets_the_booster_before_power_on(self):
        """The maker's 0x06 setting, which the controller keeps for the whole picture."""
        for cls, v in PRESETS["panels"]["0x003B"]["targets"].items():
            with self.subTest(cls=cls):
                full = next(P.walk_seq(P.mode_seq(b)[0]) for _, i, b in packets(v)
                            if i == P.PKT_MODE and b[2:14].rstrip(b"\0") == b"full")
                self.assertIn(("cmd", 0x06, bytes.fromhex("17172817")), full[:full.index(("cmd", 0x04, b""))])

    def check_view(self, e: dict, caps: dict):
        if True:
            if True:
                pk = packets(e)
                blob = bytes.fromhex(e["framed_hex"])
                self.assertEqual(blob, b"".join(P.frame(n, i, b) for n, i, b in pk))
                self.assertEqual([(i, b) for _, i, b in P.parse_framed(blob)], [(i, b) for _, i, b in pk])
                ids = [i for _, i, _ in pk]
                self.assertEqual(ids[0], P.PKT_PANEL)
                self.assertEqual(ids, sorted(ids, key=[P.PKT_PANEL, P.PKT_MODE, P.PKT_LUT, P.PKT_CAL].index))
                modes = [b for _, i, b in pk if i == P.PKT_MODE]
                # slot id -> table as the device holds it (a deflated slot, bit 7, inflated)
                luts = {b[1] & 0x0F: zlib.decompress(b[4:], -15) if b[1] & 0x80 else b[4:]
                        for _, i, b in pk if i == P.PKT_LUT}
                pan = next(b for _, i, b in pk if i == P.PKT_PANEL)
                mx = merged(e)
                # 0xB1
                self.assertIn(len(pan) - 13 - pan[12], (0, 9))      # optional 0xB1 tail v1
                if len(pan) > 13 + pan[12]:
                    tail = pan[13 + pan[12]:]
                    if mx:   # the set's lut_family and busy timeout in seconds
                        rp = REFRESH[mx["set"]]
                        self.assertEqual((tail[0], tail[7], tail[8]), (1, rp["lut_family"], rp["busy_timeout_s"]))
                    else:   # a derived BW entry's budget tail: no lut_family, ms timeout, partial costs 1
                        self.assertEqual((tail[0], tail[7], tail[8]), (1, 0, 0))
                        self.assertEqual([P.mode_seq(m)[1][2:3] for m in modes
                                          if m[2:14].rstrip(b"\0") == b"partial"], [b"\x01"])
                self.assertLessEqual(pan[12], P.SLEEP_MAX)
                idx = [m[1] for m in modes]
                self.assertEqual(idx, sorted(set(idx)))
                self.assertEqual(pan[11], idx[-1] + 1)
                if not mx:   # gaps only where a set's mode was left out
                    self.assertEqual(idx, list(range(len(modes))))
                self.assertTrue(pan[2] in (0, 1))
                self.assertGreater(struct.unpack_from("<H", pan, 3)[0], 0)
                self.assertTrue(all(c < 4 for c in pan[7:11]))
                if pan[12]:
                    self.assertLessEqual(P.count_steps(P.walk_seq(pan[13:])), P.MAX_STEPS)
                # 0xAE
                for m in modes:
                    seq, mtail = P.mode_seq(m)
                    # optional 0xAE tail v1: 4 B, + hold_mask, + held_k_code
                    self.assertIn(len(mtail), (0, 4, 5, 6) if mx else (0, 4))
                    self.assertLessEqual(len(seq), caps["seq_max"])
                    self.assertTrue(1 <= m[15] <= 8)
                    self.assertIn(0, m[2:14])                     # NUL-terminated name
                    steps = P.walk_seq(seq)
                    self.assertLessEqual(P.count_steps(steps), caps["max_steps"])
                    if not caps["window"]:
                        self.assertFalse(any(s[0] in ("window", "fill") for s in steps))
                    for s in steps:
                        if s[0] == "window":
                            self.assertTrue(2 <= len(s[1]) <= 32)
                            self.assertEqual(s[1][0][0], P.WIN_LIT)
                    self.assertTrue(any(s[0] in ("image", "slice") for s in steps))
                    for p in range(m[15]):
                        s = m[19 + p]
                        if s != 0xFF:
                            self.assertIn(s, luts)
                    for s in steps:
                        if s[0] == "lutslice":
                            self.assertLessEqual(s[1] + s[2], len(luts[m[19]]))
                # 0xAF
                for _, i, b in pk:
                    if i != P.PKT_LUT:
                        continue
                    self.assertLess(b[1] & 0x0F, P.MAX_LUT_SLOTS)
                    # a deflated slot inflates into a LUT cache entry (OD_LUT_MAX_BYTES, od_epd_lut.h)
                    self.assertTrue(7 <= len(luts[b[1] & 0x0F]) <= (1024 if b[1] & 0x80 else P.LUT_MAX))
                    self.assertTrue(4 + 7 <= len(b) <= 4 + P.LUT_MAX)
                    self.assertEqual(struct.unpack_from("<H", b, 2)[0], P.crc16_ccitt(b[4:]))
                # 0xB0: head + 8-byte entries + the 6-byte absolute white when bit3 is set
                for _, i, b in pk:
                    if i == P.PKT_CAL:
                        tail = 6 if b[2] & P.CAL_FLAG_ABS_WHITE else 0
                        self.assertEqual(len(b), 4 + 8 * b[3] + tail)
                        if tail:   # an absolute paper white, darker than the media-relative 100
                            self.assertTrue(30 <= struct.unpack_from("<h", b, len(b) - 6)[0] / 100 <= 90)


class Mode0Invariant(unittest.TestCase):
    """Mode 0 is the fallback for clients that know nothing about modes (docs/
    CONFIG_DRIVEN_DISPLAY.md, "Mode conventions"): every preset's first 0xAE with mode_index 0
    exists, is single-pass, renders 0x20's color_scheme (or 0xFF), and that scheme is the one a
    2.x client derives from the legacy entry, so the 2.x frame is what mode 0 consumes. The
    names "fast" and "partial" are reserved for those refresh kinds."""

    def test_every_preset(self):
        for key, e in PRESETS["panels"].items():
            for cls, v in views(e):
                if not v["packets"]:
                    continue
                with self.subTest(key=key, cls=cls, variant=v.get("variant")):
                    pk = packets(v)
                    modes = [b for _, i, b in pk if i == P.PKT_MODE]
                    mode0 = next((m for m in modes if m[1] == 0), None)
                    self.assertIsNotNone(mode0, "no 0xAE with mode_index 0")
                    self.assertEqual(mode0[15], 1, "mode 0 must be single-pass")
                    self.assertIn(mode0[14], (0xFF, e["color_scheme"]))
                    if e["legacy"].get("color_scheme") is not None:
                        # 2.x's BWGBRY_SPLIT (8) is BWGBRY (4) + frame_split HALVES in 3.0
                        legacy = e["legacy"]["color_scheme"]
                        if legacy == 8:
                            self.assertEqual(e.get("frame_layout"), {"frame_split": 1})
                            legacy = 4
                        self.assertEqual(e["color_scheme"], legacy)
                    for m in modes:
                        name = m[2:14].split(b"\0", 1)[0].decode().lower()
                        if name in ("fast", "partial"):
                            meta = next(x for x in v["modes"] if x["index"] == m[1])
                            self.assertEqual(meta["refresh"], name)
                    self.assertEqual(len({m[1] for m in modes}), len(modes), "duplicate mode_index")


class Size(unittest.TestCase):
    def test_budget(self):
        base = PRESETS["caps"]["typical_base_config_bytes"]
        for key, e in PRESETS["panels"].items():
            if e["status"] == "not_attempted":
                continue
            with self.subTest(key=key):
                blob = bytes.fromhex(e["framed_hex"])
                self.assertEqual(e["drive_bytes"], len(blob))
                for tgt in ("bg22", "esp32", "nordic"):
                    self.assertEqual(e["fits"][tgt], base + len(blob) <= PRESETS["caps"][tgt])
                for cls, v in views(e):
                    if v["packets"]:
                        self.assertTrue(base + v["drive_bytes"] <= CLASSES[cls]["config"], cls)


@unittest.skipUnless(HAVE_CC, "no C compiler")
class Equivalence(unittest.TestCase):
    """The views run through the real od_epd for every target class."""

    @classmethod
    def setUpClass(cls):
        for c in CLASSES:
            P.build_replay(c)

    def test_window_mode_runs_on_bg22(self):
        """The bg22 view keeps WINDOW/FILL modes, and the BG22-built interpreter runs them."""
        e = PRESETS["panels"]["0x001F"]
        m = next(m for m in e["targets"]["bg22"]["modes"] if m["window"])
        t = e["targets"]["bg22"]
        rc, _ = P.replay(bytes.fromhex(t["framed_hex"]), str(m["index"]), "bg22", [e["width"], e["height"]])
        self.assertEqual(rc, 0)

    def test_partial_of_0x003b_drives_only_changed_pixels(self):
        """Pixels that keep their colour, the border and VCOM rest; a change is one 30-frame push; VCOM is set."""
        rest, white, black = (bytes([level, 30, 1, 0, 0, 1]).ljust(42, b"\0") for level in (0x00, 0x80, 0x40))
        for cls, v in PRESETS["panels"]["0x003B"]["targets"].items():
            with self.subTest(cls=cls):
                steps = next(P.walk_seq(P.mode_seq(b)[0]) for _, i, b in packets(v)
                             if i == P.PKT_MODE and b[2:14].rstrip(b"\0") == b"partial")
                self.assertNotIn("pin", [s[0] for s in steps])   # a reset would clear the registers
                sent = dict(s[1:] for s in steps if s[0] == "cmd")
                self.assertEqual([sent.get(r) for r in (0x00, 0x82, *range(0x20, 0x26))],
                                 [b"\x3f", b"\x26", rest, rest, white, black, rest, rest])

    def test_long_double_init_runs_on_bg22(self):
        """Full flows longer than the old 128 B BG22 cap (the doubled bb_epaper init) now run there
        unchanged: same full-mode packet as the default class, replayed by the BG22 build."""
        e = next(e for e in PRESETS["panels"].values()
                 if e.get("modes") and e["modes"][0]["seq_bytes"] > 128 and "bg22" in e.get("targets", {})
                 and e["targets"]["bg22"]["status"] == "equivalent")
        self.assertEqual(e["targets"]["bg22"]["status"], "equivalent")
        full = e["modes"][0]
        self.assertEqual(full["name"], "full")
        self.assertGreater(full["seq_bytes"], 128)
        rc, _ = P.replay(bytes.fromhex(e["framed_hex"]), "0", "bg22", [e["width"], e["height"]])
        self.assertEqual(rc, 0)

    def test_glass_entries_run(self):
        """The hand-written sequences must walk cleanly in od_epd, every pass."""
        for key in GLASS:
            e = PRESETS["panels"][key]
            blob = bytes.fromhex(e["framed_hex"])
            for cls in CLASSES:
                geom = [e["width"], e["height"]]
                for m in e["modes"]:
                    with self.subTest(key=key, cls=cls, mode=m["name"]):
                        rc, lines = P.replay(blob, str(m["index"]), cls, geom)
                        self.assertEqual(rc, 0)
                        self.assertEqual(sum(1 for x in lines if x.startswith("M pass")), m["passes"])
                rc, _ = P.replay(blob, "sleep", cls, geom)
                self.assertEqual(rc, 0)

    def test_provisional_entries(self):
        """A provisional panels.yaml entry encodes and walks cleanly in od_epd for every class,
        and stays out of the glass set and the generated presets."""
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML not installed")
        doc = yaml.safe_load((P.PANELS / "panels.yaml").read_text())
        prov = [e for e in doc["panels"] if e.get("status") == "provisional"]
        self.assertTrue(prov)
        for ent in prov:
            key = f"0x{int(str(ent['id']), 0):04X}"
            self.assertNotIn(key, GLASS)
            self.assertNotIn(key, PRESETS["panels"])
            blob = G.frame_all(P.yaml_panel_packets(ent, {}, {"entries": []}))
            geom = [ent["geometry"]["width"], ent["geometry"]["height"]]
            for cls in CLASSES:
                for mi, m in enumerate(ent["modes"]):
                    with self.subTest(key=key, cls=cls, mode=m["name"]):
                        rc, lines = P.replay(blob, str(mi), cls, geom)
                        self.assertEqual(rc, 0, lines)
                        self.assertEqual(sum(1 for x in lines if x.startswith("M pass")), m["passes"])
                rc, _ = P.replay(blob, "sleep", cls, geom)
                self.assertEqual(rc, 0)

    def test_recorded_verdicts_match(self):
        """The equivalence block in the JSON is what a fresh replay gives."""
        for key, e in PRESETS["panels"].items():
            for cls, v in (e.get("targets") or {}).items():
                eq = v.get("equivalence") or (e["equivalence"] if cls == "default" else None)
                if v["status"] in ("equivalent", "differs"):
                    self.assertEqual(eq["all_equal"], v["status"] == "equivalent", (key, cls))


def yaml_entries() -> dict[str, dict]:
    try:
        import yaml
    except ImportError:
        raise unittest.SkipTest("PyYAML not installed")
    doc = yaml.safe_load((P.PANELS / "panels.yaml").read_text())
    return {f"0x{int(str(e['id']), 0):04X}": e for e in doc["panels"]}


def website_packets(key: str, ent: dict) -> list[dict]:
    """The website's packets for one glass entry, with this repo's deliberate differences applied:
    the 0xAE tail that flags an experimental mode (the device ignores it), the enforced
    temperature windows (pdlib.custom_window): an experimental mode's window clipped to
    CUSTOM_WINDOW_C with policy SUBSTITUTE, and none on mode 0, the stock-full fallback; and
    the 0xB0 of every mode that names a `palette` in panels.yaml, built from that palette source
    in place of the website's (which has none for single-pass modes)."""
    own = {mi for mi, m in enumerate(ent["modes"]) if m.get("palette") is not None}
    out = []
    cals = []
    for p in WEB[key]["drivePackets"]:
        raw = bytes.fromhex(p["raw"])
        if p["pid"] == "176":
            if raw[1] not in own:
                cals.append((raw[1], raw))
            continue
        if p["pid"] == "174":
            name = raw[2:14].rstrip(b"\0").decode()
            if raw[1] == 0:
                raw = raw[:16] + bytes(3) + raw[19:]
            if name in P.EXPERIMENTAL_YAML_MODES:
                tmin, tmax = P.custom_window(*struct.unpack_from("<bb", raw, 16))
                raw = raw[:16] + struct.pack("<bbB", tmin, tmax, P.POLICY_SUBSTITUTE) + raw[19:]
                raw += P.mode_tail(P.MODE_EXPERIMENTAL, P.EXPERIMENTAL_YAML_MODES[name])
        out.append({"pid": p["pid"], "raw": raw.hex()})
    for mi in own:
        m = ent["modes"][mi]
        cals.append((mi, P.cal_body(mi, P.mode_palette(ent, m, {}), measured=False,
                                    abs_white=P.mode_abs_white(m, {}))))
    out += [{"pid": "176", "raw": raw.hex()} for _, raw in sorted(cals, key=lambda c: c[0])]
    return out


class Untested(unittest.TestCase):
    """panels.yaml entries with `status: untested`: hand-written, with no website counterpart."""

    def test_untested_entries(self):
        ents = {k: e for k, e in yaml_entries().items() if e.get("status") == "untested"}
        self.assertEqual(set(ents), {"0x0026", "0x0033", "0x0050"})
        for key in ents:
            e = PRESETS["panels"][key]
            with self.subTest(key=key):
                self.assertEqual(e["status"], "untested")
                seen = e["modes"][0].get("verified") == "glass"     # glass_reports.yaml
                self.assertEqual(e["verified"], "glass" if seen else "untested")
                self.assertNotIn(key, GLASS)
                for cls in CLASSES:
                    self.assertEqual(e["targets"][cls]["status"], "untested", cls)


class SplitFrame(unittest.TestCase):
    """Entries with `frame_split` HALVES ship their frame layout, and every sequence walks
    cleanly in od_epd for every class with one IMAGE_SLICE per half."""

    def test_split_entries(self):
        ents = {k: e for k, e in yaml_entries().items()
                if (e.get("frame_layout") or {}).get("frame_split") == 1}
        self.assertEqual(set(ents), {"0x0033", "0x004E"})
        for key, ent in ents.items():
            e = PRESETS["panels"][key]
            with self.subTest(key=key):
                self.assertEqual(e.get("frame_layout"), ent["frame_layout"])
                for cls in CLASSES:
                    blob = bytes.fromhex(e["targets"][cls]["framed_hex"])
                    for m in e["targets"][cls]["modes"]:
                        rc, out = P.replay(blob, str(m["index"]), cls, [e["width"], e["height"]])
                        self.assertEqual(rc, 0, (cls, m["name"], out[-3:]))
                        # one IMAGE_SLICE per half, in order, and no whole-frame IMAGE
                        self.assertEqual([ln.split()[1:3] for ln in out if ln.startswith("I")],
                                         [["0", "2"], ["1", "2"]], out)

    def test_crowpanel_fast_footer(self):
        """0x0033 `fast` after its second half: the second memory taken as 0, then the waveform
        loaded in the same step as the refresh. A plain 22 C7 changed nothing on the glass."""
        e = PRESETS["panels"]["0x0033"]
        for cls in CLASSES:
            with self.subTest(cls=cls):
                fast = next(m for m in e["targets"][cls]["modes"] if m["name"] == "fast")
                rc, out = P.replay(bytes.fromhex(e["targets"][cls]["framed_hex"]), str(fast["index"]),
                                   cls, [e["width"], e["height"]])
                self.assertEqual(rc, 0, out[-3:])
                last = max(i for i, ln in enumerate(out) if ln.startswith("I"))
                self.assertEqual([ln.split()[:2] for ln in out[last + 1:]],
                                 [["B"], ["C", "21"], ["D", "4010"], ["C", "22"], ["D", "d7"], ["C", "20"], ["B"]])


class Glass(unittest.TestCase):
    def test_byte_identical_with_website(self):
        ents = yaml_entries()
        waves = {w: (P.PANELS / "waves" / f"{w}.bin").read_bytes() for w in ("wave_colour", "wave_edit")}
        pal = json.loads((P.PANELS / "palettes" / "palette16_photo_ODBEEBA6.json").read_text())
        for key in GLASS:
            with self.subTest(key=key):
                e = PRESETS["panels"][key]
                mx = merged(e["targets"]["default"])
                if mx:   # the stock bytes the set was built on are the website's
                    yp = P.yaml_panel_packets(ents[key], waves, pal)
                    self.assertEqual(hashlib.sha256(G.frame_all(yp)).hexdigest(), mx["base_framed_sha256"])
                    mine = [{"pid": str(pid), "raw": b.hex()} for _, pid, b in yp]
                else:
                    mine = [{"pid": str(p["id"]), "raw": p["body_hex"]} for p in e["packets"]]
                self.assertEqual(mine, website_packets(key, ents[key]))

    def test_yaml_encoder_reproduces_website(self):
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML not installed")
        doc = yaml.safe_load((P.PANELS / "panels.yaml").read_text())
        waves = {w: (P.PANELS / "waves" / f"{w}.bin").read_bytes() for w in ("wave_colour", "wave_edit")}
        pal = json.loads((P.PANELS / "palettes" / "palette16_photo_ODBEEBA6.json").read_text())
        for ent in doc["panels"]:
            if ent.get("status") in ("provisional", "untested"):
                continue  # not on the website; test_provisional_entries / Untested cover them
            key = f"0x{int(str(ent['id']), 0):04X}"
            with self.subTest(key=key):
                mine = [{"pid": str(pid), "raw": b.hex()} for _, pid, b in P.yaml_panel_packets(ent, waves, pal)]
                self.assertEqual(mine, website_packets(key, ent))

    def test_colour16_is_flagged_experimental(self):
        for key in GLASS16:
            with self.subTest(key=key):
                e = PRESETS["panels"][key]
                flagged = {m["name"] for m in e["modes"] if m.get("experimental")}
                mx = merged(e["targets"]["default"])
                extra = set(mx["modes"]) if mx else set()
                self.assertEqual(flagged, {"colour16"} | extra)
                for p in e["packets"]:
                    if p["id"] != 174:
                        continue
                    raw = bytes.fromhex(p["body_hex"])
                    tail = P.mode_seq(raw)[1]
                    name = raw[2:14].rstrip(b"\0").decode()
                    if name in extra:   # tail v1, EXPERIMENTAL set
                        self.assertEqual(tail[:2], bytes([1, 1]), (key, name))
                    else:
                        self.assertEqual(tail, bytes([1, 1, 1, 0xFF]) if name == "colour16" else b"", (key, name))

    def test_waves_match_website(self):
        for key in GLASS16:
            luts = [bytes.fromhex(p["raw"])[4:] for p in WEB[key]["drivePackets"] if p["pid"] == "175"]
            self.assertEqual(luts, [(P.PANELS / "waves" / f"{w}.bin").read_bytes()
                                    for w in ("wave_colour", "wave_edit")])


@unittest.skipUnless(os.environ.get("OD_PANELS_STALE") == "1", "set OD_PANELS_STALE=1")
class DisplayPresets(unittest.TestCase):
    """tests/host/display_presets.inc and ee02_spectra_preset.inc are copied from this database;
    catch them drifting."""
    WANT = (("display_presets.inc", "EP29YR", "0x001E", None),
            ("display_presets.inc", "EP42B", "0x0002", "bg22"),
            ("ee02_spectra_preset.inc", "EP133S", "0x0042", None))

    def test_inc_matches_database(self):
        import re
        for inc, name, pid, cls in self.WANT:
            src = (REPO / "tests" / "host" / inc).read_text()
            m = re.search(r"k_preset_%s\[\] = \{(.*?)\};" % name, src, re.S)
            self.assertIsNotNone(m, name)
            got = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1))).hex()
            ent = PRESETS["panels"][pid]
            want = ent["framed_hex"] if cls is None else ent["targets"][cls]["framed_hex"]
            self.assertEqual(got, want, f"{name} ({pid}, {cls or 'default'}) is stale")


class NativeControllers(unittest.TestCase):
    """0xB3 for the IT8951 / FastEPD parallel ids: the ESP32 firmware selects those drivers from
    this packet only, so every legacy id that had one needs an entry with the same parameters."""
    # id: (class, flags, vcom_mv, parallel_panel, miso, en, ite_en)
    WANT = {3000: (1, 0x05, 1500, 0, 8, 11, 21), 3001: (1, 0x07, 1500, 0, 8, 11, 21),
            3002: (2, 0, 0, 1, 0xFF, 0xFF, 0xFF), 3003: (2, 0, 0, 2, 0xFF, 0xFF, 0xFF),
            3004: (2, 0, 0, 3, 0xFF, 0xFF, 0xFF), 3005: (1, 0x04, 0, 0, 13, 23, 23)}

    def test_entries(self):
        nc = PRESETS["native_controllers"]
        self.assertEqual({e["panel_ic_type"] for e in nc.values()}, set(self.WANT))
        for key, e in nc.items():
            self.assertEqual(key, "0x%04X" % e["panel_ic_type"])
            pk = e["packets"][0]
            b = bytes.fromhex(pk["body_hex"])
            self.assertEqual((pk["id"], pk["number"], len(b)), (0xB3, 0, 12), key)
            self.assertEqual(e["framed_hex"],
                             "".join(P.frame(p["number"], p["id"], bytes.fromhex(p["body_hex"])).hex()
                                     for p in e["packets"]), key)
            self.assertEqual((b[0], b[1], b[6], b[11]), (0, 0, 0x7F, 0), key)
            got = (b[2], b[3], b[4] | b[5] << 8, b[7], b[8], b[9], b[10])
            self.assertEqual(got, self.WANT[e["panel_ic_type"]], key)
            self.assertNotIn(key, PRESETS["panels"])

    # The E1003 carries native modes; every other native board only its 0xB3.
    MODES = {3000: 13, 3001: 13}

    def test_native_modes(self):
        for key, e in PRESETS["native_controllers"].items():
            modes = [pk for pk in e["packets"][1:] if pk["id"] == 0xAE]
            self.assertEqual(len(modes), self.MODES.get(e["panel_ic_type"], 0), key)
            names = set()
            for i, pk in enumerate(modes):
                b = bytes.fromhex(pk["body_hex"])
                name = b[2:14].rstrip(b"\0").decode()
                with self.subTest(key=key, mode=name):
                    self.assertEqual((pk["id"], pk["number"], b[0], b[1]), (0xAE, i, 0, i))
                    self.assertEqual(b[35:37], b"\0\0")                # seq_len 0
                    tail = b[37:]
                    if b[19] == 0xFE:                                # load-state: no rectangle
                        self.assertEqual(tail, b"")
                    else:
                        # [1][AREA 2 | FAST 4][cost 0][scrub none][hold 0][held_k none][rect_align]: GC16 and
                        # INIT draw from nothing, every other waveform against the record.
                        flags = 0x02 if b[19] in (0, 2) else 0x04
                        align = 2 if b[14] == 6 else 0
                        self.assertEqual(tail, bytes([1, flags, 0, 0xFF, 0, 0xFF, align]))
                    self.assertEqual(b[15], 1)                       # one pass
                    self.assertIn(b[14], (0xFF, 0, 6))               # inherit, MONO, GRAY16
                    self.assertTrue(b[19] <= 7 or b[19] == 0xFE, b[19])
                    # lut_slot[1]: INIT drawn before GC16 (mode 0), else none
                    self.assertIn(b[20], (0x00, 0xFF) if b[19] == 2 else (0xFF,))
                    self.assertEqual(b[21:27], b"\xff" * 6)
                    self.assertNotIn(name, ("fast", "partial"))     # reserved host names
                    names.add(name)
            if modes:
                first = bytes.fromhex(modes[0]["body_hex"])
                # mode 0: INIT then GC16 at 0x20's scheme
                self.assertEqual((first[14], first[19], first[20]), (0xFF, 2, 0), key)
                self.assertTrue({"load", "loadbw"} <= names, key)
            self.check_palettes(key, e["packets"], modes)

    def check_palettes(self, key, packets, modes):
        """One 0xB0 per mode with its own scheme, after every mode: GRAY16 16 entries of 4-bit
        codes 0..15, MONO 2 of 2-bit codes 0, 1; not measured on the device's unit; L* rising."""
        cals = [bytes.fromhex(pk["body_hex"]) for pk in packets if pk["id"] == 0xB0]
        self.assertEqual([pk["id"] for pk in packets[1 + len(modes):]], [0xB0] * len(cals), key)
        by_mode = {c[1]: c for c in cals}
        self.assertEqual(len(by_mode), len(cals), key)
        for m in modes:
            b = bytes.fromhex(m["body_hex"])
            name = b[2:14].rstrip(b"\0").decode()
            want = b[14] in (0, 6) and b[19] != 0xFE and name != "du4"
            with self.subTest(key=key, palette=name):
                self.assertEqual(b[1] in by_mode, want)
                if not want:
                    continue
                c = by_mode[b[1]]
                n = 16 if b[14] == 6 else 2
                flags = (0x04 if n == 16 else 0x00) | P.CAL_FLAG_ABS_WHITE
                self.assertEqual(c[:4], bytes([0, b[1], flags, n]))
                self.assertEqual(len(c), 4 + 8 * n + 6)
                ents = [struct.unpack_from("<Hhhh", c, 4 + 8 * k) for k in range(n)]
                self.assertEqual([e[0] for e in ents], list(range(n)))
                self.assertEqual([e[1] for e in ents], sorted(e[1] for e in ents))
                self.assertEqual(ents[-1][1:], (10000, 0, 0))


class Nrf52811Presets(unittest.TestCase):
    """panels/nrf52811/presets.yaml -> drive_presets_nrf52811.json (gen_nrf52811.py): same schema,
    glass entries only, ids in their own block, 0xB0 in two-plane panel codes."""

    def test_shape(self):
        d = json.loads((P.GENERATED / "drive_presets_nrf52811.json").read_text())
        self.assertEqual((d["schema"], d["schema_version"]), ("opendisplay.drive_presets", 1))
        self.assertTrue(d["provisional_ids"])
        self.assertTrue(d["panels"])
        for key, e in d["panels"].items():
            with self.subTest(key=key):
                self.assertEqual(key, f"0x{e['panel_ic_type']:04X}")
                self.assertTrue(0xE000 <= e["panel_ic_type"] <= 0xE1FF)
                self.assertNotIn(key, PRESETS["panels"])
                self.assertEqual(e["status"], "glass")
                self.assertTrue(e["packets"])
                self.assertTrue(e["equivalence"]["all_equal"])

    def test_palette_codes(self):
        """black 0, white 1, the colour 3 (both planes set), cal_flags bit0 clear."""
        d = json.loads((P.GENERATED / "drive_presets_nrf52811.json").read_text())
        n = 0
        for key, e in d["panels"].items():
            for p in e["packets"]:
                if p["id"] != P.PKT_CAL:
                    continue
                b = bytes.fromhex(p["body_hex"])
                with self.subTest(key=key):
                    self.assertEqual((b[0], b[1], b[2] & 1), (0, 0, 0))
                    codes = [b[4 + 8 * i] | b[5 + 8 * i] << 8 for i in range(b[3])]
                    self.assertEqual(codes, [0, 1, 3][:b[3]])
                    n += 1
        self.assertGreater(n, 0)

    def test_generated_is_current(self):
        import subprocess
        r = subprocess.run([sys.executable, str(P.PANELS / "tools" / "gen_nrf52811.py"), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


class GlassReports(unittest.TestCase):
    """panels/glass_reports.yaml -> per-mode `verified: glass` on generated entries."""

    @staticmethod
    def view(framed: bytes, status: str = "equivalent") -> dict:
        return {"status": status, "verified": "equivalent" if status == "equivalent" else status,
                "framed_hex": framed.hex(),
                "modes": [{"index": 0, "name": "full"}, {"index": 1, "name": "fast"}]}

    @staticmethod
    def report(framed: bytes, modes: list[str], cls: str = "default") -> dict:
        import hashlib
        return {"panel": "0x0037", "target_class": cls, "modes": modes,
                "framed_sha256": hashlib.sha256(framed).hexdigest(), "board": "EN05",
                "firmware": "3.0.2", "date": "2026-11-18", "reporter": "someone", "source": "#105"}

    def test_matching_report_marks_only_its_modes(self):
        v = {"default": self.view(b"\x01\x02"), "bg22": self.view(b"\x01\x02")}
        stale = G.apply_glass_reports("0x0037", v, [self.report(b"\x01\x02", ["full"])])
        self.assertEqual(stale, [])
        d = v["default"]
        self.assertEqual([m["verified"] for m in d["modes"]], ["glass", "equivalent"])
        self.assertEqual(d["verified"], "glass")
        self.assertEqual(d["status"], "equivalent")
        self.assertEqual(len(d["glass_reports"]), 1)
        self.assertNotIn("panel", d["glass_reports"][0])
        # the report named the default class: bg22 is not proven by it
        self.assertEqual(v["bg22"]["verified"], "equivalent")
        self.assertEqual(v["bg22"]["glass_reports"], [])

    def test_non_default_mode_leaves_entry_unproven(self):
        v = {"default": self.view(b"\x01")}
        G.apply_glass_reports("0x0037", v, [self.report(b"\x01", ["fast"])])
        self.assertEqual([m["verified"] for m in v["default"]["modes"]], ["equivalent", "glass"])
        self.assertEqual(v["default"]["verified"], "equivalent")

    def test_changed_bytes_are_not_inherited(self):
        v = {"default": self.view(b"\x01\x03")}
        r = self.report(b"\x01\x02", ["full"])
        self.assertEqual(G.apply_glass_reports("0x0037", v, [r]), [r])
        self.assertEqual(v["default"]["verified"], "equivalent")
        self.assertEqual(v["default"]["glass_reports"], [])

    def test_unknown_mode_is_an_error(self):
        v = {"default": self.view(b"\x01")}
        with self.assertRaises(SystemExit):
            G.apply_glass_reports("0x0037", v, [self.report(b"\x01", ["partial"])])

    def test_hand_written_glass_modes(self):
        v = {"default": self.view(b"\x01", status="glass")}
        G.apply_glass_reports("0x001E", v, [])
        self.assertEqual([m["verified"] for m in v["default"]["modes"]], ["glass", "glass"])

    def test_committed_reports_are_applied(self):
        for key, e in PRESETS["panels"].items():
            for cls, v in (e.get("targets") or {}).items():
                with self.subTest(key=key, cls=cls):
                    self.assertIsInstance(v.get("glass_reports"), list)
                    for m in v["modes"]:
                        self.assertIn(m["verified"], VERIFIED)
                    sha = hashlib.sha256(bytes.fromhex(v["framed_hex"])).hexdigest()
                    names = {m["name"] for m in v["modes"]}
                    stock = {m["name"] for m in v["modes"] if not m.get("experimental_note")}
                    for r in v["glass_reports"]:
                        if r.get("on_stock_bytes"):   # taken before the set was merged: stock modes only
                            self.assertEqual(r["framed_sha256"], merged(v)["base_framed_sha256"])
                            self.assertTrue(set(r["modes"]) <= stock)
                        else:
                            self.assertEqual(r["framed_sha256"], sha)
                        self.assertTrue(set(r["modes"]) <= names)
        for r in G.load_glass_reports():
            with self.subTest(report=r["panel"]):
                v = PRESETS["panels"][r["panel"]]["targets"][r["target_class"]]
                sha = hashlib.sha256(bytes.fromhex(v["framed_hex"])).hexdigest()
                applied = any(x["framed_sha256"] == r["framed_sha256"] and x["date"] == r["date"]
                              and x["board"] == r["board"] for x in v["glass_reports"])
                mx = merged(v)
                stock = {m["name"] for m in v["modes"] if not m.get("experimental_note")}
                self.assertEqual(applied, sha == r["framed_sha256"] or bool(
                    mx and mx["base_framed_sha256"] == r["framed_sha256"] and set(r["modes"]) <= stock))


class Stale(unittest.TestCase):
    def test_generated_is_current(self):
        import subprocess
        r = subprocess.run([sys.executable, str(P.PANELS / "tools" / "gen_all.py"), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=1)
