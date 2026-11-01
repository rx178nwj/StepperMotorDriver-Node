"""COM ポートの選択（FR-USB-51）の試験。

--port で指定する。省略時は VID 0x0483 / PID 0x5740 の COM ポートを自動検出し、
複数見つかった場合は選ばずにエラーとして一覧を表示する。
pyserial の list_ports.comports は偽物に差し替える（実機・実ポートは使わない）。
"""
import argparse
import contextlib
import io
import unittest
from types import SimpleNamespace
from unittest import mock

from nemadbg import cli
from nemadbg import link as linkmod
from nemadbg.link import find_ports

from fakedevice import FakeSerial

VID, PID = 0x0483, 0x5740   # 要求仕様 FR-USB-51


def port(device: str, vid, pid):
    return SimpleNamespace(device=device, vid=vid, pid=pid)


def patch_ports(*ports):
    return mock.patch("serial.tools.list_ports.comports", return_value=list(ports))


def args(port_name=None) -> argparse.Namespace:
    return argparse.Namespace(port=port_name)


class FindPortsTest(unittest.TestCase):
    def test_vid_pid_constants_match_requirement(self) -> None:
        self.assertEqual(linkmod.USB_VID, VID)
        self.assertEqual(linkmod.USB_PID, PID)

    def test_matches_only_vid_pid(self) -> None:
        with patch_ports(port("COM1", 0x1234, 0x5678), port("COM7", VID, PID),
                         port("COM8", VID, 0x5741), port("COM9", 0x0484, PID)):
            self.assertEqual(find_ports(), ["COM7"])

    def test_no_match(self) -> None:
        with patch_ports(port("COM1", 0x1234, 0x5678)):
            self.assertEqual(find_ports(), [])

    def test_no_ports_at_all(self) -> None:
        with patch_ports():
            self.assertEqual(find_ports(), [])

    def test_ports_without_vid_pid_ignored(self) -> None:
        # 標準シリアルポートなど VID/PID を持たないもの（None）は対象外
        with patch_ports(port("COM1", None, None), port("COM2", VID, PID)):
            self.assertEqual(find_ports(), ["COM2"])

    def test_multiple_matches_in_order(self) -> None:
        with patch_ports(port("COM3", VID, PID), port("COM5", VID, PID)):
            self.assertEqual(find_ports(), ["COM3", "COM5"])


class ResolvePortTest(unittest.TestCase):
    def test_explicit_port_skips_detection(self) -> None:
        with mock.patch.object(cli, "find_ports", side_effect=AssertionError("検出しないはず")):
            self.assertEqual(cli.resolve_port(args("COM12")), "COM12")

    def test_explicit_port_wins_over_detected(self) -> None:
        with patch_ports(port("COM3", VID, PID)):
            self.assertEqual(cli.resolve_port(args("COM12")), "COM12")

    def test_autodetect_single(self) -> None:
        with patch_ports(port("COM1", 0x1234, 0x5678), port("COM4", VID, PID)):
            self.assertEqual(cli.resolve_port(args()), "COM4")

    def test_none_found_is_error(self) -> None:
        with patch_ports(port("COM1", 0x1234, 0x5678)):
            with self.assertRaises(cli.CliError) as cm:
                cli.resolve_port(args())
        self.assertIn("--port", str(cm.exception))

    def test_multiple_found_is_error_listing_all(self) -> None:
        with patch_ports(port("COM3", VID, PID), port("COM1", 0x1234, 0x5678), port("COM5", VID, PID)):
            with self.assertRaises(cli.CliError) as cm:
                cli.resolve_port(args())
        msg = str(cm.exception)
        self.assertIn("COM3", msg)
        self.assertIn("COM5", msg)
        self.assertNotIn("COM1", msg)        # 該当しないポートは一覧に出さない
        self.assertIn("--port", msg)


class CliPortTest(unittest.TestCase):
    """main() 経由（default_link_factory）で、選ばれたポートが開かれること"""

    def run_main(self, *argv):
        opened = []

        def fake_open(name):
            opened.append(name)
            return FakeSerial()

        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(cli, "open_serial", fake_open), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli.main(["--timeout", "30", *argv])
        return code, opened, out.getvalue(), err.getvalue()

    def test_port_option_opens_that_port(self) -> None:
        with patch_ports(port("COM3", VID, PID)):
            code, opened, _, _ = self.run_main("--port", "COM9", "info")
        self.assertEqual(code, 0)
        self.assertEqual(opened, ["COM9"])

    def test_port_option_after_subcommand(self) -> None:
        with patch_ports():
            code, opened, _, _ = self.run_main("info", "--port", "COM9")
        self.assertEqual(code, 0)
        self.assertEqual(opened, ["COM9"])

    def test_autodetect_opens_detected_port(self) -> None:
        with patch_ports(port("COM1", 0x1234, 0x5678), port("COM4", VID, PID)):
            code, opened, _, _ = self.run_main("info")
        self.assertEqual(code, 0)
        self.assertEqual(opened, ["COM4"])

    def test_multiple_found_does_not_open_and_lists(self) -> None:
        with patch_ports(port("COM3", VID, PID), port("COM5", VID, PID)):
            code, opened, _, err = self.run_main("info")
        self.assertEqual(code, 1)
        self.assertEqual(opened, [])          # 選ばない
        self.assertIn("COM3", err)
        self.assertIn("COM5", err)

    def test_none_found_does_not_open(self) -> None:
        with patch_ports():
            code, opened, _, err = self.run_main("info")
        self.assertEqual(code, 1)
        self.assertEqual(opened, [])
        self.assertIn("--port", err)


if __name__ == "__main__":
    unittest.main()
