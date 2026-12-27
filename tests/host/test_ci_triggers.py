"""Check which events run CI and which builds may exchange compiler cache entries."""

from pathlib import Path

import yaml

workflow = Path(__file__).resolve().parents[2] / ".github/workflows/ci.yml"
# BaseLoader keeps the workflow key "on" as a string.
events = yaml.load(workflow.read_text(), Loader=yaml.BaseLoader)["on"]
assert events["push"] == {"branches": ["main"]}, events
assert events["pull_request"] in ("", {}), events
assert "workflow_dispatch" in events

# Only main seeds compiler caches. Release jobs must neither read nor publish them.
build = yaml.load(workflow.with_name("build.yml").read_text(), Loader=yaml.BaseLoader)
for target, board in (("esp32", "matrix.board"), ("nordic", "matrix.tag")):
    steps = build["jobs"][f"{target}-build"]["steps"]
    restore = next(step for step in steps if step.get("id") == f"{target}-ccache")
    save = next(step for step in steps if step.get("uses", "").startswith("actions/cache/save@"))
    assert restore["if"] == "inputs.version == ''"
    assert board in restore["with"]["key"]
    assert save["if"].startswith("inputs.version == '' && github.ref == 'refs/heads/main' && ")
    assert save["with"]["path"] == restore["with"]["path"] == "build/ccache"
