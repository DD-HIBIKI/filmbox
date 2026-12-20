"""Provision one CPZ and StickS3 via SSH and USB without displaying the AP key."""
import argparse
import configparser
import getpass
from pathlib import Path
import re
import subprocess
import time

import serial


def provision(port, host, password, address=None):
    options = ["-o", f"Hostname={address}"] if address else []
    proc = subprocess.run(
        ["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6", *options, host,
         "sudo -S -p '' cat /etc/NetworkManager/system-connections/filmbox-direct.nmconnection"],
        input=password + b"\n", stdout=subprocess.PIPE, check=True, timeout=15)
    config = configparser.ConfigParser(interpolation=None)
    config.read_string(proc.stdout.decode())
    ssid = config["wifi"]["ssid"]
    key = config["wifi-security"]["psk"]
    if not re.fullmatch(r"FilmBox-[0-9a-f]{8}", ssid) or not re.fullmatch(r"[\w-]{32}", key, re.ASCII):
        raise SystemExit("Unexpected camera AP configuration")
    link = serial.Serial(port=None, baudrate=115200, timeout=.2)
    link.dtr = link.rts = False
    link.port = port
    link.open()
    with link:
        for _ in range(12):
            link.write(b"\nVF STATUS\n")
            deadline = time.monotonic() + 1
            while time.monotonic() < deadline:
                line = link.readline()
                if b"[VF] active=1" in line:
                    raise SystemExit("Exit the viewfinder before pairing")
                if b"[VF] active=0" in line and b"configured=" in line:
                    link.write(f"VF DIRECT {ssid} {key}\n".encode("ascii"))
                    until = time.monotonic() + 3
                    while time.monotonic() < until:
                        if b"[VF] direct config saved" in link.readline():
                            print("StickS3 paired with", ssid)
                            return
                    raise SystemExit("No acknowledgement from StickS3")
    raise SystemExit("No compatible StickS3 firmware on this port")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("host", help="SSH alias or user@camera")
    parser.add_argument("--password-file", type=Path)
    parser.add_argument("--address", help="Override the SSH alias's hostname")
    args = parser.parse_args()
    password = (args.password_file.read_bytes().rstrip(b"\r\n") if args.password_file else
                getpass.getpass("Camera sudo password: ").encode())
    provision(args.port, args.host, password, args.address)
