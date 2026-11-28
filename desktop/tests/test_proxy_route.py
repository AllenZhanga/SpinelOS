#!/usr/bin/env python3
"""Exercise the installed route operations in an isolated user/network namespace."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import signal
import shutil
import struct
import subprocess
import sys
import tempfile
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--unshare", default="unshare")
    parser.add_argument("--inside", action="store_true")
    parser.add_argument("--parent-net")
    parser.add_argument("--parent-mount")
    args = parser.parse_args()
    net_namespace = os.readlink(f"/proc/{os.getpid()}/ns/net")
    if not args.inside:
        command = [args.unshare, "--user", "--map-root-user", "--net", "--mount", "--propagation", "private", sys.executable,
                   __file__, "--inside", "--binary", args.binary,
                   "--parent-net", net_namespace, "--parent-mount", os.readlink("/proc/self/ns/mnt")]
        result = subprocess.run(command, capture_output=True, text=True)
        print(result.stdout, end="")
        print(result.stderr, end="", file=sys.stderr)
        if result.returncode and result.stderr.startswith("unshare:") and (
                "Operation not permitted" in result.stderr or "Permission denied" in result.stderr):
            print("SKIP: user/network namespaces are unavailable")
            return 77
        return result.returncode

    assert args.parent_net and net_namespace != args.parent_net, "Network namespace was not isolated"
    assert args.parent_mount and os.readlink("/proc/self/ns/mnt") != args.parent_mount, "Mount namespace was not isolated"
    ip = "/usr/bin/ip"

    def run(*command):
        return subprocess.check_output(command, text=True)

    def own_routes():
        return json.loads(run(ip, "-j", "-4", "route", "show", "proto", "242", "table", "main"))

    def wait_for(predicate):
        deadline = time.monotonic() + 8
        while not predicate():
            if time.monotonic() > deadline:
                raise AssertionError("Routing reconciliation timed out")
            time.sleep(0.1)

    run(args.binary)
    fd = os.open("/dev/net/tun", os.O_RDWR)
    fcntl.ioctl(fd, 0x400454CA, struct.pack("16sH22x", b"spinel-test-tun", 0x1001))
    run(ip, "address", "add", "198.18.0.1/30", "dev", "spinel-test-tun")
    run(ip, "link", "set", "spinel-test-tun", "up")
    run(ip, "link", "add", "test-uplink", "type", "dummy")
    run(ip, "link", "set", "test-uplink", "up")
    run(ip, "address", "add", "192.0.2.10/24", "dev", "test-uplink")
    run(ip, "route", "add", "default", "via", "192.0.2.1", "dev", "test-uplink")
    run(ip, "route", "add", "default", "via", "198.18.0.2", "dev", "spinel-test-tun", "table", "2022")
    assert "dev test-uplink" in run(ip, "route", "get", "198.18.0.154")
    run(args.binary)
    assert "dev spinel-test-tun" in run(ip, "route", "get", "198.18.0.154")
    assert "dev test-uplink" in run(ip, "route", "get", "8.8.8.8")
    assert "dev test-uplink" in run(ip, "route", "get", "192.0.2.1")
    assert len(own_routes()) == 1
    run(args.binary)
    assert len(own_routes()) == 1
    run(ip, "route", "add", "203.0.113.0/24", "dev", "test-uplink", "proto", "static")
    # Bind a private fault injector over ip only inside this mount namespace.
    # Keep a real copy for successful queries; no production test switch needed.
    temporary = tempfile.TemporaryDirectory(prefix="spinel-proxy-route-")
    root = Path(temporary.name)
    real_ip, wrapper, fault, hits = [root / name for name in ("ip.real", "ip.wrapper", "fail", "hits")]
    shutil.copy2(ip, real_ip)
    wrapper.write_text(f'''#!{sys.executable}
import os, sys
from pathlib import Path
if sys.argv[1:] == ["-d", "-o", "link", "show", "up", "type", "tun"]:
    failing = Path({str(fault)!r}).exists()
    with open({str(hits)!r}, "a") as output: output.write("failed\\n" if failing else "ok\\n")
    if failing: sys.exit(1)
os.execv({str(real_ip)!r}, [{str(real_ip)!r}, *sys.argv[1:]])
''')
    wrapper.chmod(0o755)
    run("mount", "--bind", str(wrapper), ip)
    watcher = subprocess.Popen([args.binary, "--watch"])
    try:
        # Delete the owned route after the subscription/initial snapshot. An
        # external route change must trigger repair without a link transition.
        time.sleep(0.3)
        run(ip, "route", "del", "198.18.0.0/16", "dev", "spinel-test-tun", "proto", "242")
        wait_for(lambda: len(own_routes()) == 1)

        def child_work():
            assert watcher.poll() is None, "route monitor unexpectedly exited"
            # Child page faults count even very short ip queries, which a
            # snapshot of /proc/.../children could miss. Add child CPU ticks.
            fields = Path(f"/proc/{watcher.pid}/stat").read_text().rsplit(") ", 1)[1].split()
            return tuple(fields[index] for index in (8, 13, 14))

        time.sleep(0.3)  # allow the guard's own route notification to drain
        idle = child_work()
        time.sleep(3.2)  # exceeds the old two-second polling interval
        assert child_work() == idle, "idle watcher still launches periodic child queries"

        hits.unlink()
        fault.touch()
        run(ip, "link", "set", "test-uplink", "alias", "query-failure")
        wait_for(hits.exists)
        time.sleep(0.2)
        assert len(own_routes()) == 1, "failed tunnel query incorrectly removed the managed route"
        fault.unlink()
        # Retry without another network event: a failed snapshot must recover
        # on its own, even though healthy operation has no periodic timer.
        hits.unlink()
        wait_for(lambda: hits.exists() and "ok" in hits.read_text())
        run(ip, "route", "del", "198.18.0.0/16", "dev", "spinel-test-tun", "proto", "242")
        wait_for(lambda: len(own_routes()) == 1)

        # Address-only changes must update the managed prefix as well.
        run(ip, "address", "del", "198.18.0.1/30", "dev", "spinel-test-tun")
        run(ip, "address", "add", "198.19.0.1/30", "dev", "spinel-test-tun")
        wait_for(lambda: [route["dst"] for route in own_routes()] == ["198.19.0.0/16"])
        run(ip, "address", "del", "198.19.0.1/30", "dev", "spinel-test-tun")
        run(ip, "address", "add", "198.18.0.1/30", "dev", "spinel-test-tun")
        wait_for(lambda: [route["dst"] for route in own_routes()] == ["198.18.0.0/16"])
        run(ip, "link", "set", "spinel-test-tun", "down")
        wait_for(lambda: not own_routes())
        run(ip, "link", "set", "spinel-test-tun", "up")
        # Linux removes routes when the device goes down; the provider restores
        # its private table while the guard restores only its own main route.
        run(ip, "route", "replace", "default", "via", "198.18.0.2", "dev", "spinel-test-tun", "table", "2022")
        wait_for(lambda: len(own_routes()) == 1)
        watcher.send_signal(signal.SIGTERM)
        assert watcher.wait(timeout=2) == 0
        assert not own_routes()
        assert "203.0.113.0/24" in run(ip, "route", "show", "table", "main")
        assert "default via 198.18.0.2" in run(ip, "route", "show", "table", "2022")
    finally:
        if watcher.poll() is None:
            watcher.kill()
            watcher.wait()
        run("umount", ip)
        temporary.cleanup()
        os.close(fd)
    print("Fake-IP events, idle quiescence, query failure recovery, cleanup and direct/LAN routes passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
