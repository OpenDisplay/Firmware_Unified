"""Each boot starts with fresh RAM. Only serialized storage crosses revisions."""
from pathlib import Path
import subprocess
import sys
import tempfile

if not __debug__:
    raise RuntimeError("Compatibility checks require Python assertions")

board, historical, candidate, *pin_tests = sys.argv[1:]


def boot(binary, phase):
    subprocess.run([binary, profile, phase], cwd=media, check=True, timeout=15)
    if board == "esp":
        pins = pin_tests[0 if binary == historical else 1]
        subprocess.run([pins, "config", profile], cwd=media, check=True, timeout=15)
    return {path.name: path.read_bytes() for path in media.iterdir()}


def files(volume):
    entries = {}
    while volume:
        header, data = volume.split(b"\n", 1)
        name, directory, size = header.split()
        entries[name] = (directory, data[:int(size)])
        volume = data[int(size):]
    return entries


def round_trip():
    initial = boot(historical, "seed")
    if profile in ("empty", "occupied"):
        assert boot(candidate, "shrink") == initial
        return

    upgraded = boot(candidate, "upgrade")
    # ADOPT publishes one 64-byte mark on page 1. The entire rest of the store
    # (format prefix, slot headers, payload and unused space) must survive.
    before, after = initial["raw"], upgraded["raw"]
    assert before[256:320] != after[256:320]
    assert before[:256] + before[320:] == after[:256] + after[320:]
    assert upgraded["key"] == initial["key"] and upgraded["state"] == initial["state"]
    assert len(upgraded["preference"]) == 43
    if board == "esp":
        entries = files(upgraded["sd"])
        assert len(entries.pop(b"/OD/OWNER.ODM")[1]) == 64
        assert entries == files(initial["sd"])
    assert upgraded["config"] != initial["config"]

    downgraded = boot(historical, "changed" if changed else "downgrade")
    assert (upgraded["key"] != downgraded["key"]) == changed
    assert downgraded == dict(upgraded, key=downgraded["key"])
    restored = boot(candidate, "changed" if changed else "restore")
    if changed:
        assert restored == downgraded
        return

    # Legacy erase-all can only change the header sectors of the selected RAW
    # store or the managed SD image. Neither adoption mark may be erased.
    expected = dict(downgraded)
    if profile == "sd":
        entries = files(expected.pop("sd"))
        entries = {k: v for k, v in entries.items() if v[0] == b"1" or k == b"/OD/OWNER.ODM"}
        assert files(restored.pop("sd")) == entries
    else:
        raw = bytearray(after)
        for i in range(42 if board == "nordic" else 71):
            start = 4096 + i * 49152
            raw[start:start + 4096] = b"\xff" * 4096
        expected["raw"] = bytes(raw)
    assert restored == expected


for profile in (["1", "11"] if board == "nordic" else ["sd", "raw", "empty", "occupied"]):
    for changed in (False, True):
        with tempfile.TemporaryDirectory(dir=".") as directory:
            media = Path(directory)
            round_trip()
        if profile in ("empty", "occupied"):
            break
