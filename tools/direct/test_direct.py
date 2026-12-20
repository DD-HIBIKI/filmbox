"""Offline checks for the camera helper. Do not change the host network."""
import unittest
from unittest.mock import patch

import direct


class DirectTests(unittest.TestCase):
    def test_only_previously_joined_visible_auto_wifi(self):
        saved = f"""a:802-11-wireless:yes:0:60
b:802-11-wireless:yes:0:80
c:802-11-wireless:no:1:99
d:802-11-wireless:yes:1:0
e:802-3-ethernet:yes:1:90
f:802-11-wireless:yes:1:50
{direct.PROFILE}:802-11-wireless:yes:9:999
{direct.PAIR_PROFILE}:802-11-wireless:yes:9:999"""
        self.assertEqual(direct.preferred(saved, f"a | A\nb | B\nc\nd\ne\n{direct.PROFILE}\n{direct.PAIR_PROFILE}"), "b")
        self.assertEqual(direct.preferred(saved, "a\nb\nf"), "f")
        self.assertIsNone(direct.preferred(saved, f"c\nd\ne\n{direct.PROFILE}\n{direct.PAIR_PROFILE}"))

    @patch("direct.read_command", return_value=None)
    @patch("direct.nm")
    def test_legacy_never_preempt_lan(self, nm, _cmd):
        nm.side_effect = ["home", "100 (connected)", "home"]
        direct.serve()
        direct.stop()
        self.assertTrue(all(c.args[0] == "-g" for c in nm.call_args_list))

    @patch("direct.read_command", return_value=None)
    @patch("direct.held", return_value=True)
    @patch("direct.nm")
    def test_legacy_home_join_during_grace_period(self, nm, held, _cmd):
        nm.side_effect = ["--", "30 (disconnected)", "70 (getting IP configuration)"]
        direct.serve()
        held.assert_called_once_with(3)
        self.assertTrue(all(c.args[0] == "-g" for c in nm.call_args_list))

    @patch("direct.read_command", return_value=None)
    @patch("direct.held", side_effect=[True, True, False])
    @patch("direct.nm")
    def test_legacy_offline_activation(self, nm, held, _cmd):
        nm.side_effect = ["--", "30", "30", "OK"]
        direct.serve()
        nm.assert_called_with("connection", "up", "uuid", direct.PROFILE, "ifname", "wlan0")

    @patch("direct.send_line")
    @patch("direct.read_command", side_effect=["direct", "EOF"])
    @patch("direct.nm")
    def test_direct_command_starts_ap_even_when_on_lan(self, nm, _cmd, send_line):
        nm.side_effect = ["100 (connected)", "home-uuid", "OK"]
        direct.serve()
        nm.assert_called_with("connection", "up", "uuid", direct.PROFILE, "ifname", "wlan0")
        send_line.assert_called_with("OK")

    @patch("direct.send_line")
    @patch("direct.read_command", side_effect=["direct"])
    @patch("direct.nm")
    def test_direct_command_respects_radio_off(self, nm, _cmd, send_line):
        nm.side_effect = ["20 (unavailable)"]
        direct.serve()
        send_line.assert_called_with("ERR radio_off")
        self.assertTrue(all(c.args[0] == "-g" for c in nm.call_args_list))

    @patch("direct.read_direct_pair", return_value=("FilmBox-a1b2c3d4", "0123456789abcdef0123456789abcdef"))
    @patch("direct.send_line")
    @patch("direct.read_command", side_effect=["pair", "direct", "EOF"])
    @patch("direct.nm")
    def test_pair_command_and_inplace_upgrade_to_direct(self, nm, _cmd, send_line, _pair):
        nm.side_effect = ["100 (connected)", "home-uuid", "OK", direct.PAIR_PROFILE, "OK"]
        direct.serve()
        nm.assert_any_call("connection", "up", "uuid", direct.PAIR_PROFILE, "ifname", "wlan0")
        nm.assert_any_call("connection", "up", "uuid", direct.PROFILE, "ifname", "wlan0")
        send_line.assert_any_call("PAIR FilmBox-a1b2c3d4 0123456789abcdef0123456789abcdef")
        send_line.assert_any_call("OK")

    @patch("direct.nm")
    def test_stop_tears_down_pair_profile(self, nm):
        nm.side_effect = [direct.PAIR_PROFILE, "OK", "OK", "100 (connected)"]
        direct.stop()
        nm.assert_any_call("connection", "down", "uuid", direct.PAIR_PROFILE)


if __name__ == "__main__":
    unittest.main()
