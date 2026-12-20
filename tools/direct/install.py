"""Run once as root on the Cardputer Zero. No saved LAN profiles are edited."""
import configparser
import os
from pathlib import Path
import secrets
import subprocess

HERE = Path(__file__).resolve().parent
KEYFILE = Path("/etc/NetworkManager/system-connections/filmbox-direct.nmconnection")
PAIR_KEYFILE = Path("/etc/NetworkManager/system-connections/filmbox-pair.nmconnection")
PAIR_PSK = "FilmBox-Pair-Bootstrap"


def _read_direct_ssid() -> str:
    cfg = configparser.ConfigParser(interpolation=None)
    cfg.read(KEYFILE)
    return cfg["wifi"]["ssid"].strip()


def install():
    if os.geteuid():
        raise SystemExit("Run as root on the CPZ")
    os.umask(0o077)
    if not KEYFILE.exists():
        # A distinct random pair per camera. Never ship permanent credentials in firmware.
        with KEYFILE.open("x") as f:
            f.write(f"""[connection]
id=filmbox-direct
uuid=72bc1004-26eb-4c20-ba94-72117a98b216
type=wifi
interface-name=wlan0
autoconnect=false

[wifi]
mode=ap
band=bg
channel=6
ssid=FilmBox-{secrets.token_hex(4)}

[wifi-security]
key-mgmt=wpa-psk
proto=rsn;
pairwise=ccmp;
group=ccmp;
psk={secrets.token_urlsafe(24)}

[ipv4]
method=manual
address1=10.77.53.1/24
never-default=true

[ipv6]
method=disabled
""")

    direct_ssid = _read_direct_ssid()
    suffix = direct_ssid[-4:] if len(direct_ssid) >= 4 else secrets.token_hex(2)
    pair_body = f"""[connection]
id=filmbox-pair
uuid=72bc1004-26eb-4c20-ba94-72117a98b217
type=wifi
interface-name=wlan0
autoconnect=false

[wifi]
mode=ap
band=bg
channel=6
ssid=FilmBox-PAIR-{suffix}

[wifi-security]
key-mgmt=wpa-psk
proto=rsn;
pairwise=ccmp;
group=ccmp;
psk={PAIR_PSK}

[ipv4]
method=manual
address1=10.77.54.1/24
never-default=true

[ipv6]
method=disabled
"""
    PAIR_KEYFILE.write_text(pair_body)
    os.chmod(PAIR_KEYFILE, 0o600)

    subprocess.run(["nmcli", "connection", "load", KEYFILE], check=True)
    subprocess.run(["nmcli", "connection", "load", PAIR_KEYFILE], check=True)
    for name, folder in [("direct.py", "/usr/local/lib/filmbox"),
                         ("filmbox-direct.socket", "/etc/systemd/system"),
                         ("filmbox-direct@.service", "/etc/systemd/system")]:
        subprocess.run(["install", "-D", "-m", "0644", HERE / name, Path(folder) / name], check=True)
    subprocess.run(["systemctl", "daemon-reload"], check=True)
    subprocess.run(["systemctl", "enable", "--now", "filmbox-direct.socket"], check=True)


if __name__ == "__main__":
    install()
