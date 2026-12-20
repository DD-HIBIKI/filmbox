"""Privileged, socket-activated helper. A client may only hold or release the AP."""
import select
import subprocess
import sys
import time

PROFILE = "72bc1004-26eb-4c20-ba94-72117a98b216"


def nm(*args):
    result = subprocess.run(["/usr/bin/nmcli", "--wait", "10", *args],
                            capture_output=True, text=True, timeout=14, check=True)
    return result.stdout.strip()


def active():
    return nm("-g", "GENERAL.CON-UUID", "device", "show", "wlan0") == PROFILE


def disconnected():
    # 30 = disconnected. Never preempt a saved network while it is joining,
    # connecting to DHCP or waiting for authentication. Respect radio-off.
    return nm("-g", "GENERAL.STATE", "device", "show", "wlan0").split()[0] == "30"


def held(seconds):
    # EOF, hangup or any data ends this lease. No commands or user input.
    return not select.select([0], [], [], seconds)[0]


def serve():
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
        if (uuid != PROFILE and uuid in visible and kind == "802-11-wireless"
                and auto == "yes" and last.isdigit() and int(last) > 0):
            choices.append((int(priority), int(last), uuid))
    return max(choices)[2] if choices else None


def stop():
    if not active():
        return
    nm("connection", "down", "uuid", PROFILE)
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
