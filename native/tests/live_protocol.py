"""Run python3 live_protocol.py /path/to/live_fixture on a trusted test LAN.

Uses synthetic pixels, ephemeral ports and an isolated HOME. No camera or UI.
"""
import http.client
import os
from pathlib import Path
import re
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import time


def discovery(port, live, gallery):
    query = (struct.pack("!6H", 1729, 0, 1, 0, 0, 0) +
             b"\x08_filmbox\x04_tcp\x05local\0\0\x0c\0\x01")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(.4)
        for _ in range(6):
            sock.sendto(query, ("224.0.0.251", 5353))
            try:
                data = sock.recv(1500)
            except socket.timeout:
                continue
            if struct.pack("!H", port) + b"\x07filmbox" not in data:
                continue
            assert gallery.encode() not in data and b"vf=2" in data
            assert (b"live=1" if live else b"live=0") in data
            match = re.search(rb"\x1ckey=([a-zA-Z0-9_-]{24})", data)
            assert bool(match) == live
            return match[1].decode() if live else None
    raise AssertionError("no matching mDNS response")


def check(binary, previous=None):
    gallery = secrets.token_urlsafe(18)
    with tempfile.TemporaryDirectory() as folder:
        env = dict(os.environ, HOME=folder, FILMBOX_SHARE_TOKEN=gallery)
        proc = subprocess.Popen([binary], cwd=folder, env=env, text=True,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        try:
            port = int(proc.stdout.readline())

            def command(cmd, expect=1):
                print(cmd, file=proc.stdin, flush=True)
                value = int(proc.stdout.readline())
                if expect is not None:
                    assert value == expect, (cmd, value)
                return value

            def request(path, key, status=200):
                conn = http.client.HTTPConnection("127.0.0.1", port, timeout=4)
                method = "POST" if path in ("/shoot", "/upload-lut", "/delete-lut") else "GET"
                conn.request(method, path + ("&" if "?" in path else "?") + "key=" + key)
                response = conn.getresponse()
                assert response.status == status, (path, response.status)
                if key != gallery:
                    assert not response.getheader("Set-Cookie")
                if status == 200 and path.startswith("/live.mjpg"):
                    return response
                response.read()
                conn.close()

            discovery(port, False, gallery)
            request("/live.jpg", gallery, 503)
            command("live")
            token = discovery(port, True, gallery)
            if previous:
                assert previous != token
                request("/live.jpg", previous, 403)
                request("/shoot", previous, 403)
            for path in ["/", "/api/files", "/file/a", "/thumb/a", "/upload-lut", "/delete-lut"]:
                request(path, token, 403)
            request("/api/files", gallery)
            request("/live.jpg", token)
            print("discovery, token rotation and route isolation OK")

            def state(expected):
                for _ in range(10):
                    assert stream.readline() == b"--frame\r\n"
                    headers = http.client.parse_headers(stream)
                    data = stream.read(int(headers["Content-Length"]))
                    assert data.startswith(b"\xff\xd8") and data.endswith(b"\xff\xd9")
                    assert stream.readline() == b"\r\n"
                    if headers["X-FilmBox-State"] == expected:
                        return data
                raise AssertionError(expected)

            with request("/live.mjpg?fit=135x240&rot=90&fps=15", token) as stream:
                preview = state("ready")
                # Simulate the preview stopping during capture. State updates and
                # keepalives must still reach the S3 on the existing connection.
                command("pause")
                command("local")
                request("/shoot", token, 409)
                for _ in range(3):
                    assert state("saving") == preview
                command("finish")
                assert state("ready") == preview
                command("resume")
                request("/shoot", token)
                request("/shoot", token, 409)
                command("local", 0)
                command("remote")
                request("/shoot", token, 409)
                state("saving")
                command("finish")
                command("remote", 0)
                state("ready")
            print("local/remote exclusion and explicit state on identical frames OK")
            time.sleep(.3)
            # A client that stops reading must not occupy both slots forever.
            if not previous:
                sockets = []
                for _ in range(2):
                    s = socket.socket()
                    sockets.append(s)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                    s.connect(("127.0.0.1", port))
                    s.sendall(f"GET /live.mjpg?key={token} HTTP/1.1\r\nHost: localhost\r\n\r\n".encode())
                time.sleep(.2)
                command("viewers", 2)
                request("/live.mjpg", token, 503)
                request("/api/files", gallery)
                time.sleep(2.5)
                command("viewers", 0)
                for s in sockets:
                    s.close()
                with request("/live.mjpg", token) as stream:
                    state("ready")
                print("both stalled slots reclaimed and reconnected OK")
            return token
        finally:
            proc.stdin.close()
            assert proc.wait(timeout=4) == 0


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    check(binary, check(binary))
