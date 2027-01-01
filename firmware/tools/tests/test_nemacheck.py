"""nemacheck の Qt に依存しない部分の試験。擬似デバイス（sim）を偽の時計で動かす。実機は使わない。"""

import json
import struct
import tempfile
import threading
import unittest
from pathlib import Path
from typing import Callable, List, Optional

from nemacheck import diagnose, hints, runner, session as ses
from nemadbg import dfu, selftest as st
from nemadbg.link import Link, LinkError
from nemadbg.sim import SimSerial


class Clock:
    def __init__(self) -> None:
        self.t = 100.0

    def __call__(self) -> float:
        return self.t


class HookLink(Link):
    """shaft_angle を加工できる Link。"""

    angle_hook: Optional[Callable[[int], int]] = None

    def sym_upload(self, info):
        raw = super().sym_upload(info)
        if info.name == "shaft_angle" and self.angle_hook is not None:
            return struct.pack("<h", self.angle_hook(struct.unpack("<h", raw)[0]))
        return raw


class Rig:
    def __init__(self, vm_mv: int = 12000) -> None:
        self.clk = Clock()
        self.sim = SimSerial(clock=self.clk, noise=False, warmup_ms=200)
        self.link = HookLink(self.sim, timeout_s=0.03)
        self.ci = self.link.connect()
        self.sim.set_vm_mv(vm_mv)
        self.clk.t += 0.5
        self.sim.sync()
        self.abort = False
        self.on_sleep: Callable[[], None] = lambda: None
        self.prompts: List[str] = []
        self.answer = "y"
        self.tmp = tempfile.TemporaryDirectory()

    def sleep(self, s: float) -> None:
        if self.abort:
            raise KeyboardInterrupt
        self.clk.t += max(s, 0.001 if s else 0)
        self.sim.sync()
        self.on_sleep()

    def prompt(self, msg: str) -> str:
        self.prompts.append(msg)
        return self.answer

    def checker(self, groups: str = "M", theta: float = 5.0) -> runner.Checker:
        env = st.SelftestEnv(sleep=self.sleep, clock=self.clk)
        return runner.Checker(self.link, self.ci, groups, theta, self.tmp.name, env=env, prompt=self.prompt)

    @property
    def board(self):
        self.sim.sync()
        return self.sim._board

    def writes(self) -> List[bytes]:
        """CAN_REQUEST のレジスタ書き込みの [reg, data...] を順に返す。"""
        out = []
        for body in self.sim.requests:
            i = body.find(bytes([0x01]), 5)
            if body[0] == 0x40 and i == 5:
                out.append(bytes(body[6:]))
        return out

    def moves(self) -> List[int]:
        return [int.from_bytes(w[1:5], "little", signed=True) for w in self.writes() if w[0] == st.R_MOVE_REL]

    def commands(self) -> List[int]:
        return [w[1] for w in self.writes() if w[0] == st.R_COMMAND]


class PureTest(unittest.TestCase):
    def test_conversion_matches_firmware(self) -> None:
        n = runner.steps_per_output_rev(20, 200, 16)
        self.assertEqual(n, 64000)
        self.assertEqual(runner.deg_to_steps(5.0, n), 889)
        # selftest の exp_deg の式: 200*microstep step が 360*200/(gear*steps_per_rev) deg
        self.assertAlmostEqual(200 * 16 * 360.0 / n, 360.0 * 200 / (20 * 200))

    def test_speed_is_limited(self) -> None:
        self.assertEqual(runner.move_speed_sps(64000, 16, 3200), 533)
        self.assertEqual(runner.move_speed_sps(64000, 16, 100), 100)
        self.assertEqual(runner.move_speed_sps(3200 * 1000, 16, 100000), 800)   # モータ軸の上限

    def test_tolerance_and_wrap(self) -> None:
        self.assertEqual(runner.angle_tolerance(5.0), 0.5)
        self.assertAlmostEqual(runner.angle_diff(-17900, 17900), 2.0)

    def test_arguments(self) -> None:
        rig = Rig()
        self.addCleanup(rig.tmp.cleanup)
        for groups, theta in (("C", 5.0), ("D", 5.0), ("", 5.0), ("M", 10.5), ("M", 0.5)):
            with self.assertRaises(ValueError):
                rig.checker(groups, theta)

    def test_hints(self) -> None:
        self.assertTrue(hints.hint_for("M.leg1_sign"))
        self.assertTrue(hints.hint_for("A.vm"))
        self.assertTrue(hints.hint_for("B.error"))

    def test_report_dir_is_unique(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            a = runner.new_report_dir(Path(tmp))
            a.mkdir()
            self.assertNotEqual(a, runner.new_report_dir(Path(tmp)))

    def test_diagnose(self) -> None:
        self.assertIn("DFU モード（0483:DF11）のデバイスがあります", diagnose.no_port_message(lambda: True))
        self.assertIn("未確認", diagnose.no_port_message(lambda: None))
        self.assertIn("CAN ケーブル", diagnose.no_port_message(lambda: False))
        self.assertIn("使用中", diagnose.error_message("COM3", OSError("PermissionError(13, 'x')")))
        self.assertIn("応答がありません", diagnose.error_message("COM3", LinkError("x")))
        self.assertIsNone(diagnose.dfu_present(dfu.DfuTools(which=lambda: None)))
        tools = dfu.DfuTools(which=lambda: "cli", run=lambda _c: "Device Index : USB1")
        self.assertTrue(diagnose.dfu_present(tools))


class MotionTest(unittest.TestCase):
    def setUp(self) -> None:
        self.rig = Rig()
        self.addCleanup(self.rig.tmp.cleanup)
        self.orig_max = self.rig.board.cfg.max_speed

    def run_m(self, theta: float = 5.0) -> runner.Checker:
        c = self.rig.checker("M", theta)
        c.run()
        return c

    def item(self, c: runner.Checker, id_: str) -> st.Item:
        found = [i for i in c.items if i.id == id_]
        self.assertEqual(len(found), 1, f"{id_}: " + "\n".join(c.lines))
        return found[0]

    def assert_safe(self) -> None:
        """最後が STOP -> DISABLE で、励磁が切れ、MAX_SPEED が元に戻り、SAVE していない。"""
        cmds = self.rig.commands()
        self.assertEqual(cmds[-2:], [st.CMD_STOP, st.CMD_DISABLE])
        self.assertNotIn(7, cmds)
        self.assertNotIn(st.CMD_CLEAR_FAULT, cmds)
        b = self.rig.board
        self.assertNotEqual(b.state, 2)
        self.assertFalse(b.running)
        self.assertEqual(b.cfg.max_speed, self.orig_max)
        self.assertEqual(b.cfg.run_current_ma, 1000)
        self.assertNotIn(st.R_RUN_SPEED, [w[0] for w in self.rig.writes()])

    def test_normal(self) -> None:
        pos0 = self.rig.board.position
        c = self.run_m()
        self.assertEqual(c.overall(), st.PASS, "\n".join(c.lines))
        self.assertEqual(self.rig.moves(), [889, -1778, 889])
        self.assertEqual(self.rig.board.position, pos0)
        self.assertEqual(self.item(c, "M.return").result, st.PASS)
        self.assertEqual(self.item(c, "M.restore").result, st.PASS)
        self.assertEqual(len(self.rig.prompts), 1)
        self.assert_safe()
        report = json.loads((Path(self.rig.tmp.name) / "report.json").read_text(encoding="utf-8"))
        self.assertEqual(report["tool"], "nemacheck")
        self.assertEqual(report["summary"]["overall"], st.PASS)
        self.assertTrue((Path(self.rig.tmp.name) / "report.txt").exists())

    def test_declined(self) -> None:
        self.rig.answer = "n"
        c = self.run_m()
        self.assertEqual(self.item(c, "M.confirm").result, st.SKIP)
        self.assert_untouched()

    def assert_untouched(self) -> None:
        """何も書き込んでいない（STOP / DISABLE も MAX_SPEED も）。"""
        self.assertEqual(self.rig.writes(), [])

    def test_already_moving(self) -> None:
        c = self.rig.checker()
        c.dut.command(st.CMD_ENABLE)
        c._wr_u(st.R_MOVE_REL, 4, 5000, signed=True)
        self.rig.sleep(0.1)
        self.rig.sim.requests.clear()
        c.run()
        self.assertEqual(self.item(c, "M.pre").result, st.SKIP)
        self.assert_untouched()
        self.assertEqual(self.rig.board.state, 2)        # 他の操作の動作は止めない

    def test_invalid_setup(self) -> None:
        cfg = self.rig.board.cfg
        cfg.gear_ratio = cfg.steps_per_rev = cfg.microstep = 1
        c = self.run_m()
        self.assertEqual(self.item(c, "M.setup").result, st.FAIL)
        self.assert_untouched()

    def test_speed_write_exception(self) -> None:
        real, failed = self.rig.link.can_request, []

        def can_request(can_id, data=b""):
            frames = real(can_id, data)
            if data[:2] == bytes([1, st.R_MAX_SPEED]) and not failed:
                failed.append(1)             # 書き込みは届いたが応答が失われた
                raise LinkError("lost")
            return frames

        self.rig.link.can_request = can_request
        c = self.run_m()
        self.assertEqual(self.item(c, "M.error").result, st.FAIL)
        self.assertEqual(self.item(c, "M.restore").result, st.PASS)
        self.assert_safe()

    def test_reversed_sign(self) -> None:
        self.rig.link.angle_hook = lambda a: -a
        c = self.run_m()
        self.assertEqual(self.item(c, "M.leg1_sign").result, st.FAIL)
        self.assertEqual(self.rig.moves(), [889])
        self.assertIn("開始角度に戻っていない", self.item(c, "M.return").note)
        self.assert_safe()

    def test_amount_mismatch_returns_to_start(self) -> None:
        pos0 = self.rig.board.position
        self.rig.link.angle_hook = lambda a: a // 2
        c = self.run_m()
        for n in (1, 2, 3):
            self.assertEqual(self.item(c, f"M.leg{n}_angle").result, st.FAIL)
        self.assertEqual(self.rig.moves(), [889, -1778, 889])
        self.assertEqual(self.rig.board.position, pos0)
        self.assertEqual(self.item(c, "M.return").result, st.PASS)
        self.assertEqual(c.overall(), st.FAIL)
        self.assert_safe()

    def test_angle_not_moving(self) -> None:
        self.rig.link.angle_hook = lambda _a: 0
        c = self.run_m()
        self.assertEqual(self.item(c, "M.leg1_sign").result, st.FAIL)
        self.assertEqual(self.rig.moves(), [889])
        self.assert_safe()

    def test_overshoot(self) -> None:
        self.rig.link.angle_hook = lambda a: a * 4
        c = self.run_m()
        self.assertIn("実角度", self.item(c, "M.leg1_move").note)
        self.assertEqual(self.rig.moves(), [889])
        self.assertLess(self.rig.board.position, 889)    # 途中で止めた
        self.assert_safe()

    def test_sensor_invalid_before(self) -> None:
        self.rig.sim.set_sensor_present(False)
        self.rig.sleep(0.1)
        c = self.run_m()
        self.assertEqual(self.item(c, "M.pre").result, st.FAIL)
        self.assertEqual(self.rig.prompts, [])
        self.assert_untouched()

    def _during_move(self, action: Callable[[], None]) -> None:
        done = []

        def hook() -> None:
            if not done and self.rig.board.running and self.rig.board.position > 100:
                done.append(1)
                action()

        self.rig.on_sleep = hook

    def test_sensor_invalid_during_move(self) -> None:
        self._during_move(lambda: self.rig.sim.set_sensor_present(False))
        c = self.run_m()
        self.assertIn("センサが無効", self.item(c, "M.leg1_move").note)
        self.assertEqual(self.rig.moves(), [889])
        self.assertIn("現在 無効", self.item(c, "M.return").note)
        self.assert_safe()

    def test_fault_during_move(self) -> None:
        self._during_move(lambda: self.rig.sim.inject_fault(0x01))
        c = self.run_m()
        self.assertIn("FAULT 0x01", self.item(c, "M.leg1_move").note)
        self.assertEqual(self.rig.moves(), [889])
        self.assertEqual(self.rig.board.state, 3)        # 自動で CLEAR しない
        self.assert_safe()

    def test_fault_before(self) -> None:
        self.rig.sim.inject_fault(0x02)
        self.rig.sleep(0.1)
        c = self.run_m()
        self.assertEqual(self.item(c, "M.pre").result, st.FAIL)
        self.assertIn("FAULT", self.item(c, "M.pre").note)
        self.assert_untouched()
        self.assertEqual(self.rig.board.state, 3)

    def test_bad_vm(self) -> None:
        self.rig.sim.set_vm_mv(24000)
        self.rig.sleep(0.1)
        c = self.run_m()
        self.assertEqual(self.item(c, "M.pre").result, st.FAIL)
        self.assert_untouched()

    def test_abort_during_move(self) -> None:
        self._during_move(lambda: setattr(self.rig, "abort", True))
        c = self.run_m()
        self.assertTrue(c.aborted)
        self.assertEqual(self.item(c, "X.abort").result, st.FAIL)
        self.assertEqual(self.rig.moves(), [889])
        self.assertIn("開始角度に戻っていない", self.item(c, "M.return").note)
        self.assertEqual(self.item(c, "M.restore").result, st.PASS)
        self.assert_safe()

    def test_exception_during_move(self) -> None:
        def boom() -> None:
            raise RuntimeError("boom")

        self._during_move(boom)
        c = self.run_m()
        self.assertEqual(self.item(c, "M.error").result, st.FAIL)
        self.assert_safe()

    def test_timeout(self) -> None:
        self.rig.board.cfg.comm_timeout_ms = 100      # USB だけでは延びないので減速停止する
        c = self.run_m()
        self.assertIn("完了せず", self.item(c, "M.leg1_move").note)
        self.assert_safe()

    def test_groups_a_b(self) -> None:
        c = self.rig.checker("ABE")
        env_can = []
        c.env.can_factory = lambda *a: env_can.append(a)
        c.o.sim = True
        c.run()
        self.assertEqual(c.overall(), st.PASS, "\n".join(c.lines))
        self.assertEqual({i.group for i in c.items}, {"A", "B", "E"})
        self.assertIn("A.usb_errors", [i.id for i in c.items])
        self.assertEqual(self.rig.writes(), [])           # A/B/E は何も書かない


class SessionTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.sim = SimSerial(noise=False, warmup_ms=200)

    def make(self, **kw) -> ses.Session:
        kw.setdefault("sim", True)
        kw.setdefault("link_factory", lambda _p: Link(self.sim, timeout_s=0.1))
        s = ses.Session(report_base=Path(self.tmp.name), **kw)
        s.start()
        self.addCleanup(s.shutdown, 10)
        return s

    def wait_for(self, s: ses.Session, cls: type):
        while True:
            msg = s.out_q.get(timeout=10)
            if isinstance(msg, cls):
                return msg

    def test_connect_failures(self) -> None:
        s = self.make(sim=False, ports=lambda: [], dfu_check=lambda: None)
        s.request_connect()
        self.assertIn("0483:5740", self.wait_for(s, ses.ConnectFailed).text)
        s2 = self.make(sim=False, ports=lambda: ["COM1", "COM2"])
        s2.request_connect()
        self.assertIn("COM2", self.wait_for(s2, ses.ConnectFailed).text)

        def busy(_p: str) -> Link:
            raise OSError("PermissionError(13)")

        s3 = self.make(sim=False, link_factory=busy, ports=lambda: ["COM1"])
        s3.request_connect()
        self.assertIn("使用中", self.wait_for(s3, ses.ConnectFailed).text)

    def test_run_and_abort_motion(self) -> None:
        s = self.make()
        s.request_connect()
        self.assertEqual(self.wait_for(s, ses.Connected).usb_errors["crc_errors"], 0)
        s.request_run("M", 10.0)
        self.wait_for(s, ses.Confirm).answer(True)
        self.assertEqual(self.wait_for(s, ses.ItemAdded).item.id, "M.pre")
        stop = threading.Timer(1.0, s.abort)        # 往復の途中（往路は約 3 s）
        stop.start()
        done = self.wait_for(s, ses.RunDone)
        stop.cancel()
        self.assertTrue(done.aborted)
        self.assertEqual(done.overall, st.FAIL)
        self.assertNotEqual(self.sim._board.state, 2)
        self.assertEqual(self.sim._board.cfg.max_speed, 3200)
        self.assertTrue((done.report_dir / "report.json").exists())

    def test_shutdown_while_waiting_confirm(self) -> None:
        s = self.make()
        s.request_connect()
        self.wait_for(s, ses.Connected)
        s.request_run("M", 5.0)
        self.wait_for(s, ses.Confirm)
        s.shutdown(10)
        self.assertFalse(s.is_alive())
        self.assertNotEqual(self.sim._board.state, 2)


if __name__ == "__main__":
    unittest.main()
