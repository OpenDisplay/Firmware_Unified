"""Run the preflighted fuzz targets from check-fuzz.sh in isolated process groups."""

import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def main(directory, bin_dir, seconds, limit, targets):
    run = Path(tempfile.mkdtemp(prefix="run.", dir=directory))
    running = {}
    failures = []
    interrupted = 0

    # A signal can arrive between spawning a worker and recording its process group.
    def cancel(signum, frame):
        nonlocal interrupted
        interrupted = 128 + signum

    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, cancel)

    try:
        while (targets or running) and not interrupted:
            while targets and len(running) < limit and not interrupted:
                target = targets.pop(0)
                corpus = "config_drive" if target == "config_drive_candidates" else target
                work = run / target
                work.mkdir()
                scratch = directory / "new-corpus" / target
                scratch.mkdir(parents=True, exist_ok=True)
                with (work / "output.log").open("wb") as log:
                    running[target] = subprocess.Popen(
                        [bin_dir / f"od_fuzz_{target}", f"-max_total_time={seconds}",
                         "-runs=2000000", "-print_final_stats=1", scratch,
                         Path.cwd() / "tests/fuzz/corpus" / corpus],
                        cwd=work, stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
                        env=dict(os.environ, UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"),
                    )

            for target, worker in list(running.items()):
                rc = worker.poll()
                if rc is None:
                    continue
                del running[target]
                path = run / target / "output.log"
                print(f"--- {target} ({seconds}s)", flush=True)
                with path.open("rb") as log:
                    shutil.copyfileobj(log, sys.stdout.buffer)
                if rc:
                    failures.append(f"{target} exited {rc} ({path})")
                else:
                    scratch = directory / "new-corpus" / target
                    count = sum(p.is_file() for p in scratch.rglob("*"))
                    print(f"    new inputs (not committed): {count}")
            if running:
                time.sleep(0.02)
    finally:
        for worker in running.values():
            try:
                os.killpg(worker.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        for worker in running.values():
            worker.wait()

    if interrupted:
        print(f"fuzz jobs interrupted (logs under {run})")
        return interrupted
    for failure in failures:
        print(failure)
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], int(sys.argv[4]), sys.argv[5:]))
