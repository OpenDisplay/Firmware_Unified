"""Check the BG22 preset with the installed target toolchain, without linking or flashing."""

import json
from pathlib import Path
import subprocess
import tempfile
import unittest


class ClaimBuild(unittest.TestCase):
    def test_claim_option(self):
        project = Path(__file__).resolve().parents[1] / "cmake_gcc"
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
            command = ["cmake", "--preset", "project", "-B", tmp, "-DOD_ENABLE_RTT=OFF"]
            for value in (None, "ON", "OFF", "OF"):
                with self.subTest(value=value):
                    args = [] if value is None else [f"-DOD_CAP_BLE_CLAIM_V2={value}"]
                    result = subprocess.run(command + args, cwd=project, capture_output=True, text=True)
                    if value == "OF":
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("Invalid OD_CAP_BLE_CLAIM_V2", result.stderr)
                        continue
                    self.assertEqual(result.returncode, 0, result.stderr)
                    commands = json.loads((Path(tmp) / "compile_commands.json").read_text())
                    sources = {Path(c["file"]).name: c["command"].split() for c in commands}
                    self.assertNotIn("od_p256_soft.c", sources)
                    self.assertNotIn("ec_p256_m31.c", sources)
                    for source in ("od_sec2.c", "od_hal_secret.c", "od_ble_claim_runtime.c",
                                   "od_ble_claim_storage.c", "od_p256_cryptoacc.c", "sha2small.c"):
                        self.assertIn("-DOD_CAP_BLE_CLAIM=1", sources[source])
                        self.assertIn(f"-DOD_CAP_BLE_CLAIM_V2={int(value == 'ON')}", sources[source])


if __name__ == "__main__":
    unittest.main()
