"""Panel drive data: encoder, panel attributes of the derived entries, od_epd replay.

Stdlib only (PyYAML is needed only to re-encode panels.yaml). Wire layouts follow
shared/protocol/opendisplay_structs.h; the C replay harness static-asserts the same offsets.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import zlib
import subprocess
import tempfile
from pathlib import Path
from typing import Literal

PANELS = Path(__file__).resolve().parents[1]
REPO = PANELS.parent
HARNESS = REPO / "tests" / "panels" / "harness"
GENERATED = PANELS / "generated"
BUILD = Path(os.environ.get("OD_PANELS_BUILD", str(REPO / "build" / "panels")))

PKT_MODE, PKT_LUT, PKT_CAL, PKT_PANEL = 0xAE, 0xAF, 0xB0, 0xB1

# od_epd executor bounds (shared/core/od_epd.h). A sequence has no byte cap in the firmware: it
# is streamed from the stored record, bounded by the record length and the step cap.
MAX_STEPS = 128
SLEEP_MAX = 20   # OD_EPD_SLEEP_SEQ_MAX
# Panels whose board rail must not drop until the boost caps and VCOM have bled: a DELAY at the
# end of the sleep sequence (upstream Firmware d28582c: the 4.2in SSD16xx greys out over the
# following minutes with 50 ms). Keyed by bb_epaper panel name; both ids share the glass.
POST_SLEEP_BLEED = {"EP42B_400x300": 200, "EP42B_400x300_4GRAY": 200}
LUT_MAX = 535
MAX_LUT_SLOTS = 8

# config ceilings (whole blob) and the legacy-only config the fits check assumes:
# outer header 3 + crc 2 + 0x01 system 24 + 0x02 manufacturer 24 + 0x04 power 32
# + 0x20 display 48 + 0x21 led 24 + 0x23 sensor 32 + 0x25 binary_inputs 32
# + 0x27 security 66 + 0x2D findmy 130 (each body + 2-byte packet header)
CAPS = {"bg22": 3120, "esp32": 4096, "nordic": 4096}
# Per target class: "seq_max" is the generator's packing target (payloads above it move into a
# LUT slot; the firmware itself has no sequence-length cap), "max_steps" is OD_EPD_MAX_SEQ_STEPS
# (the same on every target), "window" says whether WINDOW/FILL are compiled in (BG22 builds
# without them, shared/profiles.cmake) and "config" is the config-size cap.
CLASSES = {
    # inflate: the class inflates deflated 0xAE sequences and 0xAF slots (a LUT cache; BG22 has none).
    "default": {"seq_max": 512, "max_steps": MAX_STEPS, "window": True, "config": 4096,
                "inflate": True, "targets": ["esp32", "nordic"]},
    "bg22": {"seq_max": 512, "max_steps": MAX_STEPS, "window": True, "config": 3120,
             "inflate": False, "targets": ["bg22"]},
}
TYPICAL_BASE = 3 + 2 + 24 + 24 + 32 + 48 + 24 + 32 + 32 + 66 + 130


FLAG_NAMES = {
    0x0001: "RED_SWAPPED", 0x0002: "BITBANG", 0x0004: "3COLOR", 0x0008: "4COLOR",
    0x0010: "4GRAY", 0x0020: "7COLOR", 0x0040: "16GRAY", 0x0080: "CS_EVERY_BYTE",
    0x0100: "PARTIAL2", 0x0200: "4BPP_DATA", 0x0400: "SPLIT_BUFFER",
    0x0800: "HAS_SECOND_PLANE", 0x1000: "NEEDS_EXTRA_INIT", 0x2000: "2BIT_BW",
}

# ----------------------------------------------------------------------------- encoding

def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(number: int, pid: int, body: bytes) -> bytes:
    return bytes([number & 0xFF, pid]) + struct.pack("<H", len(body)) + body


def mode_body(index: int, name: str, seq: bytes, *, passes: int = 1, scheme: int = 0xFF,
              slots: list[int] | None = None, vsn1: list[int] | None = None,
              tmin: int = 0, tmax: int = 0, policy: int = 0, instance: int = 0) -> bytes:
    if len(name) > 11:
        raise ValueError(f"mode name {name!r} longer than 11 characters")
    s = (list(slots or []) + [0xFF] * 8)[:8]
    v = (list(vsn1 or []) + [0] * 8)[:8]
    return (bytes([instance, index]) + name.encode().ljust(12, b"\0") + bytes([scheme, passes])
            + struct.pack("<bbB", tmin, tmax, policy) + bytes(s) + bytes(v)
            + struct.pack("<H", len(seq)) + seq)


# 0xAE seq_len bit 15 (structs 2.8): seq[] is raw DEFLATE, the low 15 bits its stored length.
# The device inflates into one buffer, OD_EPD_SEQ_INFLATE_MAX (1024) bytes.
SEQ_COMPRESSED = 0x8000
SEQ_INFLATE_MAX = 1024


def deflate_raw(data: bytes) -> bytes:
    c = zlib.compressobj(9, zlib.DEFLATED, -10, 9)
    return c.compress(data) + c.flush()


def compress_mode(body: bytes) -> bytes:
    """The 0xAE body with its sequence deflated, when that is smaller and fits the device's
    inflate buffer; else the body unchanged. The optional tail stays after the stored seq."""
    n = struct.unpack_from("<H", body, 35)[0]
    if n & SEQ_COMPRESSED:
        return body
    seq, tail = body[37:37 + n], body[37 + n:]
    z = deflate_raw(seq)
    if len(z) >= n or n > SEQ_INFLATE_MAX:
        return body
    assert zlib.decompress(z, -10) == seq
    return body[:35] + struct.pack("<H", len(z) | SEQ_COMPRESSED) + z + tail


def mode_seq(body: bytes) -> tuple[bytes, bytes]:
    """(sequence, tail) of a 0xAE body, inflating a compressed sequence."""
    v = struct.unpack_from("<H", body, 35)[0]
    n = v & 0x7FFF
    seq, tail = body[37:37 + n], body[37 + n:]
    return (zlib.decompress(seq, -10) if v & SEQ_COMPRESSED else seq), tail


# 0xAE tail v1 (docs/REFRESH_MODES.md). EXPERIMENTAL is host information; AREA and FAST
# (od_drive_rect.h) are read by the device: the mode takes a rectangle, and FAST draws against
# the prior frame (on a built-in controller, its record of the glass).
MODE_EXPERIMENTAL = 0x01
MODE_AREA = 0x02
MODE_FAST = 0x04
PARTIAL_FLAGS = {"area": MODE_AREA, "fast": MODE_FAST}
NO_SCRUB = 0xFF
# Stock-preset modes flagged experimental, by name -> budget_cost.
EXPERIMENTAL_YAML_MODES = {"colour16": 1}
# Experimental modes run only inside this window; outside it the device substitutes mode 0, the
# stock full (temp_policy 1). Mode 0 never carries a window: it is the fallback.
CUSTOM_WINDOW_C = (15, 30)
POLICY_SUBSTITUTE = 1


def custom_window(tmin: int, tmax: int, window: tuple[int, int] = CUSTOM_WINDOW_C) -> tuple[int, int]:
    """A mode's own band (0, 0 = none) clipped to ``window``."""
    if (tmin, tmax) == (0, 0):
        return window
    lo, hi = max(tmin, window[0]), min(tmax, window[1])
    if lo > hi:
        raise ValueError(f"band [{tmin}, {tmax}] lies outside the custom window {window}")
    return lo, hi


NO_HELD_K = 0xFF


def mode_tail(flags: int, cost: int, scrub_before: int = NO_SCRUB, hold_mask: int | None = None,
              held_k_code: int | None = None, rect_align: int | None = None) -> bytes:
    """[1][flags][budget_cost][scrub_before][hold_mask][held_k_code][rect_align]; trailing
    fields optional, a skipped one written as its "none"."""
    out = bytes([1, flags, cost, scrub_before])
    if hold_mask is not None or held_k_code is not None or rect_align is not None:
        out += bytes([hold_mask or 0])
    if held_k_code is not None or rect_align is not None:
        out += bytes([NO_HELD_K if held_k_code is None else held_k_code])
    if rect_align is not None:
        out += bytes([rect_align])
    return out


def lut_body(slot: int, data: bytes, instance: int = 0) -> bytes:
    return struct.pack("<BBH", instance, slot, crc16_ccitt(data)) + data


PANEL_FLAG_GRAY4_MAP = 0x04   # structs 2.15: code_map is the GRAY4 level -> code map


def panel_body(*, busy_usable: bool, idle: int, timeout: int, fixed: int, code_map: list[int],
               mode_count: int, sleep: bytes, lut_supported: bool, instance: int = 0,
               gray4_map: list[int] | None = None) -> bytes:
    """gray4_map (level 0 black .. 3 white -> panel code) replaces code_map and sets
    PANEL_FLAG_GRAY4_MAP; a GRAY4 panel needs it, since a device reads code_map as a GRAY4 map
    only with the flag set."""
    flags = (1 if busy_usable else 0) | (2 if lut_supported else 0)
    if gray4_map is not None:
        flags |= PANEL_FLAG_GRAY4_MAP
        code_map = gray4_map
    return (struct.pack("<BBBHH", instance, flags, idle, min(timeout, 0xFFFF), min(fixed, 0xFFFF))
            + bytes((list(code_map) + [0] * 4)[:4]) + bytes([mode_count, len(sleep)]) + sleep)


CAL_FLAG_MEASURED, CAL_FLAG_CODES_3BIT = 0x01, 0x02   # structs 2.4: 3-bit codes, pass p in bits [3p+2:3p]
CAL_FLAG_CODES_4BIT = 0x04                            # structs 2.10: 4-bit codes, pass p in bits [4p+3:4p]
CAL_FLAG_ABS_WHITE = 0x08                             # structs 2.13: paper white's absolute Lab after the entries


def cal_body(mode_index: int, entries: list[tuple[tuple[int, ...], tuple[float, float, float]]],
             measured: bool, instance: int = 0, code_bits: int = 2,
             abs_white: tuple[float, float, float] | None = None) -> bytes:
    """One 0xB0 body. `abs_white` is the paper white's absolute CIELAB D50 that the entries are
    relative to; it goes after the entries with CAL_FLAG_ABS_WHITE set."""
    if code_bits not in (2, 3, 4):
        raise ValueError(f"code_bits {code_bits}")
    flags = ((CAL_FLAG_MEASURED if measured else 0) | (CAL_FLAG_CODES_3BIT if code_bits == 3 else 0) |
             (CAL_FLAG_CODES_4BIT if code_bits == 4 else 0) | (CAL_FLAG_ABS_WHITE if abs_white else 0))
    out = bytearray([instance, mode_index, flags, len(entries)])
    mask = (1 << code_bits) - 1
    for codes, (L, a, b) in entries:
        if len(codes) * code_bits > 16 or any(c & ~mask for c in codes):
            raise ValueError(f"codes {codes} do not fit {code_bits}-bit fields")
        cw = 0
        for p, c in enumerate(codes):
            cw |= c << (code_bits * p)
        out += struct.pack("<Hhhh", cw, round(L * 100), round(a * 100), round(b * 100))
    if abs_white:
        out += struct.pack("<hhh", *(round(v * 100) for v in abs_white))
    return bytes(out)


ESC = {"end": 0x00, "busy": 0x01, "subst": 0x02, "image": 0x03, "lut": 0x04, "delay": 0x05,
       "pin": 0x06, "slice": 0x07, "cs": 0x08, "read_scratch": 0x09,
       "lutslice": 0x0B, "window": 0x0C, "fill": 0x0D, "pixel_xform": 0x0E, "temp_patch": 0x0F}
PINREF_RESET = 0x10
PIN_REFS = {*range(6), *range(0x10, 0x16)}
SCRATCH_LEN = 16
TEMP_PATCH_MAX = 16
WIN_LIT = 0x00   # WINDOW pair kind: literal byte (od_epd.h)


def encode_steps(steps: list[tuple]) -> bytes:
    """Step tuples -> od_epd sequence bytes (grammar: od_epd.h). END is appended."""
    out = bytearray()
    pixel_xform = False
    for i, st in enumerate(steps):
        k = st[0]
        if k == "cmd":
            data = bytes(st[2])
            if len(data) + 1 > 255:
                raise ValueError("step longer than 255 bytes")
            out += bytes([1 + len(data), st[1]]) + data
        elif k in ("busy", "image", "lut"):
            out += bytes([0, ESC[k]])
        elif k == "delay":
            out += bytes([0, ESC["delay"], st[1] & 0xFF, st[1] >> 8])
        elif k == "pin":
            out += bytes([0, ESC["pin"], st[1], st[2]])
        elif k == "read_scratch":
            _, pin, count = st
            if pin not in PIN_REFS or not 1 <= count <= SCRATCH_LEN:
                raise ValueError("READ_SCRATCH needs a pin reference and a byte count from 1 to 16")
            out += bytes([0, ESC[k], pin, count])
        elif k == "slice":
            out += bytes([0, ESC["slice"], st[1], st[2]])
        elif k == "cs":
            out += bytes([0, ESC["cs"], st[1]])
        elif k == "lutslice":
            out += bytes([0, ESC["lutslice"]]) + struct.pack("<HH", st[1], st[2])
        elif k == "window":            # ("window", ((kind, val), ...)), cmd literal first
            out += bytes([0, ESC["window"], len(st[1])]) + bytes(b for kv in st[1] for b in kv)
        elif k == "fill":              # ("fill", cmd, value, flags)
            out += bytes([0, ESC["fill"], st[1], st[2], st[3]])
        elif k == "pixel_xform":
            _, mapping = st
            if len(mapping) != 4 or any(not 0 <= v <= 3 for v in mapping):
                raise ValueError("PIXEL_XFORM needs four 2-bit map entries")
            if pixel_xform or not 1 <= sum(s[0] == "image" for s in steps[i + 1:]) <= 2:
                raise ValueError("a sequence may have one PIXEL_XFORM followed by one or two IMAGE steps")
            if any(s[0] == "slice" or (s[0] == "cs" and s[1] == 1) for s in steps):
                raise ValueError("PIXEL_XFORM cannot use IMAGE_SLICE or chip-select 1")
            pixel_xform = True
            out += bytes([0, ESC[k], *mapping])
        elif k == "temp_patch":
            _, cmd, pairs, unknown = st
            if not 1 <= len(pairs) <= TEMP_PATCH_MAX:
                raise ValueError("TEMP_PATCH needs 1 to 16 temperature/value pairs")
            limits = [t for t, _ in pairs]
            if any(not -128 <= t <= 127 for t in limits) or any(
                    a >= b for a, b in zip(limits, limits[1:])):
                raise ValueError("TEMP_PATCH thresholds must be strictly ascending signed bytes")
            out += bytes([0, ESC[k], cmd, len(pairs)])
            for t, value in pairs:
                out += bytes([t & 0xFF, value])
            out.append(unknown)
        elif k == "subst":             # ("subst", (flag, value) byte pairs), as walk_seq yields it
            out += bytes([0, ESC["subst"], len(st[1]) // 2]) + bytes(st[1])
        else:
            raise ValueError(st)
    out += bytes([0, 0])
    return bytes(out)


def count_steps(steps: list[tuple]) -> int:
    return len(steps) + 1   # END is a step for od_epd's cap


def walk_seq(seq: bytes) -> list[tuple]:
    """Decode a sequence back into step tuples (inverse of encode_steps; also handles SUBST)."""
    out, i = [], 0
    while i < len(seq):
        n = seq[i]
        if n:
            if i + 1 + n > len(seq):
                raise ValueError("step overruns sequence")
            out.append(("cmd", seq[i + 1], bytes(seq[i + 2:i + 1 + n])))
            i += 1 + n
            continue
        if i + 2 > len(seq):
            raise ValueError("escape prefix overruns sequence")
        e = seq[i + 1]
        if e == 0:
            return out
        if e in (1, 3, 4):
            out.append(({1: "busy", 3: "image", 4: "lut"}[e],)); i += 2
        elif e == 5:
            out.append(("delay", seq[i + 2] | seq[i + 3] << 8)); i += 4
        elif e == 6:
            out.append(("pin", seq[i + 2], seq[i + 3])); i += 4
        elif e == 7:
            out.append(("slice", seq[i + 2], seq[i + 3])); i += 4
        elif e == 8:
            out.append(("cs", seq[i + 2])); i += 3
        elif e == ESC["read_scratch"]:
            if i + 4 > len(seq):
                raise ValueError("READ_SCRATCH overruns sequence")
            out.append(("read_scratch", seq[i + 2], seq[i + 3])); i += 4
        elif e == 0x0B:
            out.append(("lutslice",) + struct.unpack("<HH", seq[i + 2:i + 6])); i += 6
        elif e == 2:
            c = seq[i + 2]
            out.append(("subst", bytes(seq[i + 3:i + 3 + 2 * c]))); i += 3 + 2 * c
        elif e == 0x0C:
            c = seq[i + 2]
            out.append(("window", tuple((seq[i + 3 + 2 * k], seq[i + 4 + 2 * k]) for k in range(c))))
            i += 3 + 2 * c
        elif e == 0x0D:
            out.append(("fill", seq[i + 2], seq[i + 3], seq[i + 4])); i += 5
        elif e == ESC["pixel_xform"]:
            if i + 6 > len(seq):
                raise ValueError("PIXEL_XFORM overruns sequence")
            out.append(("pixel_xform", tuple(seq[i + 2:i + 6]))); i += 6
        elif e == ESC["temp_patch"]:
            if i + 4 > len(seq):
                raise ValueError("TEMP_PATCH header overruns sequence")
            cmd, count = seq[i + 2:i + 4]
            end = i + 5 + 2 * count
            if end > len(seq):
                raise ValueError("TEMP_PATCH overruns sequence")
            pairs = tuple(struct.iter_unpack("<bB", seq[i + 4:end - 1]))
            out.append(("temp_patch", cmd, pairs, seq[end - 1]))
            i = end
        else:
            raise ValueError(f"unknown escape {e:#x}")
    raise ValueError("sequence has no END")


def parse_framed(blob: bytes) -> list[tuple[int, int, bytes]]:
    out, o = [], 0
    while o < len(blob):
        if o + 4 > len(blob):
            raise ValueError("truncated packet header")
        num, pid, ln = blob[o], blob[o + 1], struct.unpack("<H", blob[o + 2:o + 4])[0]
        body = blob[o + 4:o + 4 + ln]
        if len(body) != ln:
            raise ValueError("truncated packet body")
        out.append((num, pid, body))
        o += 4 + ln
    return out

# ----------------------------------------------------------------------------- toolchain

def _cc(kind: str) -> str:
    env = os.environ.get("CXX" if kind == "c++" else "CC")
    if env:
        return env
    for c in (("g++", "clang++") if kind == "c++" else ("gcc", "clang", "cc")):
        if shutil.which(c):
            return c
    raise RuntimeError(f"no host {kind} compiler")


def build_replay(cls: str = "default") -> Path:
    out = BUILD / f"od_epd_replay-{cls}"
    BUILD.mkdir(parents=True, exist_ok=True)
    c = CLASSES[cls]
    defs = ([] if c["window"] else ["-DOD_EPD_WITH_WINDOW=0"]) + \
        ([] if c.get("inflate", True) else ["-DOD_REPLAY_INFLATE=0"])
    subprocess.run([_cc("c"), "-std=c11", "-Wall", "-Wextra", "-Werror", *defs,
                    f"-I{REPO / 'shared' / 'core'}", f"-I{REPO / 'shared' / 'protocol'}",
                    str(HARNESS / "od_epd_replay.c"), str(REPO / "shared" / "core" / "od_epd.c"),
                    str(REPO / "shared" / "core" / "od_epd_lut.c"),
                    "-o", str(out)], check=True)
    return out


def flag_names(flags: int) -> list[str]:
    return [n for b, n in FLAG_NAMES.items() if flags & b]

# ----------------------------------------------------------------------------- derived panel


def busy_policy(p: dict) -> dict:
    f = p["flags"]
    timeout = 60000 if f & 0x0020 else 40000 if f & (0x0004 | 0x0008) else 30000
    return {"usable": True, "idle": 1 if p["chip"] == "UC81xx" else 0, "timeout": timeout}


def native_scheme(p: dict) -> int:
    f = p["flags"]
    if f & 0x0020:
        return 4
    if f & 0x0008:
        return 3
    if f & 0x0004:
        return 1
    if f & 0x0010:
        return 5
    return 0


def frame_layout_fields(p: dict) -> dict:
    """DisplayConfig 0x20 frame layout fields (structs 2.5) of a bb_epaper panel; empty = linear.
    SPLIT_BUFFER panels send the left half, then the right, one IMAGE_SLICE each."""
    return {"frame_split": 1} if p["flags"] & 0x0400 else {}


def pixel_blockers(p: dict) -> list[str]:
    f = p["flags"]
    out = []
    if f & 0x0080:
        out.append("CS_EVERY_BYTE")
    if p["chip"] == "IT8951":
        out.append("IT8951")
    return sorted(set(out))

# ----------------------------------------------------------------------------- replay

def replay(packets: bytes, mode: str, cls: str = "default",
           geom: list[int] | None = None) -> tuple[int, list[str]]:
    """geom: [W, H] or [W, H, x, y, w, h] (panel size, optional partial rectangle)."""
    exe = BUILD / f"od_epd_replay-{cls}"
    if not exe.exists():
        build_replay(cls)
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as f:
        f.write(packets)
        path = f.name
    try:
        r = subprocess.run([str(exe), path, mode, *[str(g) for g in (geom or [])]],
                           capture_output=True, text=True)
    finally:
        os.unlink(path)
    return r.returncode, r.stdout.splitlines()


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def dump_json(obj, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, indent=1, sort_keys=False) + "\n")

# ----------------------------------------------------------------------------- 0xB3

PKT_CONTROLLER = 0xB3
CTRL_CLASS = {"COMMAND": 0, "IT8951": 1, "PARALLEL": 2}
CTRL_FLAG = {"MIRRORED": 0x01, "GRAY16": 0x02, "TEMP_SENSOR": 0x04}
CTRL_TEMP_DEFAULT = 0x7F
CTRL_PIN_NONE = 0xFF


def controller_body(ent: dict, instance: int = 0) -> bytes:
    """0xB3 display_controller body, version 0 (12 B)."""
    flags = 0
    for f in ent.get("flags") or []:
        flags |= CTRL_FLAG[f]
    vcom = int(ent.get("vcom_mv", 0))
    pins = ent.get("pins") or {}
    temp = int(ent.get("default_temp_c", CTRL_TEMP_DEFAULT)) & 0xFF
    return bytes([instance, 0, CTRL_CLASS[ent["class"]], flags, vcom & 0xFF, vcom >> 8, temp,
                  int(ent.get("parallel_panel", 0)),
                  int(pins.get("miso", CTRL_PIN_NONE)), int(pins.get("en", CTRL_PIN_NONE)),
                  int(pins.get("ite_en", CTRL_PIN_NONE)), 0])


# Native-controller modes: a 0xAE with no sequence whose lut_slot[0] is the controller's
# waveform (shared/core/od_drive_app.h). LOAD_STATE draws nothing: it writes the controller's
# record of the glass from a frame the host sends.
IT8951_WAVE = {"INIT": 0, "DU": 1, "GC16": 2, "GL16": 3, "GLR16": 4, "GLD16": 5, "A2": 6, "DU4": 7,
               "LOAD_STATE": 0xFE}
NATIVE_SCHEME = {"inherit": 0xFF, "MONO": 0, "GRAY16": 6}


# A native palette file's set per mode scheme, and the code width its 0xB0 packs.
NATIVE_PALETTE_SET = {"GRAY16": ("gray16", 4), "MONO": ("mono", 2)}


def native_mode_packets(ent: dict, instance: int = 0) -> list[tuple[int, int, bytes]]:
    """panels.yaml native_controllers[].modes -> (mode_index, 0xAE, body) in order, then one 0xB0
    per mode that names its scheme, from the entry's `palette` file (its `gray16` or `mono` set).

    A mode that inherits 0x20's scheme gets no 0xB0: its frame depth, and so its codes, are only
    known once a display config is written. A load-state mode draws nothing and a mode with
    `palette: none` was not measured; neither gets one."""
    pal = load_palette(ent["palette"]) if ent.get("palette") else None
    out, cal = [], []
    for i, m in enumerate(ent.get("modes") or []):
        slots = [IT8951_WAVE[m["waveform"]]]
        if "clear" in m:                     # lut_slot[1]: drawn before lut_slot[0]
            slots.append(IT8951_WAVE[m["clear"]])
        body = mode_body(i, m["name"], b"", scheme=NATIVE_SCHEME[m.get("scheme", "inherit")],
                         slots=slots, instance=instance)
        if "partial" in m:
            body += mode_tail(PARTIAL_FLAGS[m["partial"]], 0, rect_align=int(m.get("rect_align", 0)))
        out.append((i, PKT_MODE, body))
        scheme = m.get("scheme", "inherit")
        if pal and scheme in NATIVE_PALETTE_SET and m["waveform"] != "LOAD_STATE" and m.get("palette") != "none":
            key, bits = NATIVE_PALETTE_SET[scheme]
            ents = [(tuple(e["codes"]), tuple(e["lab"])) for e in pal[key]]
            cal.append((PKT_CAL, PKT_CAL, cal_body(i, ents, measured=False, instance=instance, code_bits=bits,
                                                   abs_white=palette_abs_white(pal, key))))
    return out + cal


# ----------------------------------------------------------------------------- panels.yaml

_WAVE_TOKENS = {f"@w{i}": i for i in range(7)}
_WAVE_TOKENS["@vcom"] = 0xFF
_POLICY = {"advisory": 0, "substitute": 1, "reject": 2, "advise": 0, "discourage": 1, "refuse": 2}
_CANDIDATE_STEP_CONTEXT = {"@set_pin": "probe", "@read_scratch": "probe",
                           "@pixel_xform": "alternate", "@temp_patch": "alternate"}


class UnsupportedYamlSyntax(ValueError):
    """Candidate syntax used outside its supported context."""


def encode_yaml_steps(steps: list[str], *, context: Literal["default", "alternate", "probe"] = "default") -> bytes:
    """Panel YAML step strings -> sequence bytes."""
    parsed_steps = []
    for raw in steps:
        op, *args = raw.split()
        if op in _CANDIDATE_STEP_CONTEXT and _CANDIDATE_STEP_CONTEXT[op] != context:
            raise UnsupportedYamlSyntax(f"unknown step {op!r} in {context} sequence")
        if op in ("@busy", "@image", "@lut") and not args:
            parsed_steps.append((op[1:],))
        elif op == "@slice":
            part, count = map(int, args)
            parsed_steps.append(("slice", part, count))
        elif op == "@delay":
            ms, = map(int, args)
            parsed_steps.append(("delay", ms))
        elif op in ("@set_pin", "@read_scratch"):
            pin, value = args
            ref, val = int(pin, 16), int(value)
            if ref not in PIN_REFS or (op == "@set_pin" and not 0 <= val <= 2):
                raise ValueError(f"invalid pin reference or value in {raw!r}")
            parsed_steps.append(("pin" if op == "@set_pin" else "read_scratch", ref, val))
        elif op == "@pixel_xform":
            parsed_steps.append(("pixel_xform", tuple(map(int, args))))
        elif op == "@temp_patch":
            cmd, *bands, unknown = args
            pairs = []
            for band in bands:
                limit, value = band.split(":")
                pairs.append((int(limit), int(value, 16)))
            parsed_steps.append(("temp_patch", int(cmd, 16), pairs, int(unknown, 16)))
        else:
            parsed = [(1, _WAVE_TOKENS[t]) if t in _WAVE_TOKENS else (0, int(t, 16))
                      for t in (op, *args)]
            if any(w for w, _ in parsed):
                parsed_steps.append(("subst", bytes(b for w, v in parsed for b in (0xFF if w else 0, v))))
            else:
                parsed_steps.append(("cmd", parsed[0][1], bytes(v for _, v in parsed[1:])))
    return encode_steps(parsed_steps)


def yaml_panel_packets(entry: dict, waves: dict[str, bytes],
                       palette: dict | None) -> list[tuple[int, int, bytes]]:
    """One panels.yaml entry -> [(number, pid, body)] in the order the website ships them:
    0xB1, 0xAE per mode, 0xAF per waveform slot, 0xB0 per multi-pass mode and per mode naming a
    `palette`, in mode order. A None palette omits calibration for an alternate set."""
    context = "alternate" if palette is None else "default"
    seqs = {k: encode_yaml_steps(v, context=context) for k, v in (entry.get("init_sequences") or {}).items()}
    slot_of: dict[str, int] = {}
    luts: list[tuple[int, int, bytes]] = []
    modes: list[tuple[int, int, bytes]] = []
    mode_meta = []
    for pos, m in enumerate(entry.get("modes") or []):
        if context == "default" and "index" in m:
            raise UnsupportedYamlSyntax(f"default mode {pos}: unknown key 'index'")
        mi = m.get("index", pos)
        slots = []
        for w in (m.get("lut_per_pass") or [None] * m.get("passes", 1))[:8]:
            if not w:
                slots.append(0xFF)
                continue
            if w not in slot_of:
                slot_of[w] = len(slot_of)
                luts.append((slot_of[w], PKT_LUT, lut_body(slot_of[w], waves[w])))
            slots.append(slot_of[w])
        # The panel-level temp_gate describes its colour modes; mode 0 is the stock full, the
        # fallback every enforced window substitutes to, so it never gets one.
        tg = m.get("temp_gate") or (entry.get("temp_gate") if mi else None) or {}
        tmin, tmax = int(tg.get("min_c", 0)), int(tg.get("max_c", 0))
        policy = _POLICY.get(str(tg.get("policy", "advise")), 0)
        if m["name"] in EXPERIMENTAL_YAML_MODES:
            tmin, tmax = custom_window(tmin, tmax)
            policy = POLICY_SUBSTITUTE
        body = mode_body(mi, m["name"], seqs[m["init"]], passes=m.get("passes", 1),
                         scheme=int(m.get("color_scheme", 0xFF)), slots=slots,
                         vsn1=[v or 0 for v in (m.get("vsn1_per_pass") or [])],
                         tmin=tmin, tmax=tmax, policy=policy)
        if m["name"] in EXPERIMENTAL_YAML_MODES:
            body += mode_tail(MODE_EXPERIMENTAL, EXPERIMENTAL_YAML_MODES[m["name"]])
        modes.append((mi, PKT_MODE, body))
        mode_meta.append(m)
    busy = entry.get("busy") or {}
    colour = entry.get("colour") or {}
    sleep = encode_yaml_steps(entry["sleep_sequence"], context=context) if entry.get("sleep_sequence") else b""
    pan = panel_body(busy_usable=bool(busy.get("usable", True)), idle=int(busy["idle_level"]),
                     timeout=int(busy.get("timeout_ms", 30000)), fixed=int(busy.get("fixed_delay_ms", 0)),
                     code_map=list(colour.get("code_map") or [0, 1, 2, 3]), mode_count=len(modes),
                     sleep=sleep, lut_supported=bool((entry.get("lut") or {}).get("supported")),
                     gray4_map=list(colour["gray4_map"]) if colour.get("gray4_map") else None)
    out = [(0, PKT_PANEL, pan)] + modes + luts
    if palette is None:
        return out
    for (mi, _, _), m in zip(modes, mode_meta):
        ents = mode_palette(entry, m, palette)
        if ents is not None:
            out.append((PKT_CAL, PKT_CAL, cal_body(mi, ents, measured=False,
                                                   abs_white=mode_abs_white(m, palette))))
    return out


# Logical colour order of a 4-colour BWRY frame (code_map's index), by fleet-file colour name.
BWRY_LOGICAL = {"black": 0, "white": 1, "yellow": 2, "red": 3}


def load_palette(name: str) -> dict:
    return json.loads((PANELS / "palettes" / name).read_text())


def palette_abs_white(pal: dict, key: str | None = None) -> tuple[float, float, float] | None:
    """A palette file's `absolute_white_d50` (per set when it is a dict keyed by set), or None."""
    v = pal.get("absolute_white_d50")
    if isinstance(v, dict):
        v = v.get(key)
    return tuple(v) if v else None


def mode_abs_white(mode: dict, default: dict) -> tuple[float, float, float] | None:
    """The absolute CIELAB D50 of the paper white a mode's 0xB0 entries are relative to: the
    fleet unit's white read, or the palette file's `absolute_white_d50`. None when not known."""
    src = mode.get("palette")
    if isinstance(src, dict):
        unit = next(u for u in load_palette(src["fleet"])["units"] if u["device"] == src["unit"])
        return tuple(next(e["lab"] for e in unit["entries"] if e["name"] == "white"))
    return palette_abs_white(load_palette(src) if src else default)


def mode_palette(entry: dict, mode: dict, default: dict) -> list | None:
    """The 0xB0 entries of one mode, or None for a mode without one.

    A mode's `palette` names its source in palettes/: a file of 0xB0 entries, or
    {fleet: <file>, unit: <device>} for a single-pass mode, whose colours are matched by name and
    coded through code_map. A multi-pass mode without one takes ``default``. A palette file with
    `raw_codes: true` was measured through this panel's own codes; any other file goes through
    the panel's palette_code_swap. The measured bit stays 0: on the wire it means "measured on
    this unit", and a preset is a type default from another unit."""
    colour = entry.get("colour") or {}
    src = mode.get("palette")
    if isinstance(src, dict):
        fleet = load_palette(src["fleet"])
        unit = next(u for u in fleet["units"] if u["device"] == src["unit"])
        cmap = list(colour.get("code_map") or [0, 1, 2, 3])
        rows = sorted(unit["entries"], key=lambda e: BWRY_LOGICAL[e["name"]])
        return [((cmap[BWRY_LOGICAL[e["name"]]],), tuple(e["lab_rel_white"])) for e in rows]
    if src is None and mode.get("passes", 1) <= 1:
        return None
    pal = load_palette(src) if src else default
    swap = None if pal.get("raw_codes") else colour.get("palette_code_swap")
    return [(tuple(swap[c] for c in e["codes"]) if swap else tuple(e["codes"]), tuple(e["lab"]))
            for e in pal["entries"]]
