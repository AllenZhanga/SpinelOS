#!/usr/bin/env python3
"""Exercise rollback with private fake backends; never signal desktop services."""
import os
from pathlib import Path
import signal
import select
import subprocess
import sys
import tempfile
import time

script = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix="spinel-ime-trial-test-") as temporary:
    root = Path(temporary)
    prefix = root / "prefix with spaces"
    binaries = prefix / "bin"
    binaries.mkdir(parents=True)
    dictionary = root / "dictionary.spindict"
    dictionary.touch()
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    events, ready, stop = [root / name for name in ("events", "ready", "stop")]
    env = dict(os.environ, HOME=str(root), XDG_RUNTIME_DIR=str(runtime),
               SPINEL_IME_PREFIX=str(prefix), SPINEL_IME_DICTIONARY=str(dictionary),
               PATH=str(binaries) + ":/usr/bin:/bin", TRIAL_TEST_ROOT=str(root))
    worker = '''#!/usr/bin/python3
import os, signal, sys, time
from pathlib import Path
root=Path(os.environ["TRIAL_TEST_ROOT"])
def event(value):
    with (root/"events").open("a") as output: output.write(value+"\\n")
if "--check-environment" in sys.argv: sys.exit(0)
assert "--supervise" in sys.argv
event("worker-start")
if os.environ.get("TRIAL_TEST_FAIL"): sys.exit(1)
time.sleep(float(os.environ.get("TRIAL_TEST_DELAY", "0")))
(root/"ready").touch()
def terminate(*args): (root/"stop").touch()
signal.signal(signal.SIGTERM, terminate)
while not (root/"stop").exists(): time.sleep(.01)
(root/"ready").unlink(missing_ok=True)
event("worker-stop")
'''
    for name, source in {
        "spinel-ime": worker,
        "spinel-ime-ctl": '#!/bin/sh\ntest -f "$TRIAL_TEST_ROOT/ready"\n',
        "spinel-ime-query": '#!/bin/sh\nexit 0\n',
        "pgrep": '#!/bin/sh\nexit 0\n',
        "id": '#!/bin/sh\ntest "$1" = -u || exit 1\nprintf "%s\\n" "${TRIAL_TEST_UID:-1000}"\n',
        "fcitx5-remote": '#!/bin/sh\necho old-stop >> "$TRIAL_TEST_ROOT/events"\n',
        "fcitx5": '#!/bin/sh\necho old-restore >> "$TRIAL_TEST_ROOT/events"\n',
    }.items():
        path = binaries / name
        path.write_text(source)
        path.chmod(0o700)

    def reset():
        for path in (events, ready, stop): path.unlink(missing_ok=True)

    def wait_ready():
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if ready.exists(): return
            time.sleep(.01)
        raise AssertionError("private trial worker did not start")

    for terminate, delay in ((False, "0"), (True, "0"), (False, "5.5")):
        reset()
        process = subprocess.Popen(["/bin/sh", script, "--from-fcitx"], env=dict(env, TRIAL_TEST_DELAY=delay),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
        try:
            wait_ready()
            assert select.select([process.stdout], [], [], 5)[0], "trial did not report readiness"
            assert b"trial is running" in process.stdout.readline()
            if terminate: process.send_signal(signal.SIGTERM)
            else: stop.touch()
            stdout, stderr = process.communicate(timeout=5)
            assert process.returncode == (143 if terminate else 0), (stdout, stderr)
            assert events.read_text().splitlines() == ["old-stop", "worker-start", "worker-stop", "old-restore"]
        finally:
            if process.poll() is None: os.killpg(process.pid, signal.SIGKILL); process.wait()

    reset()
    result = subprocess.run(["/bin/sh", script, "--from-fcitx"], env=dict(env, TRIAL_TEST_FAIL="1"), capture_output=True, timeout=5)
    assert result.returncode == 1
    assert events.read_text().splitlines() == ["old-stop", "worker-start", "old-restore"]
    reset()
    ready.touch()
    result = subprocess.run(["/bin/sh", script, "--from-fcitx"], env=env, capture_output=True, timeout=5)
    assert result.returncode == 1 and not events.exists(), "trial stopped a backend despite an already running service"
    reset()
    dictionary.unlink()
    result = subprocess.run(["/bin/sh", script, "--from-fcitx"], env=env, capture_output=True, timeout=5)
    assert result.returncode == 1 and not events.exists(), "trial stopped the old backend before validating its dictionary"
    reset()
    result = subprocess.run(["/bin/sh", script, "--from-fcitx"], env=dict(env, TRIAL_TEST_UID="0"), capture_output=True, timeout=5)
    assert result.returncode == 1 and not events.exists(), "trial accepted root or changed a backend before rejecting it"
print("Trial stop, signal handling, failed-start restoration and preflight checks passed")
