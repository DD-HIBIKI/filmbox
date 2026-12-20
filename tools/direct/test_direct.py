"""Offline checks for the camera helper. Do not change the host network."""
import unittest
from unittest.mock import patch

import direct


class DirectTests(unittest.TestCase):
    def test_only_previously_joined_visible_auto_wifi(self):
        saved = """a:802-11-wireless:yes:0:60
b:802-11-wireless:yes:0:80
c:802-11-wireless:no:1:99
d:802-11-wireless:yes:1:0
e:802-3-ethernet:yes:1:90
f:802-11-wireless:yes:1:50"""
        self.assertEqual(direct.preferred(saved, "a | A\nb | B\nc\nd\ne"), "b")
        self.assertEqual(direct.preferred(saved, "a\nb\nf"), "f")
        self.assertIsNone(direct.preferred(saved, "c\nd\ne"))

    @patch("direct.nm")
    def test_never_preempt_lan(self, nm):
        nm.side_effect = ["home", "100 (connected)", "home"]
        direct.serve()
        direct.stop()
        self.assertTrue(all(c.args[0] == "-g" for c in nm.call_args_list))

    @patch("direct.held", return_value=True)
    @patch("direct.nm")
    def test_home_join_during_grace_period(self, nm, held):
        nm.side_effect = ["--", "30 (disconnected)", "70 (getting IP configuration)"]
        direct.serve()
        held.assert_called_once_with(3)
        self.assertTrue(all(c.args[0] == "-g" for c in nm.call_args_list))

    @patch("direct.held", side_effect=[True, True, False])
    @patch("direct.nm")
    def test_offline_activation(self, nm, held):
        nm.side_effect = ["--", "30", "30", "OK"]
        direct.serve()
        nm.assert_called_with("connection", "up", "uuid", direct.PROFILE, "ifname", "wlan0")


if __name__ == "__main__":
    unittest.main()
