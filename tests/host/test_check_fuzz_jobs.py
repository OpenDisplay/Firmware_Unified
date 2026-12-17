"""Exercise the fuzz-stage scheduler with stand-ins for CMake and the job binaries."""

import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

RUN_STAGE = """
source "$1"
wait() {
    if [[ ! -f "$REPO/first-wait" ]]; then
        jobs -pr > "$REPO/first-wait"
    fi
    builtin wait "$@"
}
fuzz_all
"""

SCHEDULER = Path(__file__).resolve().parents[2] / "tools" / "check-fuzz.sh"
TARGETS = ("sec2_frames", "pipe_start", "pipe_data", "config_drive",
           "config_drive_candidates", "cfg_policy")

DUMMY_JOB = """
import os
from pathlib import Path
import sys
import time

target = Path(sys.argv[0]).name[len("od_fuzz_"):]
root = Path(os.environ["REPO"])
corpus = root / "tests/fuzz/corpus" / (
    "config_drive" if target == "config_drive_candidates" else target)
scratch = root / "build/fuzz/new-corpus" / target
assert sys.argv[1:] == [
    "-max_total_time=60", "-runs=2000000", "-print_final_stats=1",
    str(scratch), str(corpus),
]
assert os.environ["UBSAN_OPTIONS"] == "halt_on_error=1:print_stacktrace=1"
assert Path.cwd().name == target
Path("artifact").write_text(target)
(scratch / "dummy").write_text(target)
print(f"dummy output for {target}", flush=True)
ready = root / f"{target}.pid"
ready.with_suffix(".tmp").write_text(str(os.getpid()))
ready.with_suffix(".tmp").replace(ready)
deadline = time.monotonic() + 15
while not (root / f"{target}.release").exists():
    if time.monotonic() >= deadline:
        sys.exit(99)
    time.sleep(0.01)

if target in os.environ["DUMMY_FAILURES"].split():
    sys.exit(17)
"""


class FuzzScheduler(unittest.TestCase):
    def setUp(self):
        scratch = Path(os.environ.get("OD_CHECK_TEST_ROOT", Path.cwd()))
        temporary = tempfile.TemporaryDirectory(dir=scratch, prefix="check-fuzz-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        bin_dir = self.root / "build/fuzz/fuzz"
        bin_dir.mkdir(parents=True)
        for name, script in [
            ("cmake", "#!/usr/bin/env bash\nexit 0\n"),
            ("nproc", "#!/usr/bin/env bash\necho 6\n"),
            *[(f"od_fuzz_{t}", f"#!{sys.executable}\n{DUMMY_JOB}") for t in TARGETS],
        ]:
            path = bin_dir / name
            path.write_text(script)
            path.chmod(0o755)
        self.env = dict(os.environ, REPO=str(self.root), BUILD_ROOT=str(self.root / "build"),
                        FUZZ_TIME="60", DUMMY_FAILURES="",
                        PATH=str(bin_dir) + os.pathsep + os.environ["PATH"])
        self.log = self.root / "stage.log"

    def start(self, jobs, failures=""):
        env = dict(self.env, OD_CHECK_FUZZ_JOBS=str(jobs), DUMMY_FAILURES=failures)
        with self.log.open("w") as log:
            process = subprocess.Popen(
                ["bash", "-u", "-c", RUN_STAGE, "bash", str(SCHEDULER)],
                cwd=self.root, env=env, stdout=log, stderr=subprocess.STDOUT,
            )
        self.addCleanup(self.stop, process)
        return process

    def stop(self, process):
        if process.poll() is None:
            process.terminate()
        for path in self.root.glob("*.pid"):
            try:
                os.kill(int(path.read_text()), signal.SIGKILL)
            except ProcessLookupError:
                pass
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)

    def wait_for_jobs(self, process, targets):
        paths = [self.root / f"{t}.pid" for t in targets]
        deadline = time.monotonic() + 5
        while not all(path.exists() for path in paths):
            if process.poll() is not None or time.monotonic() >= deadline:
                self.fail(f"Expected jobs did not start: {targets}")
            time.sleep(0.01)
        return [int(path.read_text()) for path in paths]

    def release(self, targets):
        for t in targets:
            (self.root / f"{t}.release").touch()

    def active_jobs(self):
        return {t for t in TARGETS
                if (self.root / f"{t}.pid").exists()
                and not (self.root / f"{t}.release").exists()}

    def test_bounded_parallel_jobs_keep_isolated_logs_and_report_all_failures(self):
        failures = f"{TARGETS[0]} {TARGETS[-1]}"
        process = self.start(jobs=2, failures=failures)
        for offset in range(0, len(TARGETS), 2):
            pair = TARGETS[offset:offset + 2]
            self.wait_for_jobs(process, pair)
            self.assertEqual(self.active_jobs(), set(pair), "the scheduler exceeded the bound")
            self.release(pair)
        self.assertEqual(process.wait(timeout=5), 1, "job failures must fail the stage")
        self.assertEqual(len((self.root / "first-wait").read_text().splitlines()), 2,
                         "the scheduler exceeded the bound")
        run, = (self.root / "build/fuzz").glob("run.*")
        log = self.log.read_text()
        for t in TARGETS:
            self.assertIn(f"--- {t} (60s)", log)
            self.assertEqual((run / t / "artifact").read_text(), t)
            self.assertEqual((run / t / "output.log").read_text(), f"dummy output for {t}\n")
        self.assertIn(f"{TARGETS[0]} exited 17", log)
        self.assertIn(f"{TARGETS[-1]} exited 17", log)
        self.assertEqual(log.count("new inputs (not committed): 1"), 4)

    def test_serial_jobs_complete_in_order(self):
        process = self.start(jobs=1)
        for t in TARGETS:
            self.wait_for_jobs(process, [t])
            self.assertEqual(self.active_jobs(), {t}, "serial mode launched more than one job")
            self.release([t])
        self.assertEqual(process.wait(timeout=5), 0)
        self.assertEqual(len((self.root / "first-wait").read_text().splitlines()), 1,
                         "serial mode launched more than one job")
        log = self.log.read_text()
        self.assertEqual(log.count("new inputs (not committed): 1"), 6)
        self.assertEqual([line.split()[1] for line in log.splitlines() if line.startswith("--- ")],
                         list(TARGETS))

    def test_terminate_stops_and_reaps_running_jobs(self):
        process = self.start(jobs=2)
        pids = self.wait_for_jobs(process, TARGETS[:2])
        process.terminate()
        self.assertEqual(process.wait(timeout=5), 143)
        self.assertEqual(self.active_jobs(), set(TARGETS[:2]))
        for pid in pids:
            with self.assertRaises(ProcessLookupError):
                os.kill(pid, 0)

    def test_missing_executable_fails_before_any_job_starts(self):
        (self.root / f"build/fuzz/fuzz/od_fuzz_{TARGETS[-1]}").unlink()
        process = self.start(jobs=2)
        self.assertEqual(process.wait(timeout=5), 1)
        self.assertEqual(self.active_jobs(), set())
        self.assertIn(f"od_fuzz_{TARGETS[-1]} was not built", self.log.read_text())


if __name__ == "__main__":
    unittest.main()
