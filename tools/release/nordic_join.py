"""List the Nordic CI matrix and join its per-board release directories."""

import json
from pathlib import Path
import shutil
import subprocess
import sys

from collect import NORDIC_CHIP


def matrix():
    build = Path(__file__).resolve().parents[2] / "targets/nordic-zephyr/build.sh"
    lines = subprocess.check_output([build, "--list"], text=True).splitlines()
    boards = []
    for line in lines:
        board, tag = line.split("\t")
        boards.append({"board": board, "tag": tag})
    if not boards or sorted(b["tag"] for b in boards) != sorted(NORDIC_CHIP):
        sys.exit("Nordic build list must deliver each release board exactly once")
    return boards


def join(source, out):
    out.mkdir(exist_ok=True)
    manifest = "MANIFEST-nordic-zephyr.txt"
    header = []
    rows = []
    notes = []
    for board in matrix():
        tag = board["tag"]
        part = source / f"nordic-board-{tag}"
        image = f"opendisplay-{tag}-merged.hex"
        if not (part / image).is_file():
            sys.exit(f"Missing Nordic image: {part / image}")
        lines = (part / manifest).read_text().splitlines()
        try:
            title = next(i for i, line in enumerate(lines) if line.startswith("BOARD "))
            row, factory, *extra = lines[title + 1:]
        except (StopIteration, ValueError):
            sys.exit(f"{tag}: incomplete Nordic manifest")
        # Build timestamps differ across runners. Signing, commit and SDK must agree.
        current = lines[:title + 1]
        identity = [line for line in current if not line.startswith("built ")]
        if not header:
            header = current
            expected = identity
        if identity != expected or not any(line.startswith("SIGNING:") for line in current):
            sys.exit(f"{tag}: inconsistent Nordic manifest header")
        if row.split() != [tag, str((part / image).stat().st_size), image]:
            sys.exit(f"{tag}: invalid Nordic image row")
        if len(factory.split()) != 4 or factory.split()[:2] != ["FACTORY-CONFIG:", tag]:
            sys.exit(f"{tag}: invalid factory configuration row")
        rows.extend([row, factory])
        notes.extend(extra)
        for asset in part.glob(f"opendisplay-{tag}-*"):
            shutil.copyfile(asset, out / asset.name)
    (out / manifest).write_text("\n".join(header + rows + notes) + "\n")


if __name__ == "__main__":
    if sys.argv[1:] == ["--matrix"]:
        print(json.dumps(matrix()))
    else:
        join(Path(sys.argv[1]), Path(sys.argv[2]))
