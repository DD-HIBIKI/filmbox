"""Privileged, socket-activated helper for FilmBox Direct LIVE & wireless pairing AP."""
import configparser
import os
from pathlib import Path
import select
import subprocess
import sys
import time

PROFILE = "72bc1004-26eb-4c20-ba94-72117a98b216"
PAIR_PROFILE = "72bc1004-26eb-4c20-ba94-72117a98b217"
KEYFILE = Path("/etc/NetworkManager/system-connections/filmbox-direct.nmconnection")
PAIR_MAX_SECONDS = 90


def nm(*args):
    result = subprocess.run(["/usr/bin/nmcli", "--wait", "10", *args],
                            capture_output=True, text=True, timeout=14, check=True)
    return result.stdout.strip()


def active_uuid():
    return nm("-g", "GENERAL.CON-UUID", "device", "show", "wlan0")


def active():
    return active_uuid() == PROFILE


def active_any():
    return active_uuid() in (PROFILE, PAIR_PROFILE)


def wlan_state():
    return nm("-g", "GENERAL.STATE", "device", "show", "wlan0").split()[0]


def disconnected():
    # 30 = disconnected. Never preempt a saved network in legacy offline-only mode.
    return wlan_state() == "30"


def radio_usable():
    # Respect radio-off (20 unavailable) or unmanaged (10).
    return wlan_state() not in ("10", "20")


def read_direct_pair():
    cfg = configparser.ConfigParser(interpolation=None)
    cfg.read(KEYFILE)
    return cfg["wifi"]["ssid"].strip(), cfg["wifi-security"]["psk"].strip()


def held(seconds):
    # EOF, hangup or any data ends this lease (legacy offline mode).
    return not select.select([0], [], [], seconds)[0]


def read_command(timeout):
    """Return None on timeout, 'EOF' on peer close, or stripped command line."""
    if not select.select([0], [], [], timeout)[0]:
        return None
    try:
        chunk = os.read(0, 64)
    except OSError:
        return "EOF"
    if not chunk:
        return "EOF"
    return chunk.decode("ascii", errors="ignore").splitlines()[0].strip().lower()


def send_line(text):
    try:
        os.write(0, (text + "\n").encode("ascii"))
    except OSError:
        pass


def hold_direct():
    while True:
        cmd = read_command(10)
        if cmd == "EOF" or not active():
            return


def serve():
    cmd = read_command(0.25)
    if cmd == "EOF":
        return

    if cmd == "pair":
        if not radio_usable():
            send_line("ERR radio_off")
            return
        try:
            ssid, psk = read_direct_pair()
        except Exception:
            send_line("ERR no_profile")
            return
        if active_uuid() != PAIR_PROFILE:
            nm("connection", "up", "uuid", PAIR_PROFILE, "ifname", "wlan0")
            print("Pairing AP started", flush=True)
        send_line(f"PAIR {ssid} {psk}")
        deadline = time.monotonic() + PAIR_MAX_SECONDS
        while time.monotonic() < deadline:
            nxt = read_command(2.0)
            if nxt == "EOF":
                return
            if nxt == "direct":
                if active_uuid() != PROFILE:
                    nm("connection", "up", "uuid", PROFILE, "ifname", "wlan0")
                    print("Direct AP started (upgraded from pair)", flush=True)
                send_line("OK")
                hold_direct()
                return
            if active_uuid() != PAIR_PROFILE:
                return
        return

    if cmd == "direct":
        if not radio_usable():
            send_line("ERR radio_off")
            return
        if active_uuid() != PROFILE:
            nm("connection", "up", "uuid", PROFILE, "ifname", "wlan0")
            print("Direct AP started", flush=True)
        send_line("OK")
        hold_direct()
        return

    # Legacy silent-socket offline-only mode (no command sent within 250 ms)
    if not active():
        if not disconnected() or not held(3) or not disconnected() or not held(0):
            return
        nm("connection", "up", "uuid", PROFILE, "ifname", "wlan0")
        print("Direct AP started", flush=True)
    while held(10) and active():
        pass


def preferred(saved, available):
    # NetworkManager supplies compatible UUIDs for the current scan results.
    # Never pass SSIDs (which can contain delimiters) to the activation command.
    visible = {line.split(" ", 1)[0] for line in available.splitlines()}
    choices = []
    for line in saved.splitlines():
        uuid, kind, auto, priority, last = line.split(":")
        if (uuid not in (PROFILE, PAIR_PROFILE) and uuid in visible and kind == "802-11-wireless"
                and auto == "yes" and last.isdigit() and int(last) > 0):
            choices.append((int(priority), int(last), uuid))
    return max(choices)[2] if choices else None


def stop():
    cur = active_uuid()
    if cur not in (PROFILE, PAIR_PROFILE):
        return
    nm("connection", "down", "uuid", cur)
    # A previous device disconnect can leave autoactivation blocked. Ask
    # NetworkManager to select only saved networks, never create a new profile.
    nm("device", "set", "wlan0", "autoconnect", "yes")
    if not disconnected():
        return
    try:
        nm("device", "wifi", "rescan", "ifname", "wlan0")
    except subprocess.CalledProcessError:
        pass  # NetworkManager may already be scanning.
    saved = nm("-t", "-f", "UUID,TYPE,AUTOCONNECT,AUTOCONNECT-PRIORITY,TIMESTAMP",
               "connection", "show")
    for _ in range(3):
        time.sleep(1)
        if not disconnected():
            return
        uuid = preferred(saved, nm("-g", "CONNECTIONS.AVAILABLE-CONNECTIONS", "device", "show", "wlan0"))
        if uuid and nm("-g", "802-11-wireless.mode", "connection", "show", "uuid", uuid) == "infrastructure":
            if disconnected():
                nm("connection", "up", "uuid", uuid, "ifname", "wlan0")
                print("Restored saved Wi-Fi", flush=True)
            return


if __name__ == "__main__":
    if sys.argv[1:] == ["stop"]:
        stop()
    elif not sys.argv[1:]:
        serve()
