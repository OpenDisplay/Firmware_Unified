#!/usr/bin/env python3
"""presets/simple_config/ -> presets/generated/simple_config_presets.json.

Joins the hand-written board, display and power presets with the panel drive data in panels/
(referenced by id, never copied into the source) and encodes every packet with the layouts of
shared/protocol/opendisplay_structs.h. The output format is presets/simple_config/README.md.

  python3 presets/tools/gen_simple_config.py           write the output
  python3 presets/tools/gen_simple_config.py --check   exit 1 if the committed output is stale

Needs PyYAML. The packet and fit checks against the firmware's own parser are
tests/presets/test_simple_config.py.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from collections.abc import Sequence
from pathlib import Path

import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
import odcfg  # noqa: E402

REPO = odcfg.REPO
SRC = REPO / "presets" / "simple_config"
PANELS = REPO / "panels"
OUT = REPO / "presets" / "generated" / "simple_config_presets.json"
sys.path.insert(0, str(PANELS / "tools"))
import pdlib as P  # noqa: E402

CANDIDATE_DRIVES = PANELS / "candidates"

SCHEMA = "opendisplay.simple_config_presets"
SCHEMA_VERSION = 2
SCHEMA_MINOR = 1

# Board target -> drive class (the interpreter the drive data must suit) and config cap.
# nrf52811 is Firmware_NRF's OD_CONFIG_MAX_SIZE; the others are this repo's profiles.
TARGETS = {
    "esp32":    {"class": "default",  "config_cap": 4096, "firmware": "Firmware_Unified esp32-idf"},
    "nrf52840": {"class": "default",  "config_cap": 4096, "firmware": "Firmware_Unified nordic-zephyr"},
    "nrf54":    {"class": "default",  "config_cap": 4096, "firmware": "Firmware_Unified nordic-zephyr"},
    "bg22":     {"class": "bg22",     "config_cap": 3120, "firmware": "Firmware_Unified efr32bg22-slc"},
    "telink":   {"class": "telink",   "config_cap": 4096, "firmware": "Firmware_Unified telink-tlsr"},
    "om6626":   {"class": "om6626",   "config_cap": 4096, "firmware": "Firmware_Unified onmicro-om6626"},
    "nrf52811": {"class": "nrf52811", "config_cap": 2000, "firmware": "Firmware_NRF"},
}
CLASSES = ("default", "bg22", "nrf52811", "telink", "om6626")

# Board packets, in the order a composed config carries them (ascending id). Repeatable ones
# are lists in the source.
BOARD_REPEATABLE = ("led", "sensor_data", "data_bus", "binary_inputs", "touch_controller",
                    "buzzer", "nfc_config", "flash_config")
BOARD_KEYS = {"index", "name", "target", "connector_pins", "supports_encryption", "defaults",
              "install", "system_config", "manufacturer_data", "display", "power_defaults",
              "panel_candidates", *BOARD_REPEATABLE}
DISPLAY_KEYS = {"index", "name", "connector_pins", "panel_ic_type_2x", "drive", "display", "notes"}
POWER_KEYS = {"index", "name", "power_option"}
ID_RE = re.compile(r"^[a-z0-9]+(?:-[a-z0-9]+)*$")

AUX_PINS = tuple(f"aux_pin_{i}" for i in range(1, 7))
PANEL_PINS = ("reset_pin", "busy_pin", "dc_pin", "cs_pin", "data_pin", "clk_pin", "cs_pin_2",
              *AUX_PINS)
# Fields of 0x20 a board may set: its wiring, its transmission modes and its enclosure's rotation.
BOARD_DISPLAY_FIELDS = {*PANEL_PINS, "transmission_modes", "rotation"}
# Fields of 0x20 a display may set.
DISPLAY_FIELDS = {"pixel_width", "pixel_height", "active_width_mm", "active_height_mm",
                  "partial_update_support", "color_scheme", "full_update_mC", "rotation",
                  "transmission_modes", "frame_split", "frame_scan", "part_width", "part_stride",
                  "plane_invert", "pixel_pack", "row_order"}
FRAME_LAYOUT = ("frame_split", "frame_scan", "part_width", "part_stride", "plane_invert",
                "pixel_pack", "row_order")
# PowerOption fields a board's power_defaults replace when the power preset is not USB.
POWER_OVERLAY = ("battery_sense_pin", "battery_sense_enable_pin", "voltage_scaling_factor",
                 "battery_sense_flags", "capacity_estimator", "deep_sleep_current_ua",
                 "charge_enable_pin", "charge_state_pin", "charger_flags", "usb_power_pin",
                 "sleep_timeout_ms", "tx_power")
POWER_MODE_USB = 2
DEFAULT_TRANSMISSION_MODES = 9   # bit 0 compression (bit 1 is its deprecated alias) + bit 3 direct write
DISPLAY_TECHNOLOGY_EPD = 1
AUX_NONE = 0xFF
FLASH_CONFIG = odcfg.PACKET_ID["flash_config"]
OD_FLASH_IC_AUTO = 0
OD_FLASH_IC_SD_CARD = 1
OD_FLASH_FLAG_ENABLED = 1 << 0
OD_BUS_TYPE_I2C = 1
OD_TOUCH_IC_GT911 = 1
SD_SPI_PINS = ("mosi_pin", "sck_pin", "cs_pin", "miso_pin")
SD_OPTIONAL_PINS = ("power_pin", "card_detect_pin")
NOR_OPTIONAL_PINS = ("miso_pin", "wp_pin", "hold_pin")
# Board reservations enforced by od_board_epd_pin_reserved() for panel MOSI and SCK.
# nRF54 pins below 16 use the compact encoding here.
PANEL_SPI_RESERVED = {
    "xiao_nrf52840": {13, *range(20, 26)},
    "xiao_nrf54l15": {0x23, 0x25, 0x2A},
    "xiao_nrf54lm20a": set(range(0x1A, 0x1F)),
}


class PresetError(Exception):
    pass


def _load_yaml(path: Path):
    try:
        return yaml.safe_load(path.read_text(encoding="utf-8"))
    except yaml.YAMLError as e:
        raise PresetError(f"{path.relative_to(REPO)}: {e}") from None


def _sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _hexkey(v) -> str:
    return f"0x{int(str(v), 0):04X}"


# ------------------------------------------------------------------------- drive sources --
class DriveSources:
    """Every place panel drive data lives, looked up by key."""

    def __init__(self) -> None:
        self.main = json.loads((PANELS / "generated" / "drive_presets.json").read_text())
        self.nrf = json.loads((PANELS / "generated" / "drive_presets_nrf52811.json").read_text())
        doc = _load_yaml(PANELS / "panels.yaml")
        self.yaml = {_hexkey(e["id"]): e for e in doc["panels"]}
        self.reports = (_load_yaml(SRC / "glass_reports.yaml") or {}).get("reports") or []
        self._used_reports: set[int] = set()

    def views(self, ref) -> tuple[dict[str, dict], dict[str, str]]:
        """ref -> ({class: drive view}, {class: why there is none})."""
        if isinstance(ref, dict):
            if set(ref) != {"profile"}:
                raise PresetError(f"drive: {ref!r}: a mapping must be {{profile: <file>}}")
            return self._profile(ref["profile"]), {}
        key = _hexkey(ref)
        out: dict[str, dict] = {}
        why: dict[str, str] = {}
        p = self.main["panels"].get(key)
        if p is not None:
            target = self.main["panels"][p["alias_of"]] if "alias_of" in p else p
            for cls in ("default", "bg22"):
                t = target["targets"][cls]
                if t["packets"]:
                    out[cls] = self._main_view(key, target, t, cls)
                else:
                    why[cls] = "blocked: " + ", ".join(t.get("blocked_on") or ["no packets"])
        elif key in self.main.get("removed", {}):
            r = self.main["removed"][key]
            why["default"] = why["bg22"] = (f"no drive data for {r['name']}" +
                                            (f"; use {r['use']}" if r.get("use") else ""))
        if key in self.main.get("native_controllers", {}):
            out["default"] = self._native_view(key, self.main["native_controllers"][key])
        if key in self.nrf["panels"]:
            out["nrf52811"] = self._nrf_view(key, self.nrf["panels"][key])
        if key in self.yaml and self.yaml[key].get("status") == "provisional":
            out["telink"] = self._yaml_view(key, self.yaml[key], "telink")
            out["om6626"] = self._yaml_view(key, self.yaml[key], "om6626")
        if not out and not why:
            why["default"] = f"{key} is not in panels/ (drive_presets, nrf52811, panels.yaml)"
        return out, why

    @staticmethod
    def _modes(modes: list[dict], verified: str) -> list[dict]:
        """A source without per-mode status gives every mode the entry's."""
        return [{k: m[k] for k in ("index", "name", "refresh", "passes", "color_scheme") if k in m}
                | {"verified": m.get("verified", verified)} for m in modes]

    def _main_view(self, key: str, e: dict, t: dict, cls: str) -> dict:
        return {"source": "panels/generated/drive_presets.json", "key": key,
                "panel_ic_type": e["panel_ic_type"], "name": e["name"], "status": t["status"],
                "verified": t["verified"], "modes": self._modes(t["modes"], t["verified"]),
                "frame_layout": e.get("frame_layout") or {},
                "requires_escapes": t.get("requires_escapes") or [],
                "packets": [{"id": x["id"], "number": x["number"], "body_hex": x["body_hex"]}
                            for x in t["packets"]]}

    def _native_view(self, key: str, e: dict) -> dict:
        v = {"source": "panels/generated/drive_presets.json native_controllers", "key": key,
             "panel_ic_type": e["panel_ic_type"], "name": e["name"], "status": "native",
             "verified": "untested", "only_targets": ["esp32"],
             "frame_layout": {}, "requires_escapes": [],
             "packets": [{"id": x["id"], "number": x["number"], "body_hex": x["body_hex"]}
                         for x in e["packets"]]}
        v["modes"] = modes_of(v["packets"])
        return self._apply_reports(v, "default")

    def _nrf_view(self, key: str, e: dict) -> dict:
        verified = "glass" if str(e["verified"]).startswith("glass") else "untested"
        return {"source": "panels/generated/drive_presets_nrf52811.json", "key": key,
                "panel_ic_type": e["panel_ic_type"], "name": e["name"], "status": e["status"],
                "verified": verified, "verified_note": e["verified"],
                "modes": self._modes(e["modes"], verified),
                "frame_layout": {}, "requires_escapes": e.get("requires_escapes") or [],
                "packets": [{"id": x["id"], "number": x["number"], "body_hex": x["body_hex"]}
                            for x in e["packets"]]}

    def _yaml_view(self, key: str, e: dict, cls: str) -> dict:
        waves = {w: (PANELS / "waves" / f"{w}.bin").read_bytes() for w in ("wave_colour", "wave_edit")}
        pal = json.loads((PANELS / "palettes" / "palette16_photo_ODBEEBA6.json").read_text())
        pk = P.yaml_panel_packets(e, waves, pal)
        modes = [{"index": i, "name": m["name"], "refresh": "full", "passes": 1,
                  "verified": "untested"} for i, m in enumerate(e.get("modes") or [])]
        v = {"source": "panels/panels.yaml (provisional id)", "key": key,
             "panel_ic_type": int(str(e["id"]), 0), "name": e["name"], "status": "provisional",
             "verified": "untested", "modes": modes, "frame_layout": {}, "requires_escapes": [],
             "packets": [{"id": pid, "number": n, "body_hex": b.hex()} for n, pid, b in pk]}
        return self._apply_reports(v, cls)

    def _profile(self, name: str) -> dict[str, dict]:
        path = PANELS / "profiles" / name
        if not path.is_file():
            raise PresetError(f"drive: profile {name} not in panels/profiles/")
        doc = json.loads(path.read_text())
        disp = next((p for p in doc["packets"] if int(p["id"]) == 0x20), None)
        if disp is None:
            raise PresetError(f"profile {name}: no display packet")
        pit = int(disp["fields"]["panel_ic_type"], 0)
        pk = [{"id": int(p["id"]), "number": int(p["number"]),
               "body_hex": p["body"][2:] if p["body"].startswith("0x") else p["body"]}
              for p in doc["length_prefixed_packets"]]
        modes = modes_of(pk)
        v = {"source": f"panels/profiles/{name}", "key": f"0x{pit:04X}", "panel_ic_type": pit,
             "name": Path(name).stem, "status": "profile", "verified": "untested",
             "modes": modes, "frame_layout": {},
             "requires_escapes": [], "packets": pk}
        return {"bg22": self._apply_reports(v, "bg22")}

    def _apply_reports(self, v: dict, cls: str) -> dict:
        framed = framed_hex(v["packets"])
        sha = hashlib.sha256(bytes.fromhex(framed)).hexdigest()
        names = {m["name"] for m in v["modes"]}
        seen: set[str] = set()
        applied = []
        for i, r in enumerate(self.reports):
            if r["panel"] != v["key"] or r["target_class"] != cls:
                continue
            self._used_reports.add(i)
            if r["framed_sha256"] != sha:
                continue
            unknown = set(r["modes"]) - names - ({"full"} if not names else set())
            if unknown:
                raise PresetError(f"glass_reports.yaml: {v['key']} {cls} has no mode {sorted(unknown)}")
            seen |= set(r["modes"])
            applied.append({k: str(r[k]) for k in ("board", "firmware", "date", "reporter", "source")})
        for m in v["modes"]:
            if m["name"] in seen:
                m["verified"] = "glass"
        if applied and (not v["modes"] or v["modes"][0]["verified"] == "glass"):
            v["verified"] = "glass"
        v["glass_reports"] = applied
        return v

    def unused_reports(self) -> list[dict]:
        return [r for i, r in enumerate(self.reports) if i not in self._used_reports]


PKT_DISPLAY_MODE = 0xAE
PKT_DISPLAY_CANDIDATE = 0xB4
PKT_DISPLAY_ALT = 0xB5
CFG_INDEX_MAX = int(re.search(
    r"^#define OD_CFG_INDEX_MAX\s+(\d+)u?\b",
    (REPO / "shared" / "core" / "od_cfg_index.h").read_text(), re.M)[1])


def modes_of(packets: list[dict]) -> list[dict]:
    """Mode list read from the 0xAE bodies, for drive data that has no mode table of its own."""
    head = odcfg.layouts()["DisplayModeHead"]
    idx, name = head.field("mode_index"), head.field("mode_name")
    out = []
    for p in packets:
        if p["id"] == PKT_DISPLAY_MODE:
            b = bytes.fromhex(p["body_hex"])
            raw = b[name.offset:name.offset + name.size]
            out.append({"index": b[idx.offset], "name": raw.split(b"\0")[0].decode("ascii"),
                        "verified": "untested"})
    return sorted(out, key=lambda m: m["index"])


def framed_hex(packets: list[dict]) -> str:
    out = bytearray()
    for p in packets:
        b = bytes.fromhex(p["body_hex"])
        out += bytes([p["number"] & 0xFF, p["id"]]) + len(b).to_bytes(2, "little") + b
    return out.hex()


def _probe_body(candidate: dict) -> bytes:
    probe = candidate["probe"]
    if not isinstance(probe, list) or any(not isinstance(s, str) for s in probe):
        raise ValueError("probe must be a list of sequence step strings")
    seq = P.encode_yaml_steps(probe, context="probe")
    steps = P.walk_seq(seq)
    if (len(seq) > 255 or P.count_steps(steps) > P.MAX_STEPS
            or any(s[0] not in ("cmd", "delay", "pin", "read_scratch") for s in steps)):
        raise ValueError("probe exceeds its bounds or uses a step other than command, delay, set pin or read")
    expect, mask = (bytes.fromhex(candidate[k]) for k in ("expect", "mask"))
    if not 1 <= len(expect) == len(mask) <= P.SCRATCH_LEN:
        raise ValueError("expect and mask must have equal lengths of 1 to 16 bytes")
    read_len = max((s[2] for s in steps if s[0] == "read_scratch"), default=0)
    if not any(mask) or any(mask[read_len:]):
        raise ValueError("mask must select at least one bit and only scratch bytes written by the probe")
    return bytes([0, len(seq), len(expect)]) + seq + expect + mask


def _alternate_drive(name: str) -> list[tuple[int, int, bytes]]:
    if not isinstance(name, str) or not ID_RE.fullmatch(name):
        raise ValueError("drive must name a lowercase kebab-case file in panels/candidates/")
    path = CANDIDATE_DRIVES / f"{name}.yaml"
    entry = _load_yaml(path)
    _check_keys(str(path), entry, {"busy", "init_sequences", "modes", "sleep_sequence", "lut", "colour", "temp_gate"},
                required=("modes",))
    modes = entry["modes"]
    indices = []
    for pos, m in enumerate(modes):
        _check_keys(f"{path}: modes[{pos}]", m,
                    {"index", "name", "init", "passes", "color_scheme", "lut_per_pass", "vsn1_per_pass", "temp_gate"},
                    required=("name", "init"))
        indices.append(m.get("index", pos))
        passes = m.get("passes", 1)
        if (not 1 <= passes <= 8 or len(m.get("lut_per_pass") or []) > passes
                or len(m.get("vsn1_per_pass") or []) > passes):
            raise ValueError("alternate mode needs 1 to 8 passes and at most one LUT and VSN1 per pass")
    if (0 not in indices or len(set(indices)) != len(indices) or len(indices) > 32
            or any(type(i) is not int or not 0 <= i < 255 for i in indices)):
        raise ValueError("alternate drive needs 1 to 32 unique mode indices including mode 0")
    wave_names = {w for m in modes for w in (m.get("lut_per_pass") or []) if w}
    if len(wave_names) > P.MAX_LUT_SLOTS:
        raise ValueError("alternate drive has more than 8 LUT slots")
    wave_paths = {p.stem: p for p in (PANELS / "waves").glob("*.bin")}
    waves = {w: wave_paths[w].read_bytes() for w in wave_names}
    packets = P.yaml_panel_packets(entry, waves, None)
    if any(P.count_steps(P.walk_seq(P.mode_seq(body)[0])) > P.MAX_STEPS
           for _, pid, body in packets if pid == P.PKT_MODE):
        raise ValueError(f"alternate mode exceeds {P.MAX_STEPS} sequence steps")
    if packets[0][2][odcfg.layouts()["DisplayPanelHead"].field("sleep_seq_len").offset] > P.SLEEP_MAX:
        raise ValueError(f"alternate sleep sequence exceeds {P.SLEEP_MAX} bytes")
    return packets


def candidate_packets(candidate: dict, drive: dict) -> list[dict]:
    """The instance-0 probe and its wrapped alternate drive packets."""
    if not isinstance(candidate, dict) or set(candidate) != {"drive", "probe", "expect", "mask"}:
        raise ValueError("a panel candidate must have drive, probe, expect and mask")
    default_panel = None
    default_modes = {}
    for p in drive["packets"]:
        pid, body = p["id"], bytes.fromhex(p["body_hex"])
        if pid == P.PKT_CONTROLLER:
            raise ValueError("candidates require a command-sequence display without 0xB3")
        if pid == P.PKT_PANEL and body[:1] == b"\0":
            if default_panel is None:
                default_panel = body
        elif pid == P.PKT_MODE and len(body) >= 2 and body[0] == 0:
            default_modes.setdefault(body[1], body)
    if default_panel is None or 0 not in default_modes:
        raise ValueError("candidate needs a default panel and mode 0")

    panel = odcfg.layouts()["DisplayPanelHead"]
    flags, cmap = panel.field("panel_flags").offset, panel.field("code_map")
    mode = odcfg.layouts()["DisplayModeHead"]
    scheme, passes = (mode.field(k).offset for k in ("color_scheme", "passes"))
    seq_len = mode.field("seq_len").offset

    def tail_offset(body: bytes) -> int:
        stored = int.from_bytes(body[seq_len:seq_len + 2], "little")
        end = mode.size + (stored & ~P.SEQ_COMPRESSED)
        if end > len(body):
            raise ValueError("mode sequence overruns packet")
        return end

    out = [{"id": PKT_DISPLAY_CANDIDATE, "number": 0, "body_hex": _probe_body(candidate).hex()}]
    for number, pid, body in _alternate_drive(candidate["drive"]):
        if pid == P.PKT_PANEL:
            if len(default_panel) < panel.size:
                raise ValueError("short default panel packet")
            body = bytearray(body)
            body[flags] = ((body[flags] & ~P.PANEL_FLAG_GRAY4_MAP)
                           | (default_panel[flags] & P.PANEL_FLAG_GRAY4_MAP))
            code_map = slice(cmap.offset, cmap.offset + cmap.size)
            body[code_map] = default_panel[code_map]
        elif pid == P.PKT_MODE:
            default = default_modes.get(number)
            if (default is None or len(default) < mode.size
                    or (body[scheme], body[passes]) != (default[scheme], default[passes])):
                raise ValueError(f"alternate mode {number} needs a default with the same stored scheme and passes")
            tail = default[tail_offset(default):]
            if (len(tail) >= 2 and tail[0] == 1 and tail[1] & (P.MODE_AREA | P.MODE_FAST)
                    and any(s[0] == "pixel_xform" for s in P.walk_seq(P.mode_seq(body)[0]))):
                raise ValueError(f"alternate mode {number} uses PIXEL_XFORM with a rectangle mode")
            body = body[:tail_offset(body)] + tail
        out.append({"id": PKT_DISPLAY_ALT, "number": number, "body_hex": (bytes([0, pid]) + body).hex()})
    return out


# ------------------------------------------------------------------------------- sources --
def _check_keys(where: str, d: dict, allowed: set[str], *, required: tuple[str, ...] = ("index", "name")) -> None:
    extra = sorted(map(str, set(d) - allowed))
    if extra:
        raise PresetError(f"{where}: unknown key(s) {', '.join(extra)}")
    for k in required:
        if k not in d:
            raise PresetError(f"{where}: missing {k}")


def _packet(where: str, pid: int, fields: dict, allowed: set[str] | None = None) -> bytes:
    if not isinstance(fields, dict):
        raise PresetError(f"{where}: {odcfg.PACKETS[pid][0]} must be a mapping")
    if allowed is not None:
        extra = sorted(set(fields) - allowed)
        if extra:
            raise PresetError(f"{where}: {odcfg.PACKETS[pid][0]} may not set {', '.join(extra)}")
    try:
        return odcfg.encode(pid, fields)
    except ValueError as e:
        raise PresetError(f"{where}: {e}") from None


def _check_flash_records(where: str, bodies: list[bytes]) -> list[dict]:
    if len(bodies) > 2:
        raise PresetError(f"{where}: flash_config allows at most two records")
    records = [odcfg.decode(FLASH_CONFIG, body) for body in bodies]
    if sum(flash["flash_ic_type"] == OD_FLASH_IC_SD_CARD for flash in records) > 1:
        raise PresetError(f"{where}: flash_config allows at most one SD-type record")
    for i, flash in enumerate(records):
        if flash["flash_ic_type"] != OD_FLASH_IC_SD_CARD:
            continue
        if flash["flags"] & OD_FLASH_FLAG_ENABLED:
            raise PresetError(f"{where}: flash_config: OD_FLASH_FLAG_ENABLED (bit 0) must be clear for SD")
        field = f"flash_config[{i}]"
        if flash["mode"] != 0:
            raise PresetError(f"{where}: {field}.mode must be 0 for SD")
        for name in SD_SPI_PINS:
            if flash[name] in (0, 0xFF):
                raise PresetError(f"{where}: {field}.{name} must name an SD GPIO (got 0x{flash[name]:02X})")
        pin = flash["power_pin"]
        if pin not in (0, 0xFF) and flash["power_active"] > 1:
            raise PresetError(f"{where}: {field}.power_active must be 0 or 1 for GPIO{pin} ({field}.power_pin)")
    return records


def _check_board_pins(where: str, board: dict, powers: dict, flash_records: list[dict]) -> None:
    def pin_key(pin: int) -> int:
        # A low-numbered nRF54 pin can be encoded in either packed format.
        if board["target"] == "nrf54" and 0x80 <= pin < 0xFF and not pin & 0x10:
            return ((pin >> 1) & 0x30) | (pin & 0x0F)
        return pin

    def add(pins: dict[int, str], prefix: str, fields: dict, names: Sequence[str], *,
            zero_unused: Sequence[str] = (), sources: dict[str, str] | None = None) -> None:
        for name in names:
            pin = fields[name]
            if pin != 0xFF and (pin != 0 or name not in zero_unused):
                field = f"{prefix}.{name}"
                if sources is not None:
                    field += f" (from {sources[name]})"
                pins.setdefault(pin_key(pin), field)

    def check(first: dict[int, str], second: dict[int, str]) -> None:
        for pin, field in first.items():
            if pin in second:
                raise PresetError(f"{where}: GPIO{pin} conflict between {field} and {second[pin]}")

    body = odcfg.encode(0x01, board["system_config"])
    system = odcfg.decode(0x01, body)
    hold_field = odcfg.layout(0x01).field("sleep_hold_pins")
    hold_entries = [(i, pin_key(pin), f"system_config.sleep_hold_pins[{i}]")
                    for i, pin in enumerate(body[hold_field.offset:hold_field.offset + hold_field.size])
                    if pin not in (0, 0xFF)]
    hold = {pin: field for _, pin, field in hold_entries}
    power_pins, panel, leds, inputs = {}, {}, {}, {}
    aux_power = ("pwr_pin_2", "pwr_pin_3")
    add(power_pins, "system_config", system, ("pwr_pin", *aux_power), zero_unused=aux_power)

    # All display options use the board's wiring. Flash/SD can share the panel SPI bus,
    # and a display controller can use the board's D/C pin as MISO.
    display = odcfg.decode(0x20, odcfg.encode(0x20, board["display"]))
    reserved = PANEL_SPI_RESERVED.get(board["install"].get("board"), ())
    for name in ("data_pin", "clk_pin"):
        pin = display[name]
        if pin_key(pin) in reserved:
            raise PresetError(f"{where}: GPIO{pin} is reserved for board hardware (display.{name})")
    add(panel, "display", display, PANEL_PINS, zero_unused=AUX_PINS)
    panel_non_bus = {}
    add(panel_non_bus, "display", display,
        tuple(name for name in PANEL_PINS if name not in ("clk_pin", "data_pin", "dc_pin")),
        zero_unused=AUX_PINS)
    for i, item in enumerate(board.get("led", [])):
        add(leds, f"led[{i}]", odcfg.decode(0x21, odcfg.encode(0x21, item)),
            ("led_1_r", "led_2_g", "led_3_b", "led_4"))
    for i, item in enumerate(board.get("binary_inputs", [])):
        fields = odcfg.decode(0x25, odcfg.encode(0x25, item))
        mask = fields["pins_used"]
        # ESP32 and Zephyr accept a zero mask as all configured slots.
        if mask == 0 and board["target"] in ("esp32", "nrf52840", "nrf54"):
            mask = 0xFF
        names = [f"input_pin_{n + 1}" for n in range(8) if mask & (1 << n)]
        add(inputs, f"binary_inputs[{i}]", fields, names)

    # RGB channels can share a pin, and a latch board can use pwr_pin_3 as its shutdown button.
    for first, second in ((hold, panel), (hold, leds), (hold, inputs),
                          (leds, panel), (leds, inputs), (panel, inputs)):
        check(first, second)
    for other in (hold, panel, leds):
        check(other, power_pins)

    peripherals = {}
    for packet in ("data_bus", "touch_controller", "buzzer"):
        pid = odcfg.PACKET_ID[packet]
        for i, item in enumerate(board.get(packet, [])):
            fields = odcfg.decode(pid, odcfg.encode(pid, item))
            pins = {}
            if packet == "data_bus" and fields["bus_type"] == OD_BUS_TYPE_I2C:
                add(pins, f"{packet}[{i}]", fields, ("pin_1", "pin_2"))
            if packet == "touch_controller":
                names = ("rst_pin", "enable_pin")
                if fields["touch_ic_type"] == OD_TOUCH_IC_GT911:
                    names += ("int_pin",)
                elif board["target"] != "esp32":
                    continue
                # ESP32 drives reset and power low in deep sleep even for disabled touch.
                add(pins, f"{packet}[{i}]", fields, names, zero_unused=("enable_pin",))
            if packet == "buzzer" and fields["drive_pin"] != 0xFF:
                add(pins, f"{packet}[{i}]", fields, ("drive_pin", "enable_pin"))
            check(hold, pins)
            peripherals.update(pins)

    storage = {}
    sd_cs, nor_cs = {}, {}
    for i, flash in enumerate(flash_records):
        sd = flash["flash_ic_type"] == OD_FLASH_IC_SD_CARD
        if not sd and (flash["flash_ic_type"] != OD_FLASH_IC_AUTO or not flash["flags"] & OD_FLASH_FLAG_ENABLED):
            continue
        if sd:
            names = (*SD_SPI_PINS, *SD_OPTIONAL_PINS)
            zero_unused = names
        else:
            names = ("mosi_pin", "sck_pin", "cs_pin", *NOR_OPTIONAL_PINS)
            zero_unused = NOR_OPTIONAL_PINS
        pins = {}
        wp_pin = flash["wp_pin"]
        for name in names:
            pin = flash[name]
            if pin == 0xFF or (pin == 0 and name in zero_unused):
                continue
            # NOR /WP and /HOLD are both held high, so /WP can represent a shared line.
            if name == "hold_pin" and wp_pin not in (0, 0xFF) and pin_key(pin) == pin_key(wp_pin):
                continue
            role = {pin_key(pin): f"flash_config[{i}].{name}"}
            check(role, pins)
            if name in ("cs_pin", *SD_OPTIONAL_PINS, "wp_pin", "hold_pin"):
                check(role, panel)
            elif sd or name == "miso_pin":
                check(role, panel_non_bus)
            if name == "cs_pin":
                (sd_cs if sd else nor_cs).update(role)
            pins.update(role)
        storage.update(pins)
        if sd:
            # The SD driver holds power off and idles CS low with switched power, high otherwise.
            switched = flash["power_pin"] not in (0, 0xFF)
            idle = {pin_key(flash["cs_pin"]): not switched}
            if switched:
                idle[pin_key(flash["power_pin"])] = flash["power_active"] == 0
            for index, pin, field in hold_entries:
                high = bool(system["sleep_hold_high"] & (1 << index))
                if pin in pins and idle.get(pin) != high:
                    check({pin: pins[pin]}, {pin: field})
    check(sd_cs, nor_cs)
    for other in (leds, inputs, power_pins):
        check(storage, other)

    for power_id, power in powers.items():
        pins = {}
        fields, overrides = _power_fields(board, power)
        fields = odcfg.decode(0x04, odcfg.encode(0x04, fields))
        charger = ("charge_enable_pin", "charge_state_pin", "usb_power_pin")
        names = ("battery_sense_pin", "battery_sense_enable_pin", *charger)
        sources = {name: "board power_defaults override" if name in overrides else "power.yaml"
                   for name in names}
        add(pins, f"power_option[{power_id}]", fields, names, zero_unused=charger, sources=sources)
        for other in (hold, panel, leds, storage):
            check(other, pins)
        # ESP32 makes this pin a plain input, which would stop a button or a bus on it.
        usb = {}
        add(usb, f"power_option[{power_id}]", fields, ("usb_power_pin",), zero_unused=charger, sources=sources)
        for other in (inputs, power_pins, peripherals):
            check(other, usb)


def load_sources() -> dict:
    boards, displays = {}, {}
    for path in sorted((SRC / "boards").glob("*.yaml")):
        b = _load_yaml(path)
        where = f"boards/{path.name}"
        _check_keys(where, b, BOARD_KEYS)
        if b.get("target") not in TARGETS:
            raise PresetError(f"{where}: target must be one of {', '.join(TARGETS)}")
        for k in ("system_config", "manufacturer_data", "display", "connector_pins", "install"):
            if k not in b:
                raise PresetError(f"{where}: missing {k}")
        _packet(where, 0x01, b["system_config"])
        _packet(where, 0x02, b["manufacturer_data"])
        _packet(where, 0x20, b["display"], BOARD_DISPLAY_FIELDS)
        if "panel_candidates" in b and not isinstance(b["panel_candidates"], dict):
            raise PresetError(f"{where}: panel_candidates must be a mapping keyed by display id")
        if "power_defaults" in b:
            _packet(where, 0x04, b["power_defaults"], set(POWER_OVERLAY))
        for name in BOARD_REPEATABLE:
            items = b.get(name, [])
            if not isinstance(items, list):
                raise PresetError(f"{where}: {name} must be a list")
            for it in items:
                _packet(where, odcfg.PACKET_ID[name], it)
        boards[path.stem] = b
    for path in sorted((SRC / "displays").glob("*.yaml")):
        d = _load_yaml(path)
        where = f"displays/{path.name}"
        _check_keys(where, d, DISPLAY_KEYS)
        for k in ("display", "connector_pins", "drive"):
            if k not in d:
                raise PresetError(f"{where}: missing {k}")
        _packet(where, 0x20, d["display"], DISPLAY_FIELDS)
        for k in ("pixel_width", "pixel_height", "color_scheme"):
            if k not in d["display"]:
                raise PresetError(f"{where}: display.{k} is required")
        displays[path.stem] = d
    power = _load_yaml(SRC / "power.yaml") or {}
    for pid_, p in power.items():
        _check_keys(f"power.yaml {pid_}", p, POWER_KEYS)
        _packet(f"power.yaml {pid_}", 0x04, p["power_option"])
        if "power_mode" not in p["power_option"]:
            raise PresetError(f"power.yaml {pid_}: power_option.power_mode is required")
    registry = json.loads((SRC / "index_registry.json").read_text())
    src = {"boards": boards, "displays": displays, "power": power, "registry": registry}
    check_ids(src)
    for bid, board in boards.items():
        where = f"boards/{bid}.yaml"
        flash = _check_flash_records(where, [odcfg.encode(FLASH_CONFIG, item)
                                             for item in board.get("flash_config", [])])
        _check_board_pins(where, board, power, flash)
    return src


SECTIONS = ("boards", "displays", "power")


def check_ids(src: dict) -> None:
    """Ids are share-URL keys, indexes are burned into devices: both are permanent."""
    reg = src["registry"]
    for sec in SECTIONS:
        rkey = sec
        block = reg.get(rkey)
        if not isinstance(block, dict):
            raise PresetError(f"index_registry.json: missing {rkey}")
        owners: dict[int, str] = {}
        for rid, idx in block.items():
            if idx in owners:
                raise PresetError(f"index_registry.json {rkey}: index {idx} owned by {owners[idx]} and {rid}")
            owners[idx] = rid
        for pid_, p in src[sec].items():
            if not ID_RE.match(pid_):
                raise PresetError(f"{sec} {pid_!r}: id must be lowercase kebab-case")
            if pid_ not in block:
                raise PresetError(f"{sec} {pid_}: not in index_registry.json {rkey} "
                                  f"(add it with the next free index, {max(block.values()) + 1})")
            if block[pid_] != p["index"]:
                raise PresetError(f"{sec} {pid_}: index {p['index']}, registry says {block[pid_]}; "
                                  f"an index never changes")
    for bid, b in src["boards"].items():
        for k, sec in (("display", "displays"), ("power", "power")):
            ref = (b.get("defaults") or {}).get(k)
            if ref is not None and ref not in src[sec]:
                raise PresetError(f"boards/{bid}.yaml: defaults.{k} {ref!r} is not a preset")


# ------------------------------------------------------------------------------ compose --
def compatible(board: dict, display: dict) -> bool:
    layout = display["display"]
    if board["target"] == "bg22" and (layout.get("frame_split") or layout.get("row_order")):
        return False
    return bool(set(board["connector_pins"]) & set(display["connector_pins"]))


def _power_fields(board: dict, power: dict) -> tuple[dict, dict]:
    fields = power["power_option"]
    overrides = {}
    if fields.get("power_mode") != POWER_MODE_USB:
        defaults = board.get("power_defaults", {})
        overrides = {k: defaults[k] for k in POWER_OVERLAY if k in defaults}
    return fields | overrides, overrides


def compose(board: dict, display: dict, power: dict, drive: dict | None, *,
            indexes: tuple[int, int, int] | None = None,
            candidates: Sequence[dict] = ()) -> list[tuple[int, bytes]]:
    """The config the setup tool writes for this choice on firmware 3.x, without the user's
    own secrets (Wi-Fi, key, Find My) and with empty data_extended strings.
    `drive` is the display's drive view for the board's class, or None (no drive data).
    `candidates` is the board's generated candidate packet list for this display."""
    sysc = board["system_config"]
    man = dict(board["manufacturer_data"])
    if indexes is not None:
        man.update(simple_config_driver_index=indexes[0], simple_config_display_index=indexes[1],
                   simple_config_power_index=indexes[2])
    pw, _ = _power_fields(board, power)
    disp = {f"aux_pin_{i}": AUX_NONE for i in range(1, 7)}
    if drive:
        disp.update(drive["frame_layout"])
    disp.update(display["display"])
    disp.update({k: v for k, v in board["display"].items() if k != "transmission_modes"})
    disp["transmission_modes"] = board["display"].get(
        "transmission_modes", display["display"].get("transmission_modes", DEFAULT_TRANSMISSION_MODES))
    disp.update(instance_number=0, display_technology=DISPLAY_TECHNOLOGY_EPD,
                panel_ic_type=drive["panel_ic_type"] if drive else display.get("panel_ic_type_2x", 0))
    pk: list[tuple[int, bytes]] = [
        (0x01, odcfg.encode(0x01, sysc)),
        (0x02, odcfg.encode(0x02, man)),
        (0x04, odcfg.encode(0x04, pw)),
        (0x20, odcfg.encode(0x20, disp)),
    ]
    for name in BOARD_REPEATABLE:
        for it in board.get(name, []):
            pk.append((odcfg.PACKET_ID[name], odcfg.encode(odcfg.PACKET_ID[name], it)))
    pk.append((0x2C, odcfg.encode(0x2C, {})))
    pk.sort(key=lambda x: x[0])
    for packets in ((drive or {}).get("packets", []), candidates):
        pk.extend((p["id"], bytes.fromhex(p["body_hex"])) for p in packets)
    return pk


def options_bytes(board: dict) -> int:
    """Bytes the user's own choices may add: Wi-Fi on ESP32, the key where encryption is
    supported, Find My where secrets are accepted (framed legacy packets)."""
    n = 0
    if board["target"] == "esp32":
        n += 2 + odcfg.layout(0x26).size
    if board.get("supports_encryption", True) and board["target"] != "nrf52811":
        n += 2 + odcfg.layout(0x27).size + 2 + odcfg.layout(0x2D).size
    return n


def check_fit(board: dict, packets: list[tuple[int, bytes]], where: str) -> int:
    """Return the composed size, after checking both firmware limits."""
    indexed = sum(0xAE <= pid <= 0xB2 or pid == PKT_DISPLAY_ALT
                  or (pid == P.PKT_CONTROLLER and board["target"] == "esp32")
                  for pid, _ in packets)
    if indexed > CFG_INDEX_MAX:
        raise PresetError(f"{where}: {indexed} indexed packets exceed OD_CFG_INDEX_MAX ({CFG_INDEX_MAX})")
    size = 5 + sum((4 if pid >= 0x80 else 2) + len(body) for pid, body in packets)
    with_options = size + options_bytes(board)
    cap = TARGETS[board["target"]]["config_cap"]
    if with_options > cap:
        raise PresetError(f"{where}: {with_options} bytes with options exceed config cap ({cap})")
    return size


def drive_for(board: dict, views: dict) -> dict | None:
    cls = TARGETS[board["target"]]["class"]
    v = views.get(cls)
    if v is None or board["target"] not in v.get("only_targets", [board["target"]]):
        return None
    return v


# --------------------------------------------------------------------------------- build --
def _fields_json(d: dict) -> dict:
    return {k: (v if not isinstance(v, list) else list(v)) for k, v in d.items()}


def build() -> dict:
    src = load_sources()
    ds = DriveSources()
    boards_out, displays_out, power_out = [], [], []
    views_of: dict[str, dict] = {}
    candidates_of: dict[str, dict[str, list[dict]]] = {}
    for did, d in src["displays"].items():
        try:
            views, why = ds.views(d["drive"])
        except PresetError as e:
            raise PresetError(f"displays/{did}.yaml: {e}") from None
        views_of[did] = views
        displays_out.append({
            "id": did, "index": d["index"], "name": d["name"],
            "connector_pins": d["connector_pins"],
            "panel_ic_type_2x": d.get("panel_ic_type_2x"),
            "drive_ref": d["drive"] if isinstance(d["drive"], dict) else _hexkey(d["drive"]),
            "fields": {"display": _fields_json(d["display"])},
            "drive": {cls: dict(v, framed_hex=framed_hex(v["packets"]),
                                drive_bytes=len(framed_hex(v["packets"])) // 2)
                      for cls, v in sorted(views.items())},
            "no_drive": dict(sorted(why.items())),
            **({"notes": d["notes"]} if d.get("notes") else {}),
        })
    for bid, b in src["boards"].items():
        packets = [{"id": 0x01, "body_hex": odcfg.encode(0x01, b["system_config"]).hex()},
                   {"id": 0x02, "body_hex": odcfg.encode(0x02, b["manufacturer_data"]).hex()}]
        for name in BOARD_REPEATABLE:
            for it in b.get(name, []):
                pid = odcfg.PACKET_ID[name]
                packets.append({"id": pid, "body_hex": odcfg.encode(pid, it).hex()})
        packets.sort(key=lambda p: p["id"])
        fields = {k: (_fields_json(b[k]) if isinstance(b[k], dict) else [_fields_json(x) for x in b[k]])
                  for k in ("system_config", "manufacturer_data", "display", "power_defaults",
                            *BOARD_REPEATABLE) if k in b}
        cls = TARGETS[b["target"]]["class"]
        offered = sorted(did for did, d in src["displays"].items()
                         if compatible(b, d) and drive_for(b, views_of[did]) is not None)
        candidates = {}
        for did, candidate in b.get("panel_candidates", {}).items():
            where = f"boards/{bid}.yaml: panel_candidates.{did}"
            if did not in offered:
                raise PresetError(f"{where}: no compatible default drive")
            try:
                candidates[did] = candidate_packets(candidate, drive_for(b, views_of[did]))
            except (IndexError, KeyError, TypeError, ValueError, OSError, PresetError) as e:
                raise PresetError(f"{where}: {e}") from None
        candidates_of[bid] = candidates
        boards_out.append({
            "id": bid, "index": b["index"], "name": b["name"], "target": b["target"],
            "drive_class": cls, "config_cap": TARGETS[b["target"]]["config_cap"],
            "connector_pins": b["connector_pins"],
            "supports_encryption": b.get("supports_encryption", b["target"] != "nrf52811"),
            "defaults": b.get("defaults") or {}, "install": b["install"],
            "fields": fields, "packets": packets, "displays_3x": offered,
            **({"panel_candidates": candidates} if candidates else {}),
        })
    for pid_, p in src["power"].items():
        power_out.append({"id": pid_, "index": p["index"], "name": p["name"],
                          "fields": {"power_option": _fields_json(p["power_option"])},
                          "body_hex": odcfg.encode(0x04, p["power_option"]).hex()})
    stale = ds.unused_reports()
    if stale:
        raise PresetError("presets/simple_config/glass_reports.yaml: no drive data for "
                          + ", ".join(f"{r['panel']} {r['target_class']}" for r in stale))
    combos = 0
    worst: dict[str, dict] = {}
    for bid, b in src["boards"].items():
        for did, d in src["displays"].items():
            if not compatible(b, d):
                continue
            v = drive_for(b, views_of[did])
            pk = compose(b, d, next(iter(src["power"].values())), v,
                         candidates=candidates_of[bid].get(did, []))
            # Power choices and their overlays all have the same fixed packet size.
            n = check_fit(b, pk, f"{bid} + {did}")
            combos += 1
            w = worst.setdefault(bid, {"bytes": 0, "display": None})
            if n > w["bytes"]:
                w.update(bytes=n, display=did)
    for bo in boards_out:
        w = worst.get(bo["id"], {"bytes": 0, "display": None})
        bo["largest_config"] = {"display": w["display"], "bytes": w["bytes"],
                                "with_options": w["bytes"] + options_bytes(src["boards"][bo["id"]])}
    return {
        "schema": SCHEMA, "schema_version": SCHEMA_VERSION,
        "schema_minor": SCHEMA_MINOR,
        "generator": "presets/tools/gen_simple_config.py",
        "sources": {
            "drive_presets_json_sha256": _sha(PANELS / "generated" / "drive_presets.json"),
            "drive_presets_nrf52811_json_sha256": _sha(PANELS / "generated" / "drive_presets_nrf52811.json"),
            "panels_yaml_sha256": _sha(PANELS / "panels.yaml"),
            "structs_h_sha256": _sha(odcfg.STRUCTS_H),
        },
        "targets": TARGETS,
        "compose": {
            "packet_order": "ascending id, then the display's drive packets in their order",
            "power_overlay": list(POWER_OVERLAY),
            "default_transmission_modes": DEFAULT_TRANSMISSION_MODES,
        },
        "boards": sorted(boards_out, key=lambda x: x["index"]),
        "displays": sorted(displays_out, key=lambda x: x["index"]),
        "power": sorted(power_out, key=lambda x: x["index"]),
        "combinations": combos,
    }


def render(obj: dict) -> str:
    return json.dumps(obj, indent=1, ensure_ascii=False) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="exit 1 if the committed output is stale")
    args = ap.parse_args()
    try:
        text = render(build())
    except PresetError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    if args.check:
        if not OUT.is_file() or OUT.read_text(encoding="utf-8") != text:
            print(f"stale: {OUT.relative_to(REPO)}; run presets/tools/gen_simple_config.py", file=sys.stderr)
            return 1
        return 0
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(text, encoding="utf-8")
    print(f"wrote {OUT.relative_to(REPO)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
