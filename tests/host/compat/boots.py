"""Each boot starts with fresh RAM. Only serialized storage crosses revisions."""
from pathlib import Path
import subprocess
import sys
import tempfile

if not __debug__:
    raise RuntimeError("Compatibility checks require Python assertions")

board, historical, candidate = sys.argv[1:]


def boot(binary, phase):
    subprocess.run([binary, profile, phase], cwd=media, check=True, timeout=15)
    return {path.name: path.read_bytes() for path in media.iterdir()}


def files(volume):
    entries = {}
    while volume:
        header, data = volume.split(b"\n", 1)
        name, directory, read_only, size = header.split()
        entries[name] = (directory, read_only, data[:int(size)])
        volume = data[int(size):]
    return entries


# py-opendisplay v8.15.0 (f4065cf7), serialize_config: 800x480 monochrome,
# EN04 without a carrier or ESP32 with and without an SPI SD socket.
HOST = {
    (0, False): (
        "0000010001000001000c000000000000000000000000000000ffff00020100000000000000000000"
        "000000000000000000000000040000000000000000ffff0000000000000000000000000000000000"
        "0000000020000000002003e00100000000000000ffffff0a0400000105ffffffffffffff00000000"
        "0000000000000000000000e08f"
    ),
    (0, True): (
        "0000010001000001000c000000000000000000000000000000ffff00020100000000000000000000"
        "000000000000000000000000040000000000000000ffff0000000000000000000000000000000000"
        "0000000020000000002003e00100000000000000ffffff0a0400000105ffffffffffffff00000000"
        "0000000000000000000000002b00010000040506ff00000000070000000000000000000000000000"
        "000000000094a6"
    ),
    (1, False): (
        "0000010001000001002b000000000000000000000000000000ffff00020100010000000000000000"
        "000000000000000000000000040000000000000000ffff0000000000000000000000000000000000"
        "0000000020000000002003e00100000000000000ffffff0a0400000105ffffffffffffff00000000"
        "0000000000000000000000a435"
    ),
    (11, False): (
        "0000010001000001002b000000000000000000000000000000ffff000201000b0000000000000000"
        "000000000000000000000000040000000000000000ffff0000000000000000000000000000000000"
        "0000000020000000002003e00100000000000000ffffff0a0400000105ffffffffffffff00000000"
        "0000000000000000000000fd3c"
    ),
}


def round_trip():
    nordic = board == "nordic"
    key, state, config = (("os2k", "os2s", "config") if nordic else
                          ("nvs.od_sec.os2k", "nvs.od_sec.os2s", "nvs.opendisplay.config"))
    if nordic:
        fixture = boot(historical, "fixture")
        (media / config).unlink()
    for socket in ([False] if nordic else [False, True]):
        vector = HOST[int(profile) if nordic else 0, socket]
        (media / ("host-sd" if socket else "host-raw")).write_bytes(bytes.fromhex(vector))
    initial = boot(historical, "seed")
    if nordic:
        assert initial["carrier"] == fixture["carrier"]
    if profile in ("empty", "occupied"):
        assert boot(candidate, "shrink") == initial
        return

    upgraded = boot(candidate, "upgrade")
    # ADOPT publishes one 64-byte mark on page 1. The entire rest of the store
    # (format prefix, slot headers, payload and unused space) must survive.
    before, after = initial["raw"], upgraded["raw"]
    assert before[256:320] != after[256:320]
    assert before[:256] + before[320:] == after[:256] + after[320:]
    assert upgraded[key] == initial[key] and upgraded[state] == initial[state]
    if nordic:
        before_u5, after_u5 = initial["carrier"], upgraded["carrier"]
        assert before_u5[256:320] != after_u5[256:320]
        assert before_u5[:256] + before_u5[320:] == after_u5[:256] + after_u5[320:]
        assert upgraded["od_records"][:8192] == b"\xff" * 8192
    else:
        partition = "nvs" if profile == "sd-no-odstore" else "odstore"
        assert len(upgraded[f"{partition}.od_store.slideshow"]) == 24
        entries = files(upgraded["sd"])
        assert entries[b"/KEEP.TXT"] == (b"0", b"1", bytes([3, 1, 4]))
        assert len(entries.pop(b"/OD/OWNER.ODM")[2]) == 64
        assert entries == files(initial["sd"])
    assert upgraded[config] != initial[config]

    downgraded = boot(historical, "changed" if changed else "downgrade")
    assert (upgraded[key] != downgraded[key]) == changed
    assert downgraded == {**upgraded, key: downgraded[key]}
    restored = boot(candidate, "changed" if changed else "restore")
    if changed:
        assert restored == downgraded
        return

    # Legacy erase-all can only change the header sectors of the selected RAW
    # store or the managed SD image. Neither adoption mark may be erased.
    expected = dict(downgraded)
    if profile in ("sd", "sd-no-odstore"):
        entries = files(expected.pop("sd"))
        del entries[b"/OD/000.ODF"], entries[b"/OD/001.ODF"]
        assert files(restored.pop("sd")) == entries
    else:
        raw = bytearray(after)
        for i in range(42 if board == "nordic" else 70):
            start = 4096 + i * 49152
            raw[start:start + 4096] = b"\xff" * 4096
        expected["raw"] = bytes(raw)
    assert restored == expected


for profile in (["1", "11"] if board == "nordic" else ["sd", "sd-no-odstore", "raw", "empty", "occupied"]):
    for changed in (False, True):
        with tempfile.TemporaryDirectory(dir=".") as directory:
            media = Path(directory)
            round_trip()
        if profile in ("empty", "occupied"):
            break
