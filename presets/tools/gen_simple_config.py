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
from pathlib import Path

import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
import odcfg  # noqa: E402

REPO = odcfg.REPO
SRC = REPO / "presets" / "simple_config"
PANELS = REPO / "panels"
OUT = REPO / "presets" / "generated" / "simple_config_presets.json"
sys.path.insert(0, str(PANELS / "tools"))

SCHEMA = "opendisplay.simple_config_presets"
SCHEMA_VERSION = 1
SCHEMA_MINOR = 0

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
              *BOARD_REPEATABLE}
DISPLAY_KEYS = {"index", "name", "connector_pins", "panel_ic_type_2x", "drive", "display", "notes"}
POWER_KEYS = {"index", "name", "power_option"}
ID_RE = re.compile(r"^[a-z0-9]+(?:-[a-z0-9]+)*$")

# Fields of 0x20 a board may set: its wiring, its transmission modes and its enclosure's rotation.
BOARD_DISPLAY_FIELDS = {"reset_pin", "busy_pin", "dc_pin", "cs_pin", "data_pin", "clk_pin",
                        "cs_pin_2", "aux_pin_1", "aux_pin_2", "aux_pin_3", "aux_pin_4", "aux_pin_5",
                        "aux_pin_6", "transmission_modes", "rotation"}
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
                 "charge_enable_pin", "charge_state_pin", "charger_flags", "sleep_timeout_ms",
                 "tx_power")
POWER_MODE_USB = 2
DEFAULT_TRANSMISSION_MODES = 9   # bit 0 compression (bit 1 is its deprecated alias) + bit 3 direct write
DISPLAY_TECHNOLOGY_EPD = 1
AUX_NONE = 0xFF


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
        import pdlib as P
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


# ------------------------------------------------------------------------------- sources --
def _check_keys(where: str, d: dict, allowed: set[str]) -> None:
    extra = sorted(set(d) - allowed)
    if extra:
        raise PresetError(f"{where}: unknown key(s) {', '.join(extra)}")
    for k in ("index", "name"):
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
    return bool(set(board["connector_pins"]) & set(display["connector_pins"]))


def compose(board: dict, display: dict, power: dict, drive: dict | None, *,
            indexes: tuple[int, int, int] | None = None) -> list[tuple[int, bytes]]:
    """The config the setup tool writes for this choice on firmware 3.x, without the user's
    own secrets (Wi-Fi, key, Find My) and with empty data_extended strings.
    `drive` is the display's drive view for the board's class, or None (no drive data)."""
    sysc = board["system_config"]
    man = dict(board["manufacturer_data"])
    if indexes is not None:
        man.update(simple_config_driver_index=indexes[0], simple_config_display_index=indexes[1],
                   simple_config_power_index=indexes[2])
    pw = dict(power["power_option"])
    if pw.get("power_mode") != POWER_MODE_USB:
        for k in POWER_OVERLAY:
            if k in board.get("power_defaults", {}):
                pw[k] = board["power_defaults"][k]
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
    for p in (drive or {}).get("packets", []):
        pk.append((p["id"], bytes.fromhex(p["body_hex"])))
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
        boards_out.append({
            "id": bid, "index": b["index"], "name": b["name"], "target": b["target"],
            "drive_class": cls, "config_cap": TARGETS[b["target"]]["config_cap"],
            "connector_pins": b["connector_pins"],
            "supports_encryption": b.get("supports_encryption", b["target"] != "nrf52811"),
            "defaults": b.get("defaults") or {}, "install": b["install"],
            "fields": fields, "packets": packets, "displays_3x": offered,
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
            n = len(odcfg.blob(compose(b, d, next(iter(src["power"].values())), v)))
            combos += 1
            w = worst.setdefault(bid, {"bytes": 0, "display": None})
            if n > w["bytes"]:
                w.update(bytes=n, display=did)
    for bo in boards_out:
        w = worst.get(bo["id"], {"bytes": 0, "display": None})
        bo["largest_config"] = {"display": w["display"], "bytes": w["bytes"],
                                "with_options": w["bytes"] + options_bytes(src["boards"][bo["id"]])}
    return {
        "schema": SCHEMA, "schema_version": SCHEMA_VERSION, "schema_minor": SCHEMA_MINOR,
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
