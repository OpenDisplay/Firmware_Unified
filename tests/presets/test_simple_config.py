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
import io
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "presets" / "tools"))
import gen_simple_config as G  # noqa: E402
import odcfg  # noqa: E402
import pdlib as P  # noqa: E402

HARNESS = Path(__file__).resolve().parent / "harness"
BUILD = Path(os.environ.get("OD_PRESETS_BUILD", str(REPO / "build" / "presets")))
CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
CORE = REPO / "shared" / "core"
SOURCES = ["od_config.c", "od_config_tlv.c", "od_config_store.c", "od_cfg_index.c",
           "od_epd_cfg.c", "od_epd.c", "od_epd_lut.c", "od_color.c", "od_flash_record.c"]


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
    if cls == "om6626":
        return cmake_list(REPO / "targets" / "onmicro-om6626" / "CMakeLists.txt", "OD_PROFILE_OM6626")
    if cls == "nrf52811":
        # Firmware_NRF builds od_epd without WINDOW/FILL (panels/tools/gen_nrf52811.py).
        return [f"OD_CONFIG_MAX_SIZE={G.TARGETS['nrf52811']['config_cap']}u", "OD_EPD_WITH_WINDOW=0"]
    raise AssertionError(cls)


def build_harness(cls: str, *, candidates: bool = False) -> Path:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / f"preset_check-{cls}{'-candidates' if candidates else ''}"
    defs = [f"-D{d}" for d in class_defines(cls)]
    if candidates:
        defs += ["-DOD_CAP_PANEL_CANDIDATES=1", "-DOD_EPD_WITH_CANDIDATE_ESC=1", "-DOD_EPD_WITH_PIN_CHECK=1"]
    subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", *defs,
                    f"-I{CORE}", f"-I{REPO / 'shared' / 'protocol'}", f"-I{REPO / 'shared' / 'hal'}",
                    f"-I{REPO / 'shared' / 'compress'}", f"-I{REPO / 'tests' / 'host'}",
                    str(HARNESS / "preset_check.c"), *[str(CORE / s) for s in SOURCES],
                    "-o", str(out)], check=True)
    return out


def run_harness(exe: Path, blobs: list[bytes], *args: str) -> list[dict]:
    data = b"".join(struct.pack("<I", len(b)) + b for b in blobs)
    r = subprocess.run([str(exe), *args], input=data, capture_output=True, check=True)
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
        self.assertEqual(out["schema_minor"], 1)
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

    def test_ep42yr_polls_busy(self):
        """Fixed 35 s waits would take longer than a BLE claim may."""
        display = next(d for d in Fixture.load().out["displays"] if d["id"] == "ep42yr-400x300")
        for cls, drive in display["drive"].items():
            panel = next(p for p in drive["packets"] if p["id"] == 0xB1)
            self.assertTrue(bytes.fromhex(panel["body_hex"])[1] & 0x01, cls)

    def test_bg22_display_offers(self):
        offers = {b["id"]: b["displays_3x"] for b in Fixture.load().out["boards"]}
        for bid in ("m3-pro-silabs", "m3-core-silabs"):
            with self.subTest(board=bid):
                self.assertNotIn("ep579yr-792x272", offers[bid])
                self.assertIn("ep29yr-168x384", offers[bid])
        self.assertIn("ep579yr-792x272", offers["ee04"])

    def test_bg22_display_layout(self):
        src = Fixture.load().src
        board = src["boards"]["m3-core-silabs"]
        panel = src["displays"]["ep579yr-792x272"]
        for field in ("frame_split", "row_order"):
            with self.subTest(field=field):
                self.assertFalse(G.compatible(board, dict(panel, display={field: 1})))

    def test_reterminal_e1001_e1002_power_pin(self):
        boards = {board["id"]: board for board in Fixture.load().out["boards"]}
        for board_id in ("reterminal-e1001", "reterminal-e1002"):
            with self.subTest(board=board_id):
                board = boards[board_id]
                system_config = next(packet for packet in board["packets"] if packet["id"] == 0x01)
                self.assertEqual(odcfg.decode(0x01, bytes.fromhex(system_config["body_hex"]))["pwr_pin"],
                                 0xFF)
                self.assertEqual(board["fields"]["display"]["dc_pin"], 11)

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

    def test_sd_flash_config_bodies(self):
        sticky = bytes.fromhex("00 01 00 00 0E 0D 08 0A 01 00 00 00 0C 00 00 0B") + bytes(16)
        e100x = bytes.fromhex("00 01 00 08 09 07 0E 10 01 00 00 00 08 00 00 0F") + bytes(16)
        expected = {
            "reterminal-sticky": sticky,
            "reterminal-e1001": e100x,
            "reterminal-e1002": e100x,
            "reterminal-e1003": e100x[:7] + bytes([39]) + e100x[8:],
            "reterminal-e1004": e100x,
        }
        boards = {board["id"]: board for board in Fixture.load().out["boards"]}
        for board_id, body in expected.items():
            with self.subTest(board=board_id):
                bodies = [bytes.fromhex(packet["body_hex"])
                          for packet in boards[board_id]["packets"] if packet["id"] == 0x2B]
                self.assertEqual(bodies, [body])

    def test_sd_flash_config_refuses_nor_enable_bit(self):
        src = Fixture.load().src
        nor = src["boards"]["m3-nrf"]["flash_config"][0]
        sd = dict(src["boards"]["reterminal-e1001"]["flash_config"][0], instance_number=1, flags=0x09)
        load_yaml = G._load_yaml

        def load_board(path):
            fields = load_yaml(path)
            return dict(fields, flash_config=[nor, sd]) if path.name == "m3-nrf.yaml" else fields

        with patch.object(G, "_load_yaml", side_effect=load_board):
            with self.assertRaisesRegex(G.PresetError, r"boards/m3-nrf\.yaml: flash_config: OD_FLASH_FLAG_ENABLED"):
                G.build()


class TestBoardPins(unittest.TestCase):
    def sd_flash(self, **fields):
        return Fixture.load().src["boards"]["reterminal-e1001"]["flash_config"][0] | fields

    def build_with_board(self, board_id="reterminal-e1001", *, battery_option=None, **changes):
        load_yaml = G._load_yaml

        def load(path):
            data = load_yaml(path)
            if path == G.SRC / "boards" / f"{board_id}.yaml":
                for section, fields in changes.items():
                    if isinstance(fields, list):
                        data[section] = fields
                    else:
                        data[section].update(fields)
            elif path == G.SRC / "power.yaml" and battery_option is not None:
                data["battery-2000"]["power_option"].update(battery_option)
            return data

        with patch.object(G, "_load_yaml", side_effect=load):
            return G.build()

    def assert_conflict(self, pin, *paths, board_id="reterminal-e1001", **changes):
        with self.assertRaises(G.PresetError) as error:
            self.build_with_board(board_id, **changes)
        message = str(error.exception)
        for part in (f"boards/{board_id}.yaml", f"GPIO{pin} ", *paths):
            self.assertIn(part, message)

    def test_sleep_hold_conflicts(self):
        for pin, path in ((11, "display.dc_pin"), (6, "led[0].led_2_g"),
                          (3, "binary_inputs[0].input_pin_1"),
                          (1, "power_option[battery-2000].battery_sense_pin (from board power_defaults override)")):
            with self.subTest(pin=pin):
                self.assert_conflict(pin, "system_config.sleep_hold_pins[1]", path,
                                     system_config={"sleep_hold_pins": [0, pin]})

        self.assert_conflict(16, "system_config.sleep_hold_pins[0]", "system_config.pwr_pin_2",
                             system_config={"pwr_pin_2": 16})

    def test_sleep_hold_conflicts_with_peripherals(self):
        for packet, fields, pin_names in (
            ("data_bus", {"bus_type": 1}, ("pin_1", "pin_2")),
            ("touch_controller", {"touch_ic_type": 1}, ("int_pin", "rst_pin", "enable_pin")),
            ("buzzer", {"drive_pin": 45}, ("drive_pin", "enable_pin")),
        ):
            for name in pin_names:
                with self.subTest(packet=packet, name=name):
                    self.assert_conflict(17, "system_config.sleep_hold_pins[0]", f"{packet}[0].{name}",
                                         system_config={"sleep_hold_pins": [17]},
                                         **{packet: [{**fields, name: 17}]})
        self.assert_conflict(17, "system_config.sleep_hold_pins[0]", "touch_controller[0].rst_pin",
                             system_config={"sleep_hold_pins": [17]},
                             touch_controller=[{"touch_ic_type": 0, "rst_pin": 17}])

    def test_sleep_hold_ignores_unused_peripheral_pins(self):
        self.build_with_board(system_config={"sleep_hold_pins": [17]},
                              data_bus=[{"bus_type": 1, "pin_1": 20, "pin_2": 19, "pin_3": 17},
                                        {"bus_type": 2, "pin_1": 17}],
                              touch_controller=[{"touch_ic_type": 0, "int_pin": 17}],
                              buzzer=[{"drive_pin": 0xFF, "enable_pin": 17}])

    def test_panel_pins_conflict_with_active_inputs(self):
        for pin, role in ((11, "dc_pin"), (12, "reset_pin"), (9, "data_pin")):
            with self.subTest(role=role):
                self.assert_conflict(pin, f"display.{role}", "binary_inputs[0].input_pin_1",
                                     binary_inputs=[{"input_pin_1": pin, "pins_used": 1}])
                self.build_with_board(binary_inputs=[{"input_pin_1": pin, "pins_used": 2}])

    def test_nrf54_panel_pin_conflicts_across_wire_encodings(self):
        self.assert_conflict(0x16, "display.data_pin", "binary_inputs[0].input_pin_1",
                             board_id="nrf54lm20-xiao",
                             binary_inputs=[{"input_pin_1": 0xA6, "pins_used": 1}])

    def test_nordic_panel_spi_pins_reject_board_reservations(self):
        for board_id, name, pin in (
            ("nrf52840-xiao", "data_pin", 13),
            ("nrf52840-xiao", "clk_pin", 25),
            ("nrf54l15-xiao", "data_pin", 0x25),
            ("nrf54l15-xiao", "clk_pin", 0xCA),
            ("nrf54lm20-xiao", "data_pin", 0x1A),
            ("nrf54lm20-xiao", "clk_pin", 0xAE),
        ):
            with self.subTest(board_id=board_id, name=name, pin=pin):
                self.assert_conflict(pin, "is reserved for board hardware", f"display.{name}",
                                     board_id=board_id, display={name: pin})

    def test_panel_power_conflicts(self):
        # The E1001 uses GPIO11 for D/C.
        for field in ("pwr_pin", "pwr_pin_2", "pwr_pin_3"):
            with self.subTest(field=field):
                self.assert_conflict(11, "display.dc_pin", f"system_config.{field}",
                                     system_config={field: 11})
        self.assert_conflict(11, "display.dc_pin",
                             "power_option[battery-2000].battery_sense_enable_pin (from board power_defaults override)",
                             power_defaults={"battery_sense_enable_pin": 11})

    def test_power_option_conflict_names_source_file(self):
        with self.assertRaises(G.PresetError) as error:
            self.build_with_board(battery_option={"charge_enable_pin": 11})
        self.assertIn("power_option[battery-2000].charge_enable_pin (from power.yaml)", str(error.exception))

    def test_usb_power_pin_conflicts(self):
        for pin, path in ((3, "binary_inputs[0].input_pin_1"), (20, "data_bus[0].pin_1"),
                          (45, "buzzer[0].drive_pin")):
            with self.subTest(pin=pin):
                self.assert_conflict(pin, path, "usb_power_pin", power_defaults={"usb_power_pin": pin})

    def test_led_conflicts(self):
        for pin, path in ((11, "display.dc_pin"), (3, "binary_inputs[0].input_pin_1"),
                          (1, "power_option[battery-2000].battery_sense_pin (from board power_defaults override)")):
            with self.subTest(pin=pin):
                self.assert_conflict(pin, "led[0].led_4", path, led=[{"led_4": pin}])
        self.assert_conflict(6, "led[0].led_2_g", "system_config.pwr_pin",
                             system_config={"pwr_pin": 6})

    def test_zero_is_a_gpio_where_the_field_defines_it(self):
        self.assert_conflict(0, "display.data_pin", "system_config.pwr_pin",
                             display={"data_pin": 0}, system_config={"pwr_pin": 0})
        for field in ("battery_sense_pin", "battery_sense_enable_pin"):
            with self.subTest(field=field):
                self.assert_conflict(0, "display.data_pin", f"power_option[battery-2000].{field}",
                                     display={"data_pin": 0}, power_defaults={field: 0})

    def test_zero_is_unused_for_charger_pins(self):
        self.build_with_board(display={"data_pin": 0},
                              power_defaults={"charge_enable_pin": 0, "charge_state_pin": 0, "usb_power_pin": 0})

    def test_zero_button_mask_uses_configured_slots_on_esp32_and_zephyr(self):
        for board_id, pin in (("reterminal-e1001", 6), ("nrf52840-xiao", 0x1e), ("nrf54l15-xiao", 0x20)):
            with self.subTest(board_id=board_id):
                self.assert_conflict(pin, "led[0]", "binary_inputs[0].input_pin_1", board_id=board_id,
                                     binary_inputs=[{"input_type": 1, "input_pin_1": pin, "pins_used": 0}])

    def test_zero_button_mask_disables_slots_on_bg22(self):
        button = {"input_type": 1, "input_pin_1": 0x25, "pins_used": 0}
        self.build_with_board("m3-core-silabs", binary_inputs=[button])
        self.assert_conflict(0x25, "led[0].led_1_r", "binary_inputs[0].input_pin_1", board_id="m3-core-silabs",
                             binary_inputs=[{**button, "pins_used": 1}])

    def test_unused_pins(self):
        self.build_with_board(binary_inputs=[{"input_pin_1": 6, "pins_used": 2}])
        self.build_with_board(display={"aux_pin_1": 0, "aux_pin_2": 0xFF, "data_pin": 0})

    def test_led_polarity_agrees(self):
        """The same LED pins on the same chip mean the same kind of module, wired one way."""
        boards = {}
        for bid, b in Fixture.load().src["boards"].items():
            chip = b["install"].get("board", b["target"]).split("-")[0]
            for led in b.get("led", []):
                pins = tuple(led[f] for f in ("led_1_r", "led_2_g", "led_3_b"))
                boards.setdefault((chip, pins), {})[bid] = led["led_flags"] & 0x07  # the invert bits
        for (chip, pins), flags in boards.items():
            with self.subTest(chip=chip, pins=pins):
                self.assertEqual(len(set(flags.values())), 1, flags)

    def test_xiao_leds(self):
        """They light when their pin is low, and there is no fourth one: pin 0 instead of 0xFF would be
        the BOOT button of the ESP32-S3."""
        boards = Fixture.load().src["boards"]
        for bid in ("esp32s3-xiao", "esp32s3-xiao-driver", "nrf52840-xiao", "nrf52840-xiao-driver"):
            with self.subTest(board_id=bid):
                self.assertEqual({(led["led_flags"] & 7, led["led_4"]) for led in boards[bid]["led"]}, {(7, 0xFF)})

    def test_led_channels_can_name_the_same_gpio(self):
        self.build_with_board(led=[{"led_1_r": 6, "led_2_g": 6, "led_3_b": 6, "led_4": 0xFF}])

    def test_flash_record_limits(self):
        sd = self.sd_flash()
        nor = {"flags": 1, "instance_number": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 17}
        self.build_with_board(flash_config=[sd, nor])
        for records, message in (([sd, nor, dict(nor, instance_number=2)], "at most two records"),
                                 ([sd, dict(sd, instance_number=1)], "at most one SD-type record")):
            with self.subTest(message=message), self.assertRaisesRegex(
                    G.PresetError, rf"boards/reterminal-e1001\.yaml: flash_config allows {message}"):
                self.build_with_board(flash_config=records)

    def test_sd_flash_requires_spi_mode(self):
        with self.assertRaisesRegex(G.PresetError, r"boards/reterminal-e1001\.yaml: flash_config\[0\]\.mode"):
            self.build_with_board(flash_config=[self.sd_flash(mode=1)])

    def test_sd_flash_requires_each_spi_pin(self):
        for field in ("mosi_pin", "sck_pin", "cs_pin", "miso_pin"):
            for unused in (0, 0xFF):
                with self.subTest(field=field, unused=unused), self.assertRaisesRegex(
                        G.PresetError, rf"boards/reterminal-e1001\.yaml: flash_config\[0\]\.{field} .*0x{unused:02X}"):
                    self.build_with_board(flash_config=[self.sd_flash(**{field: unused})])

    def test_sd_flash_requires_valid_switched_power_polarity(self):
        with self.assertRaisesRegex(G.PresetError, r"boards/reterminal-e1001\.yaml: flash_config\[0\]"
                                    r"\.power_active .* GPIO16 \(flash_config\[0\]\.power_pin\)"):
            self.build_with_board(flash_config=[self.sd_flash(power_active=2)])

    def test_sd_control_pins_conflict_with_panel(self):
        for field in ("cs_pin", "power_pin", "card_detect_pin"):
            with self.subTest(field=field):
                self.assert_conflict(11, f"flash_config[0].{field}", "display.dc_pin",
                                     flash_config=[self.sd_flash(**{field: 11})])

    def test_sd_bus_pins_conflict_with_non_bus_panel_pins(self):
        for field, panel_pin in (("mosi_pin", "reset_pin"), ("sck_pin", "busy_pin"),
                                 ("miso_pin", "cs_pin"), ("miso_pin", "cs_pin_2"),
                                 ("miso_pin", "aux_pin_1")):
            with self.subTest(field=field, panel_pin=panel_pin):
                self.assert_conflict(17, f"flash_config[0].{field}", f"display.{panel_pin}",
                                     display={"dc_pin": 17, panel_pin: 17},
                                     flash_config=[self.sd_flash(**{field: 17})])

    def test_sd_pins_conflict_with_other_board_roles(self):
        for fields in (("mosi_pin", "sck_pin", "miso_pin"), ("cs_pin", "power_pin", "card_detect_pin")):
            for field, (pin, role, changes) in zip(fields, (
                (6, "led[0].led_2_g", {}),
                (3, "binary_inputs[0].input_pin_1", {}),
                (17, "system_config.pwr_pin_2", {"system_config": {"pwr_pin_2": 17}}),
            )):
                with self.subTest(field=field, role=role):
                    self.assert_conflict(pin, f"flash_config[0].{field}", role,
                                         flash_config=[self.sd_flash(**{field: pin})], **changes)
        self.assert_conflict(1, "flash_config[0].mosi_pin", "power_option[battery-2000].battery_sense_pin",
                             flash_config=[self.sd_flash(mosi_pin=1)])
        self.assert_conflict(42, "flash_config[0].card_detect_pin",
                             "power_option[battery-2000].charge_state_pin (from power.yaml)",
                             flash_config=[self.sd_flash(card_detect_pin=42)],
                             battery_option={"charge_state_pin": 42})

    def test_sd_pins_conflict_with_each_other(self):
        self.assert_conflict(14, "flash_config[0].cs_pin", "flash_config[0].card_detect_pin",
                             flash_config=[self.sd_flash(card_detect_pin=14)])

    def test_sd_sleep_holds_must_match_idle(self):
        for pin, field, high, flash in (
            (16, "power_pin", 0x04, self.sd_flash()),
            (16, "power_pin", 0, self.sd_flash(power_active=0)),
            (14, "cs_pin", 0x04, self.sd_flash()),
            (14, "cs_pin", 0, self.sd_flash(power_pin=0)),
            (15, "card_detect_pin", 0, self.sd_flash()),
            (8, "miso_pin", 0, self.sd_flash()),
        ):
            with self.subTest(field=field, high=high, flash=flash):
                self.assert_conflict(pin, "system_config.sleep_hold_pins[2]", f"flash_config[0].{field}",
                                     system_config={"sleep_hold_pins": [0, 0xFF, pin], "sleep_hold_high": high},
                                     flash_config=[flash])

    def test_sd_sleep_holds_can_match_idle(self):
        self.build_with_board(system_config={"sleep_hold_pins": [14, 0, 16], "sleep_hold_high": 0x04},
                              flash_config=[self.sd_flash(power_active=0)])
        for unused in (0, 0xFF):
            with self.subTest(unused=unused):
                self.build_with_board(system_config={"sleep_hold_pins": [0, 14], "sleep_hold_high": 0x02},
                                      flash_config=[self.sd_flash(power_pin=unused, power_active=2,
                                                                  card_detect_pin=unused)])

    def test_enabled_nor_cs_conflicts_with_panel(self):
        nor = {"flags": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 11}
        self.assert_conflict(11, "flash_config[0].cs_pin", "display.dc_pin", flash_config=[nor])
        self.build_with_board(flash_config=[dict(nor, flags=0)])

    def test_enabled_nor_optional_pins_conflict_with_board_roles(self):
        nor = {"flags": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 17}
        for field, pin, role in (("miso_pin", 12, "display.reset_pin"),
                                 ("wp_pin", 11, "display.dc_pin"),
                                 ("hold_pin", 3, "binary_inputs[0].input_pin_1"),
                                 ("miso_pin", 6, "led[0].led_2_g"),
                                 ("wp_pin", 1, "power_option[battery-2000].battery_sense_pin"),
                                 ("hold_pin", 17, "flash_config[0].cs_pin")):
            with self.subTest(field=field, role=role):
                self.assert_conflict(pin, f"flash_config[0].{field}", role,
                                     flash_config=[dict(nor, **{field: pin})])
        self.build_with_board(flash_config=[dict(nor, miso_pin=12, wp_pin=11, hold_pin=3, flags=0)])

    def test_nor_optional_pins_accept_unused_sentinels(self):
        for unused in (0, 0xFF):
            with self.subTest(unused=unused):
                self.build_with_board(system_config={"pwr_pin": 0}, flash_config=[{
                    "flags": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 17,
                    "miso_pin": unused, "wp_pin": unused, "hold_pin": unused,
                }])

    def test_nor_wp_and_hold_can_share_a_pin(self):
        board_id = "nrf54lm20-xiao"
        nor = Fixture.load().src["boards"][board_id]["flash_config"][0]
        self.build_with_board(board_id, flash_config=[dict(nor, hold_pin=0xC3)])

    def test_unused_nor_wp_does_not_hide_a_conflicting_hold_pin(self):
        board_id = "nrf54lm20-xiao"
        nor = Fixture.load().src["boards"][board_id]["flash_config"][0]
        self.assert_conflict(0, "flash_config[0].hold_pin", "display.dc_pin", board_id=board_id,
                             display={"dc_pin": 0}, flash_config=[dict(nor, wp_pin=0, hold_pin=0x80)])

    def test_sd_and_enabled_nor_cannot_share_cs(self):
        sd = self.sd_flash()
        nor = {"flags": 1, "instance_number": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 14}
        for records in ([sd, nor], [nor, sd]):
            with self.subTest(first_type=records[0].get("flash_ic_type", 0)):
                self.assert_conflict(14, "flash_config[0].cs_pin", "flash_config[1].cs_pin",
                                     flash_config=records)
        self.build_with_board(flash_config=[sd, dict(nor, flags=0)])

    def test_enabled_nor_gpio_zero_conflicts_with_board_power(self):
        nor = {"flags": 1, "mosi_pin": 0, "sck_pin": 7, "cs_pin": 17}
        self.assert_conflict(0, "flash_config[0].mosi_pin", "system_config.pwr_pin",
                             system_config={"pwr_pin": 0}, flash_config=[nor])

    def test_unknown_flash_type_is_ignored(self):
        unknown = {"flash_ic_type": 2, "flags": 1, "mosi_pin": 9, "sck_pin": 7, "cs_pin": 11}
        self.build_with_board(flash_config=[unknown])

    def test_panel_bus_can_be_shared_with_storage_across_display_options(self):
        for flash_ic_type, flags in ((0, 1), (1, 0)):
            with self.subTest(flash_ic_type=flash_ic_type):
                generated = self.build_with_board("reterminal-e1003", flash_config=[{
                    "flash_ic_type": flash_ic_type, "flags": flags,
                    "sck_pin": 7, "mosi_pin": 9, "miso_pin": 8, "cs_pin": 15,
                }])
                board = next(b for b in generated["boards"] if b["id"] == "reterminal-e1003")
                self.assertIn("seeed-ed103-1872x1404", board["displays_3x"])
                self.assertIn("seeed-ed103-1872x1404-4gray", board["displays_3x"])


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


class TestDisplaySize(unittest.TestCase):
    # Displays whose name does not give the inches of the active area. SoluM sells a tag as 1.6"
    # whose area is 27.0 x 27.0 mm.
    INCHES = {"ssd1619-016-bwr": 1.5, "inkplate-10-1200x825": 9.7, "inkplate-5v2-1280x720": 5.2}
    # Has to equal the profile that was tested on glass, which has no size.
    NO_SIZE = {"solum-r23-01-bwy-168x384", "solum-el029f3wra-bwr-168x384", "solum-el116h3bra-bwr-960x640"}

    def test_active_area_matches_the_name(self):
        """Hosts show the diagonal of the active area in inches, with one decimal."""
        for did, d in Fixture.load().src["displays"].items():
            if did in self.NO_SIZE:
                continue
            with self.subTest(display=did):
                size = d["display"].get("active_width_mm", 0), d["display"].get("active_height_mm", 0)
                self.assertGreater(min(size), 0, f"{d['name']}: {size} mm")
                want = self.INCHES.get(did)
                if want is None:
                    named = re.search(r'([\d.]+)[^"\d]*"', d["name"])
                    self.assertIsNotNone(named, d["name"])
                    want = float(named.group(1))
                self.assertEqual(f"{math.hypot(*size) / 25.4:.1f}", f"{want:.1f}", f"{d['name']}: {size} mm")


class TestInstall(unittest.TestCase):
    """Boards that run Firmware_Unified point the setup tool at its releases, not at 2.x files."""

    OTHER_FIRMWARE = {"nrf52811", "telink", "om6626"}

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

    def test_usb_console_leaves_the_i2c_pins_alone(self):
        """GPIO19 and GPIO20 are the USB port of the ESP32-S3: an image that logs there cannot use
        them for a sensor bus."""
        baselines = REPO / "targets" / "esp32-idf" / "sdkconfig.baselines"
        for bid, b in Fixture.load().src["boards"].items():
            image = b["install"].get("board", "")
            i2c = {bus[pin] for bus in b.get("data_bus", []) if bus["bus_type"] == 1 for pin in ("pin_1", "pin_2")}
            if image.startswith("s3-") and i2c & {19, 20}:
                with self.subTest(board=bid):
                    config = (baselines / f"{image}.sdkconfig").read_text().splitlines()
                    self.assertFalse("CONFIG_ESP_CONSOLE_USB_CDC=y" in config, f"{image} logs on the USB port")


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


class TestCandidates(unittest.TestCase):
    def setUp(self):
        self.candidate = {
            "drive": "alternate-test",
            "probe": ["@set_pin 10 0", "@delay 5", "@set_pin 10 1", "20", "@read_scratch 14 1"],
            "expect": "a0",
            "mask": "f0",
        }
        fixture = Fixture.load()
        self.board = dict(fixture.src["boards"]["nrf54lm20-xiao"],
                          panel_candidates={"test-display": self.candidate})
        self.display = dict(fixture.src["displays"]["ep29yr-168x384"],
                            connector_pins=self.board["connector_pins"],
                            display={"pixel_width": 8, "pixel_height": 8, "color_scheme": 0})
        self.power = fixture.src["power"]["usb"]
        self.default_panel = P.panel_body(
            busy_usable=True, idle=0, timeout=200, fixed=0, code_map=[0, 1, 2, 3],
            gray4_map=[3, 2, 1, 0], mode_count=3, sleep=b"", lut_supported=False)
        seq = P.encode_yaml_steps(["22 00"] * 12 + ["10", "@image"])
        self.default_modes = [
            P.compress_mode(P.mode_body(0, "full", seq) + bytes.fromhex("01 01 2c ff 10 ff 08")),
            P.mode_body(1, "partial", seq),
            P.mode_body(2, "gray", seq, scheme=5) + bytes.fromhex("02 ff 23 45"),
        ]
        self.drive = {"panel_ic_type": 0x1234, "frame_layout": {}, "modes": [], "packets": [
            {"id": 0xB1, "number": 0, "body_hex": self.default_panel.hex()},
            *({"id": 0xAE, "number": i, "body_hex": b.hex()}
              for i, b in enumerate(self.default_modes)),
            {"id": 0xB0, "number": 0, "body_hex": "00000000"},
            {"id": 0xB2, "number": 0, "body_hex": "0000"},
        ]}
        sources = {"boards": {"test-board": self.board}, "displays": {"test-display": self.display},
                   "power": {"usb": self.power}}
        self.stubs = (
            patch.object(G, "CANDIDATE_DRIVES", Path(__file__).with_name("fixtures")),
            patch.object(G, "load_sources", return_value=sources),
            patch.object(G, "DriveSources"),
        )
        for stub in self.stubs:
            self.addCleanup(stub.stop)
        self.stubs[0].start()
        self.stubs[1].start()
        drive_source = self.stubs[2].start().return_value
        drive_source.views.return_value = ({"default": self.drive, "bg22": self.drive}, {})
        drive_source.unused_reports.return_value = []

    def config(self):
        out = G.build()
        self.assertEqual(out["schema_minor"], G.SCHEMA_MINOR)
        board = out["boards"][0]
        self.assertEqual(set(board["panel_candidates"]), {"test-display"})
        candidates = board["panel_candidates"]["test-display"]
        pk = G.compose(self.board, self.display, self.power, self.drive, candidates=candidates)
        self.assertEqual(board["largest_config"]["bytes"], len(odcfg.blob(pk)))
        return pk

    def test_wire_contract(self):
        pk = self.config()
        self.assertEqual([pid for pid, _ in pk if pid >= 0x80],
                         [0xB1, 0xAE, 0xAE, 0xAE, 0xB0, 0xB2, 0xB4, 0xB5, 0xB5, 0xB5, 0xB5])
        probe, *wraps = [b for pid, b in pk if pid in (0xB4, 0xB5)]
        self.assertEqual(probe, bytes.fromhex(
            "00 14 01  00 06 10 00  00 05 05 00  00 06 10 01  01 20  00 09 14 01  00 00  a0 f0"))
        self.assertEqual([b[:3] for b in wraps], [bytes([0, pid, 0]) for pid in (0xB1, 0xAE, 0xAE, 0xAF)])
        panel, full, gray, lut = [b[2:] for b in wraps]
        self.assertEqual(panel[1] & 4, self.default_panel[1] & 4)
        self.assertEqual(panel[7:11], self.default_panel[7:11])
        self.assertEqual(panel[2], 1)
        self.assertEqual(panel[11], 2)
        self.assertTrue(self.default_modes[0][36] & 0x80)
        for body, idx in ((full, 0), (gray, 2)):
            with self.subTest(mode=idx):
                self.assertEqual(body[1], idx)
                self.assertEqual(body[14:16], self.default_modes[idx][14:16])
                self.assertEqual(P.mode_seq(body)[1], P.mode_seq(self.default_modes[idx])[1])
        self.assertEqual(full[16:19], bytes.fromhex("00 00 00"))
        self.assertEqual(gray[16:19], bytes.fromhex("f6 14 01"))
        self.assertEqual(P.mode_seq(gray)[0], bytes.fromhex(
            "00 0f 21 02 f6 82 14 83 84  00 0e 03 01 02 00  01 10 00 03 01 11 00 03 00 00"))
        self.assertEqual(int.from_bytes(lut[2:4], "little"), P.crc16_ccitt(lut[4:]))

    def test_copies_clear_gray_flag_and_empty_tail(self):
        self.drive["packets"][0]["body_hex"] = (
            self.default_panel[:1] + b"\x01" + self.default_panel[2:]).hex()
        self.drive["packets"][1]["body_hex"] = P.mode_body(0, "full", b"\0\0").hex()
        wrapped = [b[2:] for pid, b in self.config() if pid == 0xB5]
        self.assertEqual(wrapped[0][1] & 4, 0)
        self.assertEqual(wrapped[0][7:11], self.default_panel[7:11])
        self.assertEqual(P.mode_seq(wrapped[1])[1], b"")

    def test_rejects_malformed_probes(self):
        for fields in (
            {"probe": ["20"]},
            {"probe": ["@busy", "@read_scratch 14 1"]},
            {"probe": ["@read_scratch 14 0"]},
            {"probe": ["@delay 1"] * 63 + ["@read_scratch 14 1"]},
            {"mask": "00"},
            {"expect": "a0 00"},
            {"expect": "a0 00", "mask": "f0 01"},
        ):
            with self.subTest(fields=fields), self.assertRaisesRegex(G.PresetError, "panel_candidates"):
                self.board["panel_candidates"]["test-display"] = self.candidate | fields
                G.build()

    def test_rejects_unknown_alternate_drive_keys_without_writing_output(self):
        good = (G.CANDIDATE_DRIVES / "alternate-test.yaml").read_text()
        for contents, key in (
            (good + 'sleep_sequences: ["12 00"]\n', "sleep_sequences"),
            (good.replace("lut_per_pass:", "lut_per_pas:"), "lut_per_pas"),
        ):
            with self.subTest(key=key), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "alternate-test.yaml"
                path.write_text(contents)
                out = Path(tmp) / "presets.json"
                err = io.StringIO()
                with (patch.object(G, "CANDIDATE_DRIVES", path.parent), patch.object(G, "OUT", out),
                      patch.object(sys, "argv", ["gen_simple_config.py"]), redirect_stderr(err)):
                    self.assertEqual(G.main(), 1)
                self.assertIn(path.name, err.getvalue())
                self.assertIn(f"unknown key(s) {key}", err.getvalue())
                self.assertFalse(out.exists())

    def test_rejects_incompatible_modes_and_controllers(self):
        for pid, byte, value, message in (
            (0xAE, 14, 0, "stored scheme and passes"),
            (0xAE, 15, 2, "stored scheme and passes"),
            (0xB3, 0, 0, "without 0xB3"),
        ):
            with self.subTest(pid=pid, offset=byte):
                packet = self.drive["packets"][1]
                body = bytearray.fromhex(packet["body_hex"])
                body[byte] = value
                with patch.dict(packet, id=pid, body_hex=body.hex()), self.assertRaisesRegex(
                        G.PresetError, message):
                    G.build()

    def test_index_refuses_overflow(self):
        pk = self.config()
        used = sum(0xAE <= pid <= 0xB2 or pid == 0xB5 for pid, _ in pk)
        extra = [(0xB2, b"\0\0")] * (G.CFG_INDEX_MAX - used)
        # Insert before the candidate tail. Legacy and unknown extended packets take no slots.
        exact = pk[:-5] + extra + [(0xB6, b"\0")] + pk[-5:]
        self.assertEqual(G.check_fit(self.board, exact, "test"), len(odcfg.blob(exact)))
        with self.assertRaisesRegex(G.PresetError, "OD_CFG_INDEX_MAX"):
            G.check_fit(self.board, exact + extra[:1], "test")
        with patch.dict(self.drive, packets=self.drive["packets"] + [
                {"id": 0xB2, "number": 0, "body_hex": "0000"}] * (len(extra) + 1)):
            with self.assertRaisesRegex(G.PresetError, "OD_CFG_INDEX_MAX"):
                G.build()

    def test_size_refuses_overflow_with_options(self):
        for target, cap in (("esp32", 4096), ("bg22", 3120)):
            with self.subTest(target=target):
                self.board["target"] = target
                pk = self.config()
                padding = cap - G.options_bytes(self.board) - len(odcfg.blob(pk)) - 4
                exact = pk + [(0xB6, bytes(padding))]
                self.assertEqual(G.check_fit(self.board, exact, "test"), cap - G.options_bytes(self.board))
                with self.assertRaisesRegex(G.PresetError, f"config cap \\({cap}\\)"):
                    G.check_fit(self.board, pk + [(0xB6, bytes(padding + 1))], "test")

    @unittest.skipUnless(CC, "no C compiler")
    def test_generated_config_through_candidate_index(self):
        pk = self.config()
        blob = odcfg.blob(pk)
        cap = G.TARGETS[self.board["target"]]["config_cap"]
        oversized = odcfg.blob(pk + [(0xB6, bytes(cap + 1 - len(blob) - 4))])
        truncated = blob[:-3] + blob[-2:]
        r, over, short = run_harness(build_harness("default", candidates=True),
                                     [blob, oversized, truncated], "0xA0")
        self.assertEqual((r["parse"], r["loaded"], r["unknown"]), (0, 1, 0))
        self.assertEqual((r["indexed"], r["wrapped"]), (6, 4))
        self.assertEqual((r["load"], r["modes"], r["selected"]), (1, 3, 3))
        self.assertEqual((r["alt_load"], r["alt_modes"], r["alt_full"], r["alt_idle"]), (1, 3, 1, 1))
        self.assertEqual(over["len"], over["cap"] + 1)
        self.assertEqual(over["parse"], 0)
        self.assertLessEqual(short["len"], short["cap"])
        self.assertNotEqual(short["parse"], 0)
        fields = ("indexed", "wrapped", "alt_load", "alt_modes", "alt_full", "alt_idle")
        for refused in (over, short):
            self.assertEqual(tuple(refused[k] for k in fields), (0, 0, 0, 0, 0, -1))


def sticky_configs() -> tuple[dict, list[tuple[int, bytes]], list[tuple[int, bytes]]]:
    out = json.loads(G.OUT.read_text())
    board = next(b for b in out["boards"] if b["id"] == "reterminal-sticky")
    display = next(d for d in out["displays"] if d["id"] == board["defaults"]["display"])
    power = next(p for p in out["power"] if p["id"] == board["defaults"]["power"])
    args = (board["fields"], display["fields"], power["fields"], display["drive"][board["drive_class"]])
    indexes = (board["index"], display["index"], power["index"])
    return (board, G.compose(*args, indexes=indexes),
            G.compose(*args, indexes=indexes, candidates=board["panel_candidates"][display["id"]]))


@unittest.skipUnless(CC, "no C compiler")
class TestFirmwareParse(unittest.TestCase):
    """Every compatible choice, through the firmware's config and drive binding."""

    def test_en04_u5_declaration(self):
        out = Fixture.load().out
        boards = {b["id"]: b for b in out["boards"]}
        kit = "opendisplay-73-color-kit"
        defaults = {"display": "ep73-spectra-800x480", "power": "battery-2000"}
        self.assertEqual(boards[kit]["defaults"], defaults)
        display = next(d for d in out["displays"] if d["id"] == defaults["display"])
        power = next(p for p in out["power"] if p["id"] == defaults["power"])
        exe = build_harness("default")
        for bid, index, board_type in (("en04", 1, 1), (kit, 22, 11)):
            with self.subTest(board=bid):
                b = boards[bid]
                pk = G.compose(b["fields"], display["fields"], power["fields"], display["drive"][b["drive_class"]],
                               indexes=(b["index"], display["index"], power["index"]))
                man = odcfg.decode(0x02, dict(pk)[0x02])
                self.assertEqual((man["manufacturer_id"], man["board_type"], man["simple_config_driver_index"]),
                                 (1, board_type, index))
                self.assertEqual(odcfg.decode(0x01, dict(pk)[0x01])["pwr_pin"], 0x2B)
                u5 = bytes.fromhex("00 00 FF 00 27 23 21 2B 01 00 00 00 25 FF FF 00") + bytes(16)
                self.assertEqual([body for pid, body in pk if pid == 0x2B], [u5])
                self.assertEqual([bytes.fromhex(p["body_hex"]) for p in b["packets"] if p["id"] == 0x2B], [u5])
                blob = odcfg.blob(pk)
                self.assertLessEqual(len(blob) + G.options_bytes(b), b["config_cap"])
                old = odcfg.blob([(pid, body) for pid, body in pk if pid != 0x2B])
                legacy, current = run_harness(exe, [old, blob])
                self.assertEqual((legacy["parse"], legacy["flash"], legacy["nor"]), (0, 0, 0))
                self.assertEqual((current["parse"], current["flash"], current["nor"]), (0, 1, 0))

    def test_sticky_without_candidate_support(self):
        board, default, shipped = sticky_configs()
        size = G.check_fit(board, shipped, board["id"])
        options = [(pid, odcfg.encode(pid, {})) for pid in (0x26, 0x27, 0x2D)]
        at = next(i for i, (pid, _) in enumerate(default) if pid >= 0x80)
        default = odcfg.blob(default[:at] + options + default[at:])
        blob = odcfg.blob(shipped[:at] + options + shipped[at:])
        self.assertEqual(len(blob), size + G.options_bytes(board))
        self.assertLessEqual(len(blob), board["config_cap"])
        legacy, wrapped = run_harness(build_harness("default"), [default, blob])
        for key in ("parse", "loaded", "unknown", "full", "stored", "modes", "selected"):
            self.assertEqual(legacy[key], wrapped[key], key)
        self.assertEqual((wrapped["parse"], wrapped["loaded"], wrapped["modes"], wrapped["selected"]),
                         (0, 1, 3, 3))

    def check_esp32_pin_ranges(self, board, packets):
        chip = board["install"]["board"].split("-", 1)[0]
        limit = {"esp32": 40, "s3": 49, "c3": 22, "c6": 31}[chip]
        for pid, body in packets:
            if pid == 0xB3:
                pins = zip(("miso_pin", "en_pin", "ite_en_pin"), body[8:11])
            elif pid in odcfg.PACKETS:
                pins = ((f.name, pin) for f in odcfg.layout(pid).fields
                        if re.fullmatch(r"(?!reserved)\w*_pin(?:s|_\d+)?|pin_[1-7]|led_[123]_[rgb]|led_4", f.name)
                        for pin in body[f.offset:f.offset + f.size])
            else:
                continue
            for field, pin in pins:
                # EE03 carries this unwired auxiliary byte with both latch flags clear.
                if (board["id"], pid, field, pin) == ("ee03", 0x01, "pwr_pin_3", 0xFE):
                    self.assertEqual(odcfg.decode(pid, body)["device_flags"], 0)
                    continue
                self.assertTrue(pin < limit or pin == 0xFF,
                                f"{board['install']['board']} {pid:#04x}.{field}: GPIO {pin}")

    def test_every_combination(self):
        f = Fixture.load()
        src = f.src
        generated_boards = {b["id"]: b for b in f.out["boards"]}
        by_class: dict[str, list[tuple[str, bytes, dict | None, dict, int]]] = {}
        for bid, b in src["boards"].items():
            cls = G.TARGETS[b["target"]]["class"]
            for did, d in src["displays"].items():
                if not G.compatible(b, d):
                    continue
                drive = G.drive_for(b, f.views[did])
                candidates = generated_boards[bid].get("panel_candidates", {}).get(did, [])
                wrapped = sum(p["id"] == G.PKT_DISPLAY_ALT for p in candidates)
                for pid_, p in src["power"].items():
                    pk = G.compose(b, d, p, drive, indexes=(b["index"], d["index"], p["index"]),
                                   candidates=candidates)
                    if b["target"] == "esp32":
                        self.check_esp32_pin_ranges(generated_boards[bid], pk)
                    by_class.setdefault(cls, []).append((f"{bid} + {did} + {pid_}", odcfg.blob(pk),
                                                         drive, b, wrapped))
        failures = []
        total = 0
        for cls, cases in sorted(by_class.items()):
            exe = build_harness(cls, candidates=any(c[4] for c in cases))
            rows = run_harness(exe, [c[1] for c in cases])
            for (name, blob, drive, b, wrapped), r in zip(cases, rows):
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
                if r.get("wrapped", 0) != wrapped:
                    why.append(f"wrapped={r.get('wrapped', 0)}/{wrapped}")
                if wrapped and (r["alt_load"], r["alt_full"]) != (1, 1):
                    why.append(f"alt_load={r['alt_load']} alt_full={r['alt_full']}")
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


class TestSolumEL116H3BRA(unittest.TestCase):
    def test_native_full_refresh_and_sleep(self):
        import gen_nrf52811 as N

        entry = json.loads((P.GENERATED / "drive_presets_nrf52811.json").read_text())["panels"]["0xE180"]
        framed = bytes.fromhex(entry["framed_hex"])
        self.assertEqual(hashlib.sha256(framed).hexdigest(),
                         "5714a544db42d6d439935fff67ff359f45aa961eed9c2e8bb60163159f2fb872")
        self.assertEqual((entry["width"], entry["height"], entry["color_scheme"]), (960, 640, 1))
        self.assertEqual(entry["modes"][0]["planes"], 2)
        self.assertEqual((960 // 8) * 640 * 2, 153600)
        N.build_replay()
        rc, trace = N.replay(framed, "0", 960, 640)
        self.assertEqual(rc, 0, trace)
        tokens = N.tokens(trace)
        self.assertEqual(tokens.count(("IMAGE",)), 2)
        self.assertEqual(tokens.count(("CMD", 0x44, bytes.fromhex("00 00 BF 03"))), 3)
        self.assertEqual(tokens.count(("CMD", 0x45, bytes.fromhex("00 00 7F 02"))), 3)
        self.assertEqual(tokens.count(("CMD", 0x22, b"\xf7")), 1)
        self.assertEqual(tokens.count(("CMD", 0x20, b"")), 1)
        self.assertFalse({0x03, 0x04, 0x2C, 0x32} & {t[1] for t in tokens if t[0] == "CMD"})
        rc, trace = N.replay(framed, "sleep", 960, 640)
        self.assertEqual((rc, N.tokens(trace)), (0, [("CMD", 0x10, b"\x11"), ("DELAY", 10)]))

    def test_composed_settings_match_the_hardware_capture(self):
        blob = bytes.fromhex((REPO / "tests/presets/fixtures/solum-el116h3bra-config.hex").read_text())
        self.assertEqual(hashlib.sha256(blob).hexdigest(),
                         "b38a29ce57cd2ec9002dd2f335d26ac4fc0bfcbcc46fd94953e4df622f7a68dd")
        captured = {}
        offset, end = 3, len(blob) - 2
        while offset < end:
            pid = blob[offset + 1]
            size = int.from_bytes(blob[offset + 2:offset + 4], "little") if pid >= 0x80 else odcfg.layout(pid).size
            header = 4 if pid >= 0x80 else 2
            body = blob[offset + header:offset + header + size]
            self.assertEqual(len(body), size)
            if pid == 0x2A:
                # The capture names the untested IRQ pin, but field detection is off.
                # The shipped preset leaves that inactive pin explicitly unassigned.
                fields = odcfg.decode(pid, body)
                self.assertEqual(fields["field_detect_mode"], 0)
                fields["field_detect_pin"] = 0xFF
                body = odcfg.encode(pid, fields)
            captured.setdefault(pid, []).append(body)
            offset += header + size
        self.assertEqual(offset, end)
        f = Fixture.load()
        board = f.src["boards"]["solum-el116h3bra-nrf52811"]
        display = f.src["displays"]["solum-el116h3bra-bwr-960x640"]
        power = f.src["power"]["solum-el116h3bra-default"]
        drive = G.drive_for(board, f.views["solum-el116h3bra-bwr-960x640"])
        packets = G.compose(board, display, power, drive)
        composed = {}
        for pid, body in packets:
            if pid != 0x2C:  # the builder adds an empty DataExtended packet
                composed.setdefault(pid, []).append(body)
        self.assertEqual(composed, captured)
        self.assertLessEqual(len(odcfg.blob(packets)), 2000)
        self.assertEqual([b["button_data_byte_index"] for b in board["binary_inputs"]], [0, 2])
        self.assertEqual(board["nfc_config"][0]["adv_button_byte_index"], 1)
        self.assertEqual(board["nfc_config"][0]["field_detect_mode"], 0)
        self.assertEqual(board["nfc_config"][0]["field_detect_pin"], 0xFF)
        self.assertEqual(board["connector_pins"], display["connector_pins"])
        self.assertEqual(set(f.views["solum-el116h3bra-bwr-960x640"]), {"nrf52811"})
        self.assertFalse(board["supports_encryption"])
        self.assertEqual(drive["verified"], "glass")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--sticky-draw":
        _, default, shipped = sticky_configs()
        probe_only = default + [p for p in shipped if p[0] == G.PKT_DISPLAY_CANDIDATE]
        configs = b"".join(odcfg.blob(packets) for packets in (default, probe_only, shipped))
        subprocess.run([sys.argv[2], "--sticky"], input=configs, check=True)
    else:
        unittest.main(verbosity=2)
