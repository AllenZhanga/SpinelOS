#!/usr/bin/env python3
"""Observe bytes received by a real Spinel Terminal PTY in an isolated test."""

import argparse
import os
from pathlib import Path
import selectors
import socket
import termios
import tty


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", required=True)
    args = parser.parse_args()
    os.umask(0o077)
    original = termios.tcgetattr(0)
    tty.setraw(0)
    captured = bytearray()
    running = True
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(args.socket)
    server.listen(4)
    selector = selectors.DefaultSelector()
    selector.register(0, selectors.EVENT_READ)
    selector.register(server, selectors.EVENT_READ)
    os.write(1, "Spinel Terminal · 输入法 PTY 测试\r\n".encode())
    try:
        while running:
            for key, _ in selector.select(timeout=5):
                if key.fileobj == 0:
                    data = os.read(0, 65536)
                    if not data:
                        return
                    captured.extend(data)
                    if len(captured) > 32768:
                        raise RuntimeError("terminal fixture exceeded its input bound")
                else:
                    connection, _ = server.accept()
                    with connection:
                        connection.settimeout(1)
                        command = connection.recv(1024).strip()
                        response = "OK"
                        if command == b"ready":
                            response = "1"
                        elif command == b"text":
                            response = captured.hex()
                        elif command == b"clear":
                            captured.clear()
                        elif command == b"clipboard":
                            tty.setraw(0)
                            captured.clear()
                            # Reset screen and scrollback so selection has a stable payload.
                            os.write(1, "\x1bcSpinel clipboard 中文".encode())
                        elif command == b"canonical":
                            mode = termios.tcgetattr(0)
                            mode[0] |= termios.ICRNL | 0x4000  # Linux IUTF8: erase a whole UTF-8 character.
                            mode[3] |= termios.ICANON | termios.ECHO | termios.ECHOE
                            mode[6][termios.VERASE] = b"\x7f"
                            termios.tcsetattr(0, termios.TCSANOW, mode)
                            captured.clear()
                        elif command == b"quit":
                            running = False
                        else:
                            response = "ERROR"
                        connection.sendall(response.encode() + b"\n")
    finally:
        termios.tcsetattr(0, termios.TCSANOW, original)
        selector.close()
        server.close()
        Path(args.socket).unlink(missing_ok=True)


if __name__ == "__main__":
    main()
