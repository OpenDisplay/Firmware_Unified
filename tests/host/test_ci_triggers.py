"""A feature branch update has one automatic CI path, through its pull request."""

from pathlib import Path

import yaml

workflow = Path(__file__).resolve().parents[2] / ".github/workflows/ci.yml"
# BaseLoader keeps the workflow key "on" as a string.
events = yaml.load(workflow.read_text(), Loader=yaml.BaseLoader)["on"]
assert events["push"] == {"branches": ["main"]}, events
assert events["pull_request"] in ("", {}), events
assert "workflow_dispatch" in events
