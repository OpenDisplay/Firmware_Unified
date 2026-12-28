#!/usr/bin/env python3
"""Generate panels/generated/* from panels/derived_2x.json and panels.yaml.

    python3 panels/tools/gen_all.py           regenerate
    python3 panels/tools/gen_all.py --check   exit 1 if a committed output is stale

Per legacy panel_ic_type (panels/panel_ids.json):
  - derived entries: the 2.x Firmware init/refresh/sleep flows, already turned into od_epd steps
    and LUT slots per target class (pdlib.CLASSES) in panels/derived_2x.json, are encoded as
    0xB1 / 0xAE / 0xAF. Their status (equivalent / differs / blocked) is the verdict recorded
    when they were derived;
  - panels.yaml entries are encoded from the YAML;
  - every view is replayed through shared/core/od_epd.c built with that class's limits, to show
    it runs;
  - experimental refresh modes (gen_refresh_modes.py) are built on the stock class views and
    merged into each class whose config they fit and whose replay accepts them;
  - emit drive_presets.json, coverage.md, refresh_modes.json and tests/host/refresh_modes.inc.
The IT8951 / FastEPD parallel ids get no sequence data: drive_presets.json `native_controllers`
carries their 0xB3 display_controller packet and any native 0xAE modes, encoded from panels.yaml.
Needs a C compiler; PyYAML only for the panels.yaml entries (falls back to the committed presets
when it is missing).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import pdlib as P  # noqa: E402

OUT_PRESETS = P.GENERATED / "drive_presets.json"
DERIVED = json.loads((P.PANELS / "derived_2x.json").read_text())
OUT_COVERAGE = P.GENERATED / "coverage.md"
# Stock keys whose gen_refresh_modes.py set is merged into the published entry. 0x0042 is not:
# its set is the EE02 7.09in (another panel on the same key, lab mode order), so merging it would
# put 7.09in modes on the 13.3in.
# Modes of a set kept out of the published entry (they stay in refresh_modes.json), keyed
# (set, mode, class); class None = every class.
REFRESH_LEFT_OUT = {
    ("s73_spectra6", "test_cool", None): "upload-path acceptance test (stock set 6 as a custom table)",
    ("s73_spectra6", "test_warm", None): "upload-path acceptance test (stock set 7 as a custom table)",
    # The M3 Pro Silabs board + this panel is 8 B over the BG22 cap with full_quick in.
    ("ep29yr_bwry", "full_quick", "bg22"): "BG22 config cap (M3 Pro Silabs + 2.9in is 8 B over with it)",
}
MERGE_REFRESH = frozenset({"0x0023", "0x001C", "0x001E", "0x001D", "0x0036", "0x0037", "0x0038",
                           "0x0034", "0x003A", "0x0040", "0x003B"})

FLOW_ORDER = ("full", "fast", "partial")
SCHEMA_MINOR = 7
GLASS_REPORTS = P.PANELS / "glass_reports.yaml"
REPORT_FIELDS = ("panel", "target_class", "framed_sha256", "modes", "board", "firmware", "date",
                 "reporter", "source")
DIFFS_BASE = ["D1", "D2", "D3", "D4", "D5"]

# A 4-gray bb_epaper enum is the same glass as a BW one driven another way, so it is a mode of the
# BW panel, not a panel: 4-gray key -> (BW key, {4-gray flow: mode name}). The 4-gray keys get no
# entry; a device configured with one is switched to the BW key by hand. 0x003C is dropped without
# a mode: its OTP 4-gray draws only K and W on GDEY075T7 glass, and 0x003B's 4-gray is the
# register-LUT one in refresh_modes.json (gen_refresh_modes.py).
GRAY_INTO = {
    "0x0008": ("0x0007", {"full": "gray4"}),
    "0x0015": ("0x0014", {"full": "gray4"}),
    "0x0016": ("0x0014", {}),
    "0x0018": ("0x0017", {"full": "gray4"}),
    "0x0028": ("0x0027", {"full": "gray4"}),
    "0x002F": ("0x002E", {"full": "gray4"}),
    "0x0031": ("0x0030", {"full": "gray4"}),
    "0x003C": ("0x003B", {}),
    "0x0043": ("0x001A", {"full": "gray4"}),
    "0x0044": ("0x0002", {"full": "gray4"}),
    "0x0046": ("0x0045", {"full": "gray4"}),
    "0x0048": ("0x0047", {"full": "gray4"}),
    "0x004C": ("0x004B", {"full": "gray4"}),
}
# The host maps gray level 0..3 (black..white) to panel codes 3, 1, 2, 0 (u8Colors_4gray) for
# every panel. A 4-gray enum with u8Colors_4gray_v2 (3, 2, 1, 0) takes its two planes the other
# way round, which swaps codes 1 and 2, so one host table serves every gray mode.
GRAY_LOOKUP_V2 = [3, 2, 1, 0]
# Ids no simple-config display uses (opendisplay.org simple-config-presets.json), BWR and BW, plus
# 0x0003, which the website described wrongly (Seeed's 2.13in mono is 0x0004): no drive data is
# shipped for them. A device configured with one is moved to `use` (or a preset) by hand. 0x0033
# (CrowPanel 5.79in) stays: it is in use (OpenDisplay/Firmware#191).
UNUSED_REMOVED = ("0x000C", "0x000F", "0x0010", "0x0019", "0x0021", "0x0024", "0x0025", "0x0026",
                  "0x0029", "0x002D",
                  "0x0001", "0x0006", "0x0007", "0x0009", "0x000A", "0x000B", "0x000D", "0x0011",
                  "0x0012", "0x0013", "0x0014", "0x001B", "0x0020", "0x002A", "0x002C", "0x002E",
                  "0x0030", "0x0032", "0x003E", "0x003F", "0x0047", "0x0049", "0x004B")
REPLACED = {"0x0003": "0x0004"}
# 2.x refreshed these with register 0x18 at its reset value, an outside temperature sensor (D11).
OWN_SENSOR = {"EP42B_400x300", "EP213B_122x250", "EP293_128x296", "EP154_200x200", "EP579_792x272"}
# 4-gray enums whose plane order on glass is the opposite of what their bb_epaper lookup implies
# (the mid-grays come out swapped), with the checklist section or glass report that shows it.
GRAY_SWAP_ON_GLASS = {"EP42B_400x300_4GRAY": 'HARDWARE_VERIFICATION_CHECKLIST.md § 4.2" BW (0x0002)',
                      "EP29_128x296_4GRAY": 'HARDWARE_VERIFICATION_CHECKLIST.md § 2.9" flex BW (0x0017)',
                      "EP154_200x200_4GRAY": 'HARDWARE_VERIFICATION_CHECKLIST.md § 1.54" BW (0x001A)',
                      "EP397_800x480_4GRAY": "glass_reports.yaml, 0x0045"}
# 2.x drew a partial with a table of its own here, which drives every pixel (D13).
BUILT_IN_PARTIAL = {"EP75_800x480_GEN2"}
# 2.x started a full picture on the last line of the window here (D10).
FIRST_LINE = {"EP397_800x480"}
# 2.x drew a full picture with the booster at its default setting here (D12).
BOOSTER = {"EP75_800x480_GEN2"}


def frame_all(pk: list[tuple[int, int, bytes]]) -> bytes:
    return b"".join(P.frame(n, pid, body) for n, pid, body in pk)


def packets_json(pk: list[tuple[int, int, bytes]]) -> list[dict]:
    return [{"id": pid, "number": n, "body_hex": body.hex()} for n, pid, body in pk]


def sizes(blob: bytes) -> tuple[int, dict]:
    n = len(blob)
    return n, {k: P.TYPICAL_BASE + n <= cap for k, cap in P.CAPS.items()}


def seq_stats(pk: list[tuple[int, int, bytes]]) -> list[dict]:
    """Per 0xAE: sequence bytes, steps, WINDOW/FILL use."""
    out = []
    for _, pid, b in pk:
        if pid != P.PKT_MODE:
            continue
        seq = P.mode_seq(b)[0]
        st = P.walk_seq(seq)
        out.append({"index": b[1], "seq_bytes": len(seq), "steps": P.count_steps(st),
                    "window": any(s[0] in ("window", "fill") for s in st)})
    return out


def fits_class(stat: dict, cls: str) -> bool:
    c = P.CLASSES[cls]
    return stat["seq_bytes"] <= c["seq_max"] and stat["steps"] <= c["max_steps"] and \
        (c["window"] or not stat["window"])


# ----------------------------------------------------------------------------- derive

# Derivation choices baked into derived_2x.json; kept here for the notes they add.
# 2.x Firmware keeps these panels powered and initialised from the full refresh into a partial
# (display_service.cpp panel_skips_reinit_on_partial_refresh), so bb_epaper's partial flow for
# them has no driver output control (0x01: MUX, interlaced gate scan) or booster setup. 3.0
# resets the panel before every update, so their partial starts with the full's init. Without
# it the EP426 partial lands its rows split around the window, with a grey band across the panel.
# Flows left out of a panel's modes by project decision, with the reason recorded in its notes.
DROP_FLOWS = {"EP293_128x296": {"fast": "fast dropped by project decision after glass test "
                                        "(HARDWARE_VERIFICATION_CHECKLIST.md § Seeed 2.9\" BW (0x0005))"},
              "EP213YR_122x250": {"fast": "fast dropped: it draws black as red and cannot clear red on "
                                          "glass (HARDWARE_VERIFICATION_CHECKLIST.md § Seeed 2.13\" BWRY "
                                          "(0x0034))"},
              "EP397YR_800x480": {"fast": "fast dropped: it leaves thin dark lines across rows on glass "
                                          "(HARDWARE_VERIFICATION_CHECKLIST.md § Seeed 3.97\" BWRY "
                                          "(0x0037))"},
              "EP426_800x480": {"fast": "fast dropped: it leaves the previous image on glass "
                                        "(HARDWARE_VERIFICATION_CHECKLIST.md § 4.26\" BW (0x0027))"}}
PARTIAL_REINIT = {"EP426_800x480", "EP397_800x480"}


def _steps(steps: list) -> list[tuple]:
    out = []
    for st in steps:
        st = [bytes.fromhex(x["hex"]) if isinstance(x, dict) else
              tuple(tuple(kv) for kv in x) if st[0] == "window" and isinstance(x, list) else
              bytes(x) if st[0] == "subst" and isinstance(x, list) else x for x in st]
        out.append(tuple(st))
    return out


def frozen(name: str, cls: str) -> tuple[dict, dict]:
    """-> (derived od_epd data, equivalence verdict) of a panel enum for a target class."""
    v = DERIVED["views"][name][cls]
    return thaw(v["derived"]), v["equivalence"]


def thaw(d: dict) -> dict:
    d = json.loads(json.dumps(d))
    d["slots"] = [bytes.fromhex(x["hex"]) for x in d["slots"]]
    d["sleep_steps"] = _steps(d["sleep_steps"])
    for m in d["modes"]:
        m["steps"] = _steps(m["steps"])
    return d


# BWRY code order seen on glass where bb_epaper's pColorLookup draws yellow and red swapped.
CODE_MAP_ON_GLASS = {"EP29YR_128x296": [0, 1, 2, 3]}
GLASS_SECTION = {"EP29YR_128x296": 'Seeed 2.9" BWRY (0x001D)'}


def code_map_of(p: dict) -> list[int]:
    if p["name"] in CODE_MAP_ON_GLASS:
        return list(CODE_MAP_ON_GLASS[p["name"]])
    if p["flags"] & 0x0008:
        return list(p["lookup"][:4])
    return [0, 1, 2, 3]


# BW panels: partials allowed between two full refreshes, as the 0xB1 tail's budget_limit with
# budget_cost 1 on the partial. Host information only; the device does not count.
BW_PARTIAL_BUDGET = 50
DRIVE_REV = 1


def panel_tail(key: int, budget: int) -> bytes:
    """0xB1 tail v1: lut_family 0 and busy_timeout_s 0, so the device reads nothing new from it."""
    return struct.pack("<BHHBBBB", 1, key, DRIVE_REV, 0, budget, 0, 0)


def encode_derived(p: dict, d: dict) -> list[tuple[int, int, bytes]]:
    bp = P.busy_policy(p)
    sleep = P.encode_steps(d["sleep_steps"]) if not d["sleep_blocked"] else b""
    budget = p.get("budget_key") is not None and any(m["flow"] == "partial" for m in d["modes"])
    pk = [(0, P.PKT_PANEL, P.panel_body(busy_usable=bp["usable"], idle=bp["idle"],
                                         timeout=bp["timeout"], fixed=0, code_map=code_map_of(p),
                                         mode_count=len(d["modes"]), sleep=sleep,
                                         lut_supported=False)
           + (panel_tail(p["budget_key"], BW_PARTIAL_BUDGET) if budget else b""))]
    for i, m in enumerate(d["modes"]):
        if "source" in m:
            # Gray modes are experimental: the device runs mode 0 outside the custom window.
            tmin, tmax = P.custom_window(0, 0)
            pk.append((i, P.PKT_MODE, P.mode_body(i, m["flow"], P.encode_steps(m["steps"]), passes=1,
                                                  scheme=m["scheme"], slots=[m["slot"]], tmin=tmin,
                                                  tmax=tmax, policy=P.POLICY_SUBSTITUTE)
                       + P.mode_tail(P.MODE_EXPERIMENTAL, 0)))
            continue
        pk.append((i, P.PKT_MODE, P.mode_body(i, m["flow"], P.encode_steps(m["steps"]),
                                              passes=1, scheme=m["scheme"], slots=[m["slot"]])
                   + (P.mode_tail(0, 1) if budget and m["flow"] == "partial" else b"")))
    for s, data in enumerate(d["slots"]):
        pk.append((s, P.PKT_LUT, P.lut_body(s, data)))
    return pk


def gray_source_packets(bw_enum: str, gray_enum: str) -> list[tuple[int, bytes]]:
    """(packet id, body) of a BW enum's derived drive data with the gray enum's full flow as
    gray4 (bb_epaper plane order), for builders that need a gray flow of a panel with no entry."""
    p = panel(bw_enum)
    d = thaw(DERIVED["gray_sources"][f"{bw_enum}+{gray_enum}"])
    return [(pid, body) for _, pid, body in encode_derived(p, d)]


def panel(name: str) -> dict:
    return {"name": name, **DERIVED["panels"][name]}


def class_view(p: dict, cls: str, glass_pk=None, glass_modes=None) -> dict:
    """Drive data for one target class. glass_pk: the panels.yaml packets (not re-derived)."""
    W, H = p["width"], p["height"]
    # Derived views come frozen per class (gray modes already dropped where the cap needed it).
    if glass_pk is None:
        d, eq = frozen(p["name"], cls)
    v: dict = {"limits": {k: P.CLASSES[cls][k] for k in ("seq_max", "max_steps", "window")}}
    if glass_pk is not None:
        pk = glass_pk
        modes = glass_modes
        runs_ok = all(P.replay(frame_all(pk), str(m["index"]), cls, [W, H])[0] == 0 for m in modes) and \
            P.replay(frame_all(pk), "sleep", cls, [W, H])[0] == 0
        ok = "untested" if p.get("yaml_untested") else "glass"
        v.update({"status": ok if runs_ok else "blocked", "verified": ok if runs_ok else "untested",
                  "blocked_on": [] if runs_ok else ["REPLAY_REFUSED"], "blocked_detail": {},
                  "modes_blocked": [], "requires_escapes": [], "notes": []})
    else:
        pk = encode_derived(p, d)
        blob = frame_all(pk)
        modes = [{"index": i, "name": m["flow"], "refresh": m["flow"], "passes": 1,
                  "color_scheme": m["scheme"], "planes": m["planes"], "window": m["window"],
                  **({"source": m["source"], "experimental": True} if "source" in m else {}),
                  **({"init_from_full": True} if m.get("init_from_full") else {})}
                 for i, m in enumerate(d["modes"])]
        blocked = sorted(set(P.pixel_blockers(p) + d["detail"].get("full", []) +
                             d["detail"].get("sleep", []) + d["detail"].get("lut_slots", [])))
        if not d["modes"] or d["modes"][0]["flow"] != "full":
            blocked = sorted(set(blocked + (["NO_FULL_FLOW"] if "full" not in d["detail"] else [])))
        if blocked:
            status = "blocked"
        elif eq["all_equal"]:
            status = "equivalent"
        else:
            status = "differs"
        v.update({"status": status,
                  "verified": "equivalent" if status == "equivalent" else "untested",
                  "blocked_on": blocked, "blocked_detail": d["detail"],
                  "modes_blocked": d["modes_blocked"], "requires_escapes": d["requires"],
                  "equivalence": eq, "notes": d["notes"]})
        if blocked:
            pk, modes = [], []
    blob = frame_all(pk)
    stats = {s["index"]: s for s in seq_stats(pk)}
    for m in modes:
        s = stats.get(m["index"])
        if s:
            m.update({"seq_bytes": s["seq_bytes"], "steps": s["steps"],
                      "fits": {k: fits_class(s, k) for k in P.CLASSES}})
    n, fits = sizes(blob)
    v.update({"modes": modes, "packets": packets_json(pk), "framed_hex": blob.hex(), "drive_bytes": n,
              "fits_config": P.TYPICAL_BASE + n <= P.CLASSES[cls]["config"], "fits": fits})
    return v


# ----------------------------------------------------------------------------- glass

def glass_packets(entry: dict, website: list | None) -> list[tuple[int, int, bytes]]:
    try:
        waves = {w: (P.PANELS / "waves" / f"{w}.bin").read_bytes() for w in ("wave_colour", "wave_edit")}
        pal = json.loads((P.PANELS / "palettes" / "palette16_photo_ODBEEBA6.json").read_text())
        return P.yaml_panel_packets(entry, waves, pal)
    except P.UnsupportedYamlSyntax:
        raise
    except Exception:
        if website is None:
            raise
        return [(x["number"], x["id"], bytes.fromhex(x["body_hex"])) for x in website]


def load_yaml_doc() -> dict | None:
    try:
        import yaml
    except ImportError:
        return None
    return yaml.safe_load((P.PANELS / "panels.yaml").read_text())


def load_yaml() -> dict[int, dict]:
    doc = load_yaml_doc()
    return {int(str(e["id"]), 0): e for e in doc["panels"]} if doc else {}


def native_controllers(prev: dict | None) -> dict:
    """panels.yaml native_controllers -> one 0xB3 per legacy panel_ic_type, then its native modes."""
    doc = load_yaml_doc()
    if doc is None:
        return (prev or {}).get("native_controllers", {})
    out = {}
    for ent in doc.get("native_controllers") or []:
        num = int(str(ent["id"]), 0)
        body = P.controller_body(ent)
        pk = [(0, P.PKT_CONTROLLER, body)] + P.native_mode_packets(ent)
        out["0x%04X" % num] = {
            "panel_ic_type": num, "name": ent["name"], "board": ent["board"],
            "controller_class": ent["class"],
            "packets": [{"id": pid, "number": n, "body_hex": b.hex()} for n, pid, b in pk],
            "framed_hex": b"".join(P.frame(n, pid, b) for n, pid, b in pk).hex(),
            "display_pins": ent.get("display_pins") or {},
        }
    return out


# ----------------------------------------------------------------------------- main

# panels.yaml colour.scheme -> DisplayConfig color_scheme
YAML_SCHEMES = {"MONO": 0, "BWR": 1, "BWY": 2, "BWRY": 3, "BWGBRY": 4, "GRAY4": 5}

TOP_FROM_CLASS = ("status", "verified", "blocked_on", "blocked_detail", "modes", "modes_blocked",
                  "requires_escapes", "packets", "framed_hex", "drive_bytes", "fits", "equivalence",
                  "glass_reports")


def load_glass_reports() -> list[dict]:
    """panels/glass_reports.yaml: on-glass sightings of generated drive data."""
    import yaml
    doc = yaml.safe_load(GLASS_REPORTS.read_text()) or {}
    reports = doc.get("reports") or []
    for i, r in enumerate(reports):
        missing = [f for f in REPORT_FIELDS if f not in r]
        if missing:
            raise SystemExit(f"glass_reports.yaml report {i}: missing {', '.join(missing)}")
        r["date"] = str(r["date"])
        r["firmware"] = str(r["firmware"])
        if r["target_class"] not in P.CLASSES:
            raise SystemExit(f"glass_reports.yaml report {i}: unknown target_class {r['target_class']!r}")
        if not isinstance(r["modes"], list) or not r["modes"]:
            raise SystemExit(f"glass_reports.yaml report {i}: modes must be a non-empty list of mode names")
        if len(str(r["framed_sha256"])) != 64:
            raise SystemExit(f"glass_reports.yaml report {i}: framed_sha256 must be 64 hex digits")
    return reports


def apply_glass_reports(key: str, views: dict[str, dict], reports: list[dict]) -> list[dict]:
    """Mark the modes a matching report saw on glass. A report matches only while the class's
    framed bytes hash to its framed_sha256, so regenerated data is never inherited. Where the
    experimental modes were merged in, a report on the stock bytes still matches for the stock
    modes it names (their sequences are unchanged) and is marked `on_stock_bytes`.
    Every view's modes gain `verified`; a view gains `glass_reports` (possibly empty), and its
    `verified` becomes glass once mode 0 has been seen. Returns the reports that no longer match."""
    stale = []
    for cls, v in views.items():
        base = "glass" if v["status"] == "glass" else ("equivalent" if v["status"] == "equivalent"
                                                       else "untested")
        sha = hashlib.sha256(bytes.fromhex(v["framed_hex"])).hexdigest()
        mine = [r for r in reports if r["panel"] == key and r["target_class"] == cls]
        names = {m["name"] for m in v["modes"]}
        exp = v.get("experimental") or {}
        stock_sha = exp.get("base_framed_sha256") if exp.get("merged") else None
        stock_names = {m["name"] for m in v["modes"] if not m.get("experimental_note")}
        applied = []
        for r in mine:
            unknown = sorted(set(r["modes"]) - names)
            if unknown:
                raise SystemExit(f"glass_reports.yaml: {key} {cls} has no mode {', '.join(unknown)}")
            on_stock = r["framed_sha256"] == stock_sha and set(r["modes"]) <= stock_names
            if r["framed_sha256"] != sha and not on_stock:
                stale.append(r)
                continue
            applied.append({f: r[f] for f in REPORT_FIELDS if f not in ("panel", "target_class")}
                           | ({"note": r["note"]} if r.get("note") else {})
                           | ({"on_stock_bytes": True} if on_stock else {}))
        seen = {n for r in applied for n in r["modes"]}
        for m in v["modes"]:
            own = "untested" if m.get("experimental_note") else base
            m["verified"] = "glass" if m["name"] in seen or own == "glass" else own
        v["glass_reports"] = applied
        if v["modes"] and v["modes"][0]["verified"] == "glass":
            v["verified"] = "glass"
    return stale


def compressed_packets(pk: list[tuple[int, int, bytes]]) -> bool:
    """True when any 0xAE sequence or 0xAF table is deflated (BG22 has no inflate for them)."""
    return any((pid == P.PKT_MODE and struct.unpack_from("<H", b, 35)[0] & P.SEQ_COMPRESSED) or
               (pid == P.PKT_LUT and b[1] & 0x80) for _, pid, b in pk)


def merge_refresh(views: dict[str, dict], rp: dict, base_pk: list[dict], W: int, H: int) -> None:
    """Merge one gen_refresh_modes.py set into every class view it suits, in place.
    A class keeps its stock data when it was not built from the same packets, cannot inflate
    the set, would pass its config cap, or refuses a mode or the sleep in replay. The view's
    `experimental` says which, and keeps the stock hash older glass reports were taken on.
    Left out: a mode whose table the host builds per update (its slot has no 0xAF; INLINE_LUT),
    since no host sends one yet and every host would be refused on it, and REFRESH_LEFT_OUT."""
    have = {x["slot"] for x in rp["luts"]}
    for cls, v in views.items():
        left_out = {m["mode_index"]: (m["name"], "host-built table every update (INLINE_LUT)")
                    for m in rp["modes"]
                    if any(s not in have for s in ([] if m["lut_slot"] is None else
                                                   m["lut_slot"] if isinstance(m["lut_slot"], list)
                                                   else [m["lut_slot"]]))}
        left_out |= {m["mode_index"]: (m["name"], why)
                     for m in rp["modes"] for c in (None, cls)
                     for why in [REFRESH_LEFT_OUT.get((rp["name"], m["name"], c))] if why}
        # Slots any kept 0xAE names (lut_slot[0..passes), 0xFF = none).
        used = {s for x in rp["packets"] if x["id"] == P.PKT_MODE
                for b in [bytes.fromhex(x["body_hex"])] if b[1] not in left_out
                for s in b[19:19 + b[15]] if s != 0xFF}
        src = [x for x in rp["packets"]
               if not (x["id"] == P.PKT_MODE and bytes.fromhex(x["body_hex"])[1] in left_out)
               and not (x["id"] == P.PKT_LUT and bytes.fromhex(x["body_hex"])[1] & 0x0F not in used)
               and not (x["id"] == P.PKT_CAL and bytes.fromhex(x["body_hex"])[1] in left_out)]
        # Published order: 0xB1, then every 0xAE, 0xAF and 0xB0, each in mode / slot order.
        order = [P.PKT_PANEL, P.PKT_MODE, P.PKT_LUT, P.PKT_CAL]
        src = sorted(src, key=lambda x: order.index(x["id"]))
        pk = [(i + 1, x["id"], bytes.fromhex(x["body_hex"])) for i, x in enumerate(src)]
        blob = frame_all(pk)
        exp = {m["mode_index"]: m for m in rp["modes"] if m["mode_index"] not in left_out}
        info = {"source": "panels/generated/refresh_modes.json", "set": rp["name"],
                "base_framed_sha256": hashlib.sha256(bytes.fromhex(v["framed_hex"])).hexdigest(),
                "base_drive_bytes": v["drive_bytes"], "modes": [m["name"] for m in exp.values()],
                **({"left_out": dict(left_out.values())} if left_out else {})}
        why = None
        if v["status"] == "blocked" or not v["packets"]:
            why = "stock data blocked for this class"
        elif [(x["id"], x["body_hex"]) for x in v["packets"]] != \
                [(x["id"], x["body_hex"]) for x in base_pk]:
            why = "this class's stock data differs from the set's base"
        elif not P.CLASSES[cls]["inflate"] and compressed_packets(pk):
            why = "deflated sequences or tables: this class has no inflate for them"
        elif P.TYPICAL_BASE + len(blob) > P.CLASSES[cls]["config"]:
            why = f"{P.TYPICAL_BASE} + {len(blob)} B passes the {P.CLASSES[cls]['config']} B config cap"
        else:
            bad = [str(i) for i in sorted({m["index"] for m in v["modes"]} | set(exp))
                   if P.replay(blob, str(i), cls, [W, H])[0] != 0]
            if P.replay(blob, "sleep", cls, [W, H])[0] != 0:
                bad.append("sleep")
            if bad:
                why = "replay refuses " + ", ".join(bad)
        if why:
            v["experimental"] = {**info, "merged": False, "why": why}
            continue
        stats = {s["index"]: s for s in seq_stats(pk)}
        modes = [dict(m) for m in v["modes"]]
        for i, m in sorted(exp.items()):
            modes.append({"index": i, "name": m["name"], "refresh": m["name"], "passes": m["passes"],
                          **({"color_scheme": m["color_scheme"]} if "color_scheme" in m else {}),
                          "experimental": True, "experimental_note": m["experimental_note"],
                          "temp_window_c": m["temp_window_c"], "temp_policy": m["temp_policy"],
                          "budget_cost": m["budget_cost"], "hold_mask": m["hold_mask"],
                          "held_k_code": m["held_k_code"]})
        for m in modes:
            s = stats.get(m["index"])
            if s:
                m.update({"seq_bytes": s["seq_bytes"], "steps": s["steps"],
                          "fits": {k: fits_class(s, k) for k in P.CLASSES}})
                if m.get("experimental_note"):
                    m["window"] = s["window"]
        n, fits = sizes(blob)
        v.update({"modes": modes, "packets": packets_json(pk), "framed_hex": blob.hex(),
                  "drive_bytes": n, "fits_config": P.TYPICAL_BASE + n <= P.CLASSES[cls]["config"],
                  "fits": fits, "experimental": {**info, "merged": True}})


def build(prev: dict | None) -> tuple[dict, str, str, str]:
    ids = json.loads((P.PANELS / "panel_ids.json").read_text())["ids"]
    for cls in P.CLASSES:
        P.build_replay(cls)
    yml = load_yaml()
    reports = load_glass_reports()
    known = set(ids)
    for r in reports:
        if r["panel"] not in known or ids[r["panel"]]["alias_of"]:
            raise SystemExit(f"glass_reports.yaml: {r['panel']} is not a panel key (or is an alias)")
    stale_reports: list[dict] = []
    prev_entries = (prev or {}).get("panels", {})
    import gen_refresh_modes as R
    refresh: dict[str, dict] = {}

    gray_notes: dict[str, list[str]] = {}
    for gkey, (bw, flows) in GRAY_INTO.items():
        g = panel(ids[gkey]["bb_epaper_enum"])
        swap = list(g["lookup"][:4]) == GRAY_LOOKUP_V2
        glass = ids[gkey]["bb_epaper_enum"] in GRAY_SWAP_ON_GLASS
        swap ^= glass
        if flows:
            gray_notes.setdefault(bw, []).append(
                f"{', '.join(flows.values())}: the {', '.join(flows)} flow of {ids[gkey]['bb_epaper_enum']} "
                f"(formerly {gkey})" + (", image planes swapped (u8Colors_4gray_v2)" if swap and not glass else "")
                + (", image planes swapped against bb_epaper's lookup: its mid-grays are swapped on glass "
                   f"({GRAY_SWAP_ON_GLASS[ids[gkey]['bb_epaper_enum']]})" if glass else ""))

    out: dict[str, dict] = {}
    for key, idinfo in ids.items():
        if key in GRAY_INTO or key in UNUSED_REMOVED or key in REPLACED:
            continue
        num = idinfo["panel_ic_type"]
        enum = idinfo["bb_epaper_enum"]
        p = panel(enum) if enum in DERIVED["panels"] else None
        if p is None and num in yml:
            # A panels.yaml entry with no bb_epaper capture: the YAML is the only source.
            ent = yml[num]
            p = {"width": int(ent["geometry"]["width"]), "height": int(ent["geometry"]["height"]),
                 "chip": str(ent.get("controller", "")), "flags": 0, "flows": {}, "yaml_only": True}
        legacy_scheme = idinfo["preset_color_scheme"]
        e: dict = {"panel_ic_type": num, "name": enum, "aliases": [], "notes": [], "differences": []}
        if idinfo["alias_of"]:
            e["alias_of"] = idinfo["alias_of"]
        if p is None:
            e.update({"status": "not_attempted", "verified": "untested", "blocked_on": ["NO_BBEP_ENUM"],
                      "packets": [], "legacy": {"panel_ic_type": num, "color_scheme": legacy_scheme}})
            out[key] = e
            continue
        native = P.native_scheme(p) if not p.get("yaml_only") else \
            YAML_SCHEMES[str(yml[num]["colour"]["scheme"])]
        layout = dict(yml[num].get("frame_layout") or {}) if num in yml else P.frame_layout_fields(p)
        if layout:
            e["frame_layout"] = layout
        if enum in DROP_FLOWS:
            p["drop_flows"] = set(DROP_FLOWS[enum])
            e["notes"] += list(DROP_FLOWS[enum].values())
        if enum in PARTIAL_REINIT:
            p["partial_reinit"] = True
            e["notes"].append("partial starts with the full's init: 2.x kept this panel initialised from "
                              "the full into a partial, 3.0 resets it before every update")
        if enum in P.POST_SLEEP_BLEED:
            p["bleed_ms"] = P.POST_SLEEP_BLEED[enum]
            e["notes"].append(f"sleep sequence ends with a {p['bleed_ms']} ms DELAY so the rail does not "
                              "drop before the boost caps and VCOM have bled (upstream Firmware d28582c)")
        e.update({"width": p["width"], "height": p["height"], "controller": p["chip"],
                  "bbep_flags": P.flag_names(p["flags"])})
        e["notes"] += gray_notes.get(key, [])
        if legacy_scheme is None and p.get("yaml_only"):
            legacy_scheme = native
            e["notes"].append("no 2.x driver; driven from panels.yaml only")
        elif legacy_scheme is None:
            # 2.x drove SPLIT_BUFFER panels as BWGBRY_SPLIT (8); 3.0 writes 4 + frame_split.
            legacy_scheme = 8 if p["flags"] & 0x0400 else native
            e["notes"].append("no website preset; legacy color_scheme is the bb_epaper 2.x scheme")
        elif legacy_scheme != native:
            e["notes"].append(f"website preset color_scheme {legacy_scheme} != bb_epaper native {native}; "
                              "legacy value kept for old clients")
        e["legacy"] = {"panel_ic_type": num, "color_scheme": legacy_scheme,
                       "pixel_width": idinfo["preset_pixel_width"],
                       "pixel_height": idinfo["preset_pixel_height"],
                       "presets": idinfo["presets"]}
        e["color_scheme"] = native
        if p["flags"] & (0x2000 | 0x0200):
            e["notes"].append("bb_epaper expands pixels for this panel in its own write path; the 2.x "
                              "direct path streams the host bytes raw, so the host must send the "
                              "controller format")
        if enum.startswith("EP397_"):
            e["notes"].append("2.x Firmware detects SSD1677 vs SSD2677 at runtime (reg 0x70) and repacks "
                              "to 2bpp for SSD2677; config-driven drive needs READBACK and PIXEL_XFORM")

        glass = num in yml
        if glass:
            ent = yml[num]
            p["yaml_untested"] = ent.get("status") == "untested"
            pe = prev_entries.get(key) or {}
            # Merged packets are not the YAML's: never fall back to them.
            web = None if (pe.get("targets") or {}).get("default", {}).get("experimental", {}).get("merged") \
                else pe.get("packets")
            pk = glass_packets(ent, web if web else None)
            gmodes = [{"index": i, "name": m["name"], "refresh": m["name"] if m["name"] in ("fast", "partial") else "full",
                       "passes": m.get("passes", 1),
                       "color_scheme": int(m.get("color_scheme", 0xFF)),
                       **({"experimental": True} if m["name"] in P.EXPERIMENTAL_YAML_MODES else {})}
                      for i, m in enumerate(ent.get("modes") or [])]
            e["name"] = str(ent.get("name", enum))
            e["color_scheme"] = int((ent.get("modes") or [{}])[0].get("color_scheme", native))
            e["notes"].append("hand-written panels.yaml sequences, not on glass yet" if p["yaml_untested"]
                              else "hand-written panels.yaml sequences, kept byte-identical to the website "
                              "presets; not derived from bb_epaper")
            for m in ent.get("modes") or []:
                src = m.get("palette")
                if isinstance(src, dict):
                    e["notes"].append(f"0xB0 for {m['name']}: i1Pro stock colours of {src['unit']} "
                                      f"({src['fleet']}), a type default; measured bit 0")
                elif src:
                    e["notes"].append(f"0xB0 for {m['name']}: {src}, i1Pro on "
                                      f"{P.load_palette(src)['device']}, a type default; measured bit 0")
                elif m.get("passes", 1) > 1:
                    e["notes"].append(f"DOUBT: 0xB0 for {m['name']} is the 2.9in (ODBEEBA6) photo palette, "
                                      "not measured on this panel")
            e["notes"].append("DOUBT: 0xB1 code_map is carried but od_epd_cfg never applies it")
            views = {cls: class_view(p, cls, pk, json.loads(json.dumps(gmodes))) for cls in P.CLASSES}
            for v in views.values():
                v["equivalence"] = None
        else:
            if native == 0:
                p["budget_key"] = int(key, 16)
            views = {cls: class_view(p, cls) for cls in P.CLASSES}
            if native == 0 and any(m["name"] == "partial" for v in views.values() for m in v.get("modes", [])):
                e["notes"].append(f"at most {BW_PARTIAL_BUDGET} partials between full refreshes "
                                  "(0xB1 budget_limit, host-enforced)")
            if enum in CODE_MAP_ON_GLASS:
                e["notes"].append(f"code_map {code_map_of(p)} from glass: bb_epaper's pColorLookup "
                                  "draws yellow and red swapped (HARDWARE_VERIFICATION_CHECKLIST.md "
                                  f"§ {GLASS_SECTION[enum]})")
            elif p["flags"] & 0x0008:
                e["notes"].append(f"DOUBT: code_map {code_map_of(p)} is bb_epaper's pColorLookup; for EP42YR "
                                  "and EP75YR that lookup is the identity while the glass panels.yaml "
                                  "entries use [0,1,3,2], so the BWRY code order of this panel is unproven")
        if key in R.BUILDERS:
            d = views["default"]
            R.BASE[key] = {"packets": d["packets"], "width": p["width"], "height": p["height"],
                           "color_scheme": e["color_scheme"], "frame_layout": e.get("frame_layout")}
            refresh[key] = R.BUILDERS[key]()
            if key in MERGE_REFRESH:
                merge_refresh(views, refresh[key], d["packets"], p["width"], p["height"])
        stale_reports += apply_glass_reports(key, views, reports)
        top = views["default"]
        for k in TOP_FROM_CLASS:
            e[k] = top[k]
        for k in ("notes",):
            e[k] = e[k] + top[k]
        e["targets"] = {cls: {k: v for k, v in views[cls].items() if k != "equivalence" or cls != "default"}
                        for cls in P.CLASSES}
        e["fits_target"] = {cls: bool(top["packets"]) and top["status"] != "blocked" and
                            views[cls]["packets"] == top["packets"] and
                            all(m.get("fits", {}).get(cls, False) for m in top["modes"]) and
                            P.TYPICAL_BASE + top["drive_bytes"] <= P.CLASSES[cls]["config"]
                            for cls in P.CLASSES}
        diffs = list(DIFFS_BASE)
        if p["flags"] & 0x0400:
            diffs += ["D6", "D7", "D9"]
        if enum in BOOSTER:
            diffs.append("D12")
        if any(m.get("window") for m in top["modes"]):
            diffs.append("D8")
        if enum in BUILT_IN_PARTIAL:
            diffs.append("D13")
        if enum in FIRST_LINE:
            diffs.append("D10")
        if enum in OWN_SENSOR:
            diffs.append("D11")
        e["differences"] = sorted(set(diffs))
        out[key] = e

    for key, e in out.items():
        if e.get("alias_of"):
            tgt = out[e["alias_of"]]
            tgt["aliases"].append(key)
            keep = {"panel_ic_type": e["panel_ic_type"], "alias_of": e["alias_of"], "legacy": e["legacy"]}
            e.clear()
            e.update(json.loads(json.dumps(tgt)))
            e.update(keep)
            e["aliases"] = []
            e["notes"] = e["notes"] + [f"alias of {keep['alias_of']}: same bb_epaper panel, same drive data"]

    bg22_out = {}
    for k, e in out.items():
        b = (e.get("targets") or {}).get("bg22")
        if b and b["status"] == "blocked":
            need = [m.get("fits_with") for m in b["modes_blocked"] if m["name"] == "full"]
            bg22_out[k] = {"name": e["name"], "blocked_on": b["blocked_on"],
                           "full_needs": need[0] if need and need[0] else None,
                           "single_init_alternative": False}

    presets = {
        "schema": "opendisplay.drive_presets", "schema_version": 1, "schema_minor": SCHEMA_MINOR,
        "sources": {"bb_epaper": DERIVED["bb_epaper"],
                    "panel_ids": json.loads((P.PANELS / "panel_ids.json").read_text())["sources"],
                    "panels_yaml_sha256": P.sha256(P.PANELS / "panels.yaml")},
        "caps": {**P.CAPS, "typical_base_config_bytes": P.TYPICAL_BASE,
                 "seq_max": P.CLASSES["default"]["seq_max"], "max_steps": P.CLASSES["default"]["max_steps"],
                 "sleep_max": P.SLEEP_MAX, "lut_max": P.LUT_MAX},
        "target_classes": P.CLASSES,
        "bg22_unavailable": bg22_out,
        "names": {e["name"]: k for k, e in out.items() if not e.get("alias_of")},
        "panels": out,
        # Keys with no drive data any more: a device configured with one is moved to `use` by hand.
        "removed": {**{k: ({"name": ids[k]["bb_epaper_enum"], "use": bw, "modes": sorted(fl.values())}
                           if bw in out else {"name": ids[k]["bb_epaper_enum"], "use": None, "modes": []})
                       for k, (bw, fl) in GRAY_INTO.items()},
                    **{k: {"name": ids[k]["bb_epaper_enum"], "use": None, "modes": []}
                       for k in UNUSED_REMOVED},
                    **{k: {"name": ids[k]["bb_epaper_enum"], "use": v, "modes": []}
                       for k, v in REPLACED.items()}},
        "native_controllers": native_controllers(prev),
    }
    missing = sorted(set(R.BUILDERS) - set(refresh))
    if missing:
        raise SystemExit(f"refresh modes: no stock entry built for {', '.join(missing)}")
    rm_json, rm_inc = R.render(refresh)
    return presets, coverage_md(out, bg22_out, stale_reports), rm_json, rm_inc


def _why(e: dict, v: dict) -> str:
    if v["status"] == "differs":
        bad = [m for m, x in v["equivalence"]["modes"].items() if not (x["rc"] == 0 and x["equal"])]
        s = v["equivalence"]["sleep"]
        if s and not (s["rc"] == 0 and s["equal"]):
            bad.append("sleep")
        return "stream differs in " + ", ".join(bad)
    return ", ".join(v.get("blocked_on") or [])


def coverage_md(out: dict, bg22_out: dict, stale_reports: list[dict]) -> str:
    lines = ["# Drive-data coverage", "",
             "Generated by `panels/tools/gen_all.py`; do not edit. `default` = od_epd defaults "
             f"({P.CLASSES['default']['max_steps']} steps, WINDOW/FILL; ESP32, Nordic); `bg22` = "
             f"{P.CLASSES['bg22']['max_steps']} steps, no WINDOW/FILL. Sequences are streamed from the "
             f"stored record, so neither class has a sequence-length cap; a sequence over "
             f"{P.CLASSES['default']['seq_max']} B has register payloads packed into a LUT slot.", "",
             "| id | name | ctrl | legacy scheme | default | default modes | bytes | bg22 | bg22 modes | bytes | escapes | why / notes |",
             "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    counts: dict[str, dict[str, int]] = {c: {} for c in P.CLASSES}
    for k, e in out.items():
        t = e.get("targets") or {}
        cells = []
        for cls in P.CLASSES:
            v = t.get(cls) or {"status": e["status"], "modes": [], "drive_bytes": 0}
            counts[cls][v["status"]] = counts[cls].get(v["status"], 0) + 1
            mb = ",".join(m["name"] for m in v.get("modes_blocked", []))
            modes = ",".join(m["name"] + ("+W" if m.get("window") else "") +
                             ("+G" if m.get("verified") == "glass" and v["status"] != "glass" else "")
                             for m in v["modes"])
            if mb:
                modes += f" (-{mb})"
            cells += [v["status"], modes, str(v.get("drive_bytes", 0))]
        why = "; ".join(x for x in [_why(e, t["default"]) if t else "",
                                    ("bg22: " + _why(e, t["bg22"])) if t and t["bg22"]["status"] == "blocked" else "",
                                    f"alias of {e['alias_of']}" if e.get("alias_of") else ""] if x)
        lines.append(f"| {k} | {e['name']} | {e.get('controller', '-')} | {e['legacy']['color_scheme']} | "
                     + " | ".join(cells[:3]) + " | " + " | ".join(cells[3:]) +
                     f" | {','.join(e.get('requires_escapes') or [])} | {why} |")
    lines += [""]
    for cls in P.CLASSES:
        lines.append(f"Totals {cls}: " + ", ".join(f"{s} {n}" for s, n in sorted(counts[cls].items())))
    lines += ["", "`+W`: the mode uses WINDOW/FILL (any partial rectangle). `+G`: these generated bytes "
              "were seen drawing correctly on glass (`panels/glass_reports.yaml`, mode `verified: glass`). "
              "`(-x)`: 2.x flow x not shipped for that class (see `modes_blocked`).", "",
              "## On-glass reports for generated entries", "",
              "| id | class | modes | board | firmware | date | reporter | source |",
              "|---|---|---|---|---|---|---|---|"]
    for k, e in out.items():
        if e.get("alias_of"):
            continue
        for cls, v in (e.get("targets") or {}).items():
            for r in v.get("glass_reports") or []:
                lines.append(f"| {k} | {cls} | {','.join(r['modes'])} | {r['board']} | {r['firmware']} | "
                             f"{r['date']} | {r['reporter']} | {r['source']} |")
    lines += ["", "Reports whose bytes changed since (not applied; a new sighting is needed):", ""]
    lines += [f"- {r['panel']} {r['target_class']} {','.join(r['modes'])}, {r['board']}, {r['date']}"
              for r in stale_reports] or ["- none"]
    lines += ["",
              "## Unavailable on BG22", "",
              "| id | name | blocked on | full mode needs |",
              "|---|---|---|---|"]
    for k, b in bg22_out.items():
        need = b["full_needs"]
        need_s = f"{need['seq_max']} B / {need['steps']} steps" if need else "-"
        lines.append(f"| {k} | {b['name']} | {','.join(b['blocked_on'])} | {need_s} |")
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    prev = json.loads(OUT_PRESETS.read_text()) if OUT_PRESETS.exists() else None
    presets, cov, rm_json, rm_inc = build(prev)
    import gen_refresh_modes as R
    targets = [(OUT_PRESETS, presets)]
    texts = [(OUT_COVERAGE, cov), (R.OUT_JSON, rm_json), (R.OUT_INC, rm_inc)]
    if a.check:
        stale = [str(path) for path, obj in targets
                 if not path.exists() or json.loads(path.read_text()) != json.loads(json.dumps(obj))]
        stale += [str(path) for path, txt in texts if not path.exists() or path.read_text() != txt]
        for s in stale:
            print(f"stale: {s}")
        return 1 if stale else 0
    for path, obj in targets:
        P.dump_json(obj, path)
    for path, txt in texts:
        path.write_text(txt)
    for line in cov.splitlines():
        if line.startswith("Totals"):
            print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
