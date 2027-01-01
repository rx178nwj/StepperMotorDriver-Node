"""nemacheck の画面の試験（PySide6 が無ければスキップ）。offscreen で擬似デバイス（SimSerial）につなぐ。"""

import os
import tempfile
import time
import unittest
from pathlib import Path
from typing import Callable

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

try:
    from PySide6.QtWidgets import QApplication
    HAVE_QT = True
except ImportError:
    HAVE_QT = False

from nemadbg.link import Link
from nemadbg.sim import SimSerial


@unittest.skipUnless(HAVE_QT, "PySide6 がありません")
class WindowTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.app = QApplication.instance() or QApplication([])

    def setUp(self) -> None:
        from nemacheck.session import Session
        from nemacheck.window import Window

        self.tmp = tempfile.TemporaryDirectory()
        self.sim = SimSerial(noise=False, warmup_ms=200)
        self.session = Session(sim=True, link_factory=lambda _p: Link(self.sim, timeout_s=0.1),
                               report_base=Path(self.tmp.name))
        self.win = Window(self.session)
        self.win.show()
        self.wait_for(lambda: self.win.connected)

    def tearDown(self) -> None:
        self.win.close()
        self.assertFalse(self.session.is_alive())
        self.tmp.cleanup()

    def wait_for(self, pred: Callable[[], bool], timeout: float = 10.0) -> None:
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            self.app.processEvents()
            if pred():
                return
            time.sleep(0.005)
        self.fail("条件が満たされませんでした: " + self.win.hint_label.text())

    def ids(self):
        return [self.win.table.item(r, 0).text() for r in range(self.win.table.rowCount())]

    def test_initial_state_and_run(self) -> None:
        w = self.win
        self.assertEqual({g: b.isChecked() for g, b in w.checks.items()},
                         {"A": True, "B": True, "E": False, "M": False})
        self.assertEqual(w.theta_spin.value(), 5.0)
        self.assertIn("BOARD_ID=3", w.info_label.text())
        self.assertIn("USB通信エラー数: 0", w.info_label.text())
        w.run_btn.click()
        self.wait_for(lambda: not w.running)
        self.assertIn("PASS", w.overall_label.text())
        self.assertIn("A.vm", self.ids())
        self.assertIn("report.txt", w.report_label.text())
        w.disconnect_btn.click()
        self.wait_for(lambda: not w.connected)
        self.assertFalse(w.run_btn.isEnabled())

    def test_motion_declined(self) -> None:
        w = self.win
        asked = []
        w.confirm = lambda text: asked.append(text) or False
        for g, box in w.checks.items():
            box.setChecked(g == "M")
        w.run_btn.click()
        self.wait_for(lambda: not w.running)
        self.assertEqual(len(asked), 1)
        self.assertIn("触れない", asked[0])
        self.assertEqual(self.ids(), ["M.confirm"])

    def test_close_during_motion_restores(self) -> None:
        w = self.win
        w.confirm = lambda _t: True
        for g, box in w.checks.items():
            box.setChecked(g == "M")
        w.theta_spin.setValue(10.0)
        w.run_btn.click()
        self.wait_for(lambda: self.sim._board.running)
        w.close()
        self.assertFalse(self.session.is_alive())
        self.assertNotEqual(self.sim._board.state, 2)
        self.assertFalse(self.sim._board.running)
        self.assertEqual(self.sim._board.cfg.max_speed, 3200)


if __name__ == "__main__":
    unittest.main()
