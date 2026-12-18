"""Exercise the CI syntax step against tracked scripts without executing them."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import yaml


class SyntaxGate(unittest.TestCase):
    def test_tracked_scripts(self):
        workflow = Path(__file__).resolve().parents[2] / ".github/workflows/ci.yml"
        jobs = yaml.safe_load(workflow.read_text())["jobs"]
        self.assertCountEqual(jobs["gate"]["needs"], ["syntax", "compatibility", "targets"])
        command = jobs["syntax"]["steps"][-1]["run"]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            subprocess.run(["git", "init", "-q"], cwd=root, env=env, check=True)
            shell, python = root / "a file.sh", root / "a file.py"
            for sh, py, valid in [
                ("exit 1", "raise RuntimeError", True),
                ("if", "pass", False),
                ("true", "def", False),
            ]:
                with self.subTest(sh=sh, py=py):
                    shell.write_text(sh)
                    python.write_text(py)
                    subprocess.run(["git", "add", "--", shell, python], cwd=root, env=env, check=True)
                    result = subprocess.run(["bash", "-eo", "pipefail", "-c", command],
                                            cwd=root, env=env, capture_output=True)
                    self.assertEqual(result.returncode == 0, valid, result.stderr)


if __name__ == "__main__":
    unittest.main()
