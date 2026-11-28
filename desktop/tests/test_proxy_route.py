#!/usr/bin/env python3
"""Exercise the installed route operations in an isolated user/network namespace."""
import argparse
import fcntl
import json
import os
import signal
import struct
import subprocess
import sys
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--unshare", default="unshare")
    parser.add_argument("--inside", action="store_true")
    parser.add_argument("--parent-net")
    args = parser.parse_args()
    net_namespace = os.readlink(f"/proc/{os.getpid()}/ns/net")
    if not args.inside:
        command = [args.unshare, "--user", "--map-root-user", "--net", sys.executable,
                   __file__, "--inside", "--binary", args.binary,
                   "--parent-net", net_namespace]
        result = subprocess.run(command, capture_output=True, text=True)
        print(result.stdout, end="")
        print(result.stderr, end="", file=sys.stderr)
        if result.returncode and result.stderr.startswith("unshare:") and (
                "Operation not permitted" in result.stderr or "Permission denied" in result.stderr):
            print("SKIP: user/network namespaces are unavailable")
            return 77
        return result.returncode

    assert net_namespace != args.parent_net, "Network namespace was not isolated"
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
    watcher = subprocess.Popen([args.binary, "--watch"])
    try:
        run(ip, "link", "set", "spinel-test-tun", "down")
        wait_for(lambda: not own_routes())
        run(ip, "link", "set", "spinel-test-tun", "up")
        # Linux removes routes when the device goes down; the provider restores
        # its private table while the guard restores only its own main route.
        run(ip, "route", "replace", "default", "via", "198.18.0.2", "dev", "spinel-test-tun", "table", "2022")
        wait_for(lambda: len(own_routes()) == 1)
        watcher.send_signal(signal.SIGTERM)
        assert watcher.wait(timeout=8) == 0
        assert not own_routes()
        assert "203.0.113.0/24" in run(ip, "route", "show", "table", "main")
        assert "default via 198.18.0.2" in run(ip, "route", "show", "table", "2022")
    finally:
        if watcher.poll() is None:
            watcher.kill()
            watcher.wait()
        os.close(fd)
    print("Fake-IP routing, idempotency, provider restart, cleanup and direct/LAN routes passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
