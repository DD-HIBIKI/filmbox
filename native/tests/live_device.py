"""Run on an idle Cardputer Zero with camera and display. Uses a disposable HOME."""
import http.client
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


def check(binary, home, wide):
    fifo = home / "keys"
    os.mkfifo(fifo)
    token = home / ".config/filmbox/share_token"
    token.parent.mkdir(parents=True)
    settings = dict(view_framing="wide" if wide else "full43", sound=False,
                    filter="NORMAL" if wide else "LUT:fuji_classic_chrome")
    (token.parent / "settings.json").write_text(json.dumps(settings))
    env = dict(os.environ, HOME=str(home), FILMBOX_NO_DIRECT="1")
    env.pop("FILMBOX_SHARE_TOKEN", None)
    env.pop("FILMBOX_DUMP_HDR_RAW", None)
    log = home / "log"
    with open(fifo, "r+b", buffering=0) as keys, open(home / "stdout", "wb") as out:
        proc = subprocess.Popen([binary, "--keyboard", fifo, "--log", log, "--wifi-port", "18765",
                                 "--seconds", "100"], env=env, stdout=out, stderr=out)

        def press(code, delay=.25, value=1):
            keys.write(struct.pack("llHHi", 0, 0, 1, code, value))
            time.sleep(delay)
            assert proc.poll() is None

        def request(path, status=200, body=None, key=None):
            client = http.client.HTTPConnection("127.0.0.1", 18765, timeout=6)
            client.request("GET" if body is None else "POST", path, body=body,
                           headers={"Cookie": "fb_key=" + (key if key is not None else secret)})
            response = client.getresponse()
            assert response.status == status, (path.split("?")[0], response.status)
            return response

        def counts():
            root = Path("/proc") / str(proc.pid)
            return tuple(len(list((root / sub).iterdir())) for sub in ("fd", "task"))

        def frame(stream, *, get_notice=False):
            assert stream.readline() == b"--frame\r\n"
            headers = http.client.parse_headers(stream)
            assert headers["Content-Type"] == "image/jpeg"
            assert headers["X-FilmBox-State"] in ("ready", "saving")
            length = int(headers["Content-Length"])
            jpg = stream.read(length)
            assert jpg[:2] == b"\xff\xd8" and jpg[-2:] == b"\xff\xd9"
            assert stream.readline() == b"\r\n"
            return headers.get("X-FilmBox-Notice", "") if get_notice else jpg

        try:
            time.sleep(2)
            press(17)
            secret = token.read_text()
            assert token.stat().st_mode & 0o777 == 0o600
            request("/live.jpg", 503).read()
            request("/live.mjpg", 403, key="invalid").read()
            press(38)
            if "--controls-only" in sys.argv:
                with request("/live.mjpg?fps=15") as stream:
                    def expect(label):
                        for _ in range(12):
                            if frame(stream, get_notice=True) == label:
                                return
                        raise AssertionError(label)

                    expect("")
                    press(25, .1)  # P
                    expect("EV +0.3")
                    press(25, .1, value=2)  # EV autorepeat
                    expect("EV +0.7")
                    press(48, .1)  # B, daylight
                    expect("WB DAYLIGHT")
                    press(44, .1)  # Z, 1.5x
                    expect("ZOOM 1.5X")
                    press(34, .1)  # G must not enter the gallery
                    for _ in range(24):
                        frame(stream)
                    saved = json.loads((token.parent / "settings.json").read_text())
                    assert abs(saved["ev"] - 2 / 3) < .01
                    assert saved["wb_mode"] == 1 and saved["zoom"] == 1.5
                    press(24, .1)  # O
                    expect("EV +0.3")
                    for _ in range(24):
                        frame(stream)
                    saved = json.loads((token.parent / "settings.json").read_text())
                    assert abs(saved["ev"] - 1 / 3) < .01
                    expect("")
                    press(49, .1)  # N, reset
                    expect("NORMAL")
                    press(32, .1)  # D, first installed LUT
                    for _ in range(12):
                        label = frame(stream, get_notice=True)
                        if label and label != "NORMAL":
                            break
                    assert label and label != "NORMAL"
                    press(30, .1)  # A, back to normal
                    expect("NORMAL")
                    print("LIVE hints, expiry, EV repeat, WB, zoom, LUT and MJPEG OK", wide)
                return
            pic = request("/live.jpg?key=" + secret, key="").read()
            h, w = struct.unpack_from(">HH", pic, pic.index(b"\xff\xc0") + 5)
            print("snapshot", w, h, len(pic))
            assert (w, h) == (320 if wide else 226, 170)
            for rot in (90, 270):
                portrait = request(f"/live.jpg?fit=135x240&rot={rot}").read()
                assert struct.unpack_from(">HH", portrait, portrait.index(b"\xff\xc0") + 5) == (240, 135)
            stream = request("/live.mjpg?fps=15&q=72")
            other = request("/live.mjpg?fps=1")
            request("/live.mjpg", 503).read()
            start = time.monotonic()
            request("/api/files").read()
            print("concurrent manifest ms", round(1000 * (time.monotonic() - start), 2))
            other.close()
            if not wide:
                start = time.monotonic()
                for _ in range(150):
                    frame(stream)
                elapsed = time.monotonic() - start
                print("150 frames seconds", round(elapsed, 3))
                assert 9 < elapsed < 11
                press(7, .15)
                request("/shoot", 409, body=b"").read()
                frames = [frame(stream) for _ in range(120)]
                assert len(set(frames)) > 5 and frames[-1] != frames[45]
                print("capture unique frames", len(set(frames)))
                rel = json.loads(request("/api/files").read())["files"][0]["rel"]
                for path in ["/", "/file/" + rel, "/thumb/" + rel]:
                    assert request(path).read()
                cube = Path("/usr/share/filmbox/luts/fuji_acros.cube").read_bytes()
                request("/upload-lut?name=live_test.cube", body=cube).read()
                request("/delete-lut?name=live_test.cube", body=b"1").read()
                print("gallery, files, thumb and LUT POST OK")
            press(1, .6)
            stream.close()
            base = counts()
            for _ in range(1 if wide else 10):
                press(17)
                assert token.read_text() == secret
                press(38)
                with request("/live.mjpg") as stream:
                    frame(stream)
                    press(1, .4)
            print("fd/tasks", base, counts())
            assert counts() == base
            assert secret not in log.read_text()
        except Exception:
            print((home / "stdout").read_text(errors="replace")[-1200:])
            raise
        finally:
            proc.terminate()
            proc.wait(timeout=10)
            if log.exists():
                for line in log.read_text().splitlines():
                    if any(k in line for k in ("enc_ms=", "draw_fps=", "DISPLAY_FPS", "total_ms=", "[ERR]")):
                        print(line[:550])


if __name__ == "__main__":
    for mode in (False, True):
        with tempfile.TemporaryDirectory() as tmp:
            check(sys.argv[1], Path(tmp), mode)
