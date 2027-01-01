"""チェックの実行（Qt には依存しない）。A / B / E は nemadbg.selftest.SelfTest を使い、M（動作確認）をここで実装する。

M 動作確認
    出力軸を 開始角度 -> +θ -> -θ -> 開始角度 と小さく往復させる（MOVE_REL のみ。連続回転は使わない）。
    出力軸 1 回転のステップ数は N = GEAR_RATIO × STEPS_PER_REV × MICROSTEP（position.c の position_sync_steps と同じ）。
    電流は変えない。MAX_SPEED だけを一時的に下げる。SAVE_SETTINGS は送らない。
    回転量の不一致は FAIL を記録して往復を続ける。回転方向の逆・position の不一致・異常・中止では残りを行わない。
    MAX_SPEED の書き込みを試みた後は、どの経路でも STOP -> DISABLE して元に戻す（それより前に抜けたら何も送らない）。
    異常・中止のときは自動で戻し移動をしない。
"""

from __future__ import annotations

import json
from datetime import datetime
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

from nemadbg import selftest as st
from nemadbg.link import ConnectInfo, Link

SELECTABLE = "ABEM"                # C / D は GUI から実行できない
GROUP_ORDER = "ABEMX"
GROUP_NAMES = {"A": st.GROUP_NAMES["A"], "B": st.GROUP_NAMES["B"], "E": st.GROUP_NAMES["E"], "M": "動作確認"}

THETA_DEFAULT_DEG = 5.0
THETA_MIN_DEG, THETA_MAX_DEG = 1.0, 10.0
OVERSHOOT_MARGIN_DEG = 3.0         # 開始角度からの実角度が θ + この値を超えたら直ちに止める
OUTPUT_SPEED_DEG_S = 3.0           # 出力軸の目標速度
MOTOR_SPEED_CAP_REV_S = 0.25       # モータ軸の速度の上限（GEAR_RATIO の設定誤りがあっても速くしない）
MOVE_DETECT_DEG = 0.2              # これ以下の角度変化は「動いていない」（センサ 2 LSB 程度）
SETTLE_S = 0.3                     # 停止後に角度を読むまでの待ち
STOP_TRIES = 3

STATE_NO_VM, STATE_DISABLED, STATE_ENABLED, STATE_FAULT = 0, 1, 2, 3


def angle_diff(a: int, b: int) -> float:
    """shaft_angle（0.01 deg）の b から a への回転量 [deg]（±180 deg の折り返しを補正）。"""
    return st.fold_total_deg([b, a])


def steps_per_output_rev(gear: int, steps_per_rev: int, microstep: int) -> int:
    return gear * steps_per_rev * microstep


def deg_to_steps(deg: float, n_out: int) -> int:
    return int(round(deg * n_out / 360.0))


def move_speed_sps(n_out: int, microstep: int, current_max: int) -> int:
    """往復に使う速度 [step/s]。出力軸で数 deg/s、モータ軸の上限と現在の MAX_SPEED を超えない。"""
    want = OUTPUT_SPEED_DEG_S * n_out / 360.0
    cap = MOTOR_SPEED_CAP_REV_S * st.MOTOR_FULL_STEPS * microstep
    return max(1, int(min(want, cap, current_max)))


def angle_tolerance(expected_deg: float) -> float:
    """selftest の ANGLE_TOL の考え方（1 回転に ±5 deg の割合、下限 0.5 deg）。"""
    return max(st.ANGLE_TOL_DEG * abs(expected_deg) / 360.0, 0.5)


def default_report_base() -> Path:
    return Path(__file__).resolve().parent.parent / "selftest_reports"


def new_report_dir(base: Path, now: Optional[datetime] = None) -> Path:
    name = (now or datetime.now()).strftime("%Y%m%d-%H%M%S")
    path, i = base / name, 2
    while path.exists():
        path, i = base / f"{name}-{i}", i + 1
    return path


class Checker(st.SelfTest):
    """1 回分のチェック。

    env.sleep が KeyboardInterrupt を送出すると中止する。prompt はモータを動かす前の確認（"y" で実行）。
    on_item は項目が増えるたびに呼ぶ。
    """

    def __init__(self, link: Link, ci: ConnectInfo, groups: str, theta_deg: float = THETA_DEFAULT_DEG,
                 out_dir: Optional[str] = None, sim: bool = False, env: Optional[st.SelftestEnv] = None,
                 prompt: Callable[[str], str] = lambda _m: "n", out: Callable[[str], None] = lambda _s: None,
                 on_item: Callable[[st.Item], None] = lambda _i: None) -> None:
        groups = groups.upper()
        if not groups or any(g not in SELECTABLE for g in groups):
            raise ValueError(f"チェック項目は {','.join(SELECTABLE)} から選んでください: {groups!r}")
        if not THETA_MIN_DEG <= theta_deg <= THETA_MAX_DEG:
            raise ValueError(f"θ は {THETA_MIN_DEG:g}〜{THETA_MAX_DEG:g} deg にしてください: {theta_deg}")
        opts = st.SelftestOptions(only=groups, out_dir=out_dir, sim=sim, no_motion=True, no_scope=True)
        super().__init__(link, ci, opts, env, prompt, out)
        self.theta = float(theta_deg)
        self.on_item = on_item
        self.aborted = False

    def add(self, id_: str, name: str, result: str, value: Any = None, unit: str = "", limit: str = "",
            note: str = "") -> st.Item:
        n = len(self.items)
        it = super().add(id_, name, result, value, unit, limit, note)
        if len(self.items) > n:
            self.on_item(it)
        return it

    def heading(self, g: str) -> None:
        self.say("")
        self.say(f"[{g}] {GROUP_NAMES[g]}")

    # ---- 全体（SelfTest.run() の流れに合わせる） ----

    def run(self) -> int:
        ci = self.ci
        self.say(f"nemacheck  {self.started:%Y-%m-%d %H:%M:%S}")
        self.say(f"DUT: DEVICE_ID=0x{ci.device_id:02X} FW {ci.fw_major}.{ci.fw_minor} BOARD_ID={ci.board_id}"
                 + ("  (--sim 擬似デバイス)" if self.o.sim else ""))
        self.say(f"条件: グループ {''.join(g for g in SELECTABLE if g in self.groups)}"
                 + (f" / θ={self.theta:g} deg" if "M" in self.groups else ""))
        try:
            if self.o.sim:
                self._prepare_sim()
            if "A" in self.groups:
                try:
                    self._usb0 = self._read_usb_stats()
                except Exception:
                    self._usb0 = {}
            for g, fn in (("A", self.group_a), ("B", self.group_b), ("E", self.group_e), ("M", self.group_m)):
                if g in self.groups:
                    self._guard_named(g, fn)
        except KeyboardInterrupt:
            self.aborted = True
            errs = self.safe_stop()
            self.add("X.abort", "ユーザー中断", st.FAIL,
                     note="中止しました。" + ("STOP/DISABLE に失敗: " + "; ".join(errs) if errs
                                            else "STOP -> DISABLE 済み"))
        if "A" in self.groups:
            self.say("")
            self.say("[A] 立ち上げ（続き: 試験全体を通した確認）")
            self._guard_named("A", self.usb_errors_final)
        return self.finish()

    def _guard_named(self, g: str, fn: Callable[[], None]) -> None:
        try:
            fn()
        except Exception as e:
            self.add(f"{g}.error", f"{GROUP_NAMES[g]}の実行", st.FAIL, note=f"例外: {type(e).__name__}: {e}")

    def finish(self) -> int:
        self.finished = datetime.now()
        self.items.sort(key=lambda i: GROUP_ORDER.index(i.group))
        c = self.counts()
        self.say("")
        self.say(f"集計: PASS {c[st.PASS]} / FAIL {c[st.FAIL]} / SKIP {c[st.SKIP]} / INFO {c[st.INFO]}"
                 f"  =>  総合 {self.overall()}")
        if self.out_dir is not None:
            self.out_dir.mkdir(parents=True, exist_ok=True)
            (self.out_dir / "report.txt").write_text("\n".join(self.lines) + "\n", encoding="utf-8")
            (self.out_dir / "report.json").write_text(
                json.dumps(self.to_json(), ensure_ascii=False, indent=2, default=str) + "\n", encoding="utf-8")
        return 1 if self.overall() == st.FAIL else 0

    def to_json(self) -> Dict[str, Any]:
        d = super().to_json()
        d["tool"] = "nemacheck"
        d["conditions"] = {"only": self.o.only, "theta_deg": self.theta, "sim": self.o.sim}
        return d

    # ---- 停止 ----

    def safe_stop(self) -> List[str]:
        """STOP -> DISABLE を送る（何度送っても安全なので、失敗したら送り直す）。失敗の説明を返す。"""
        errs: List[str] = []
        for code, label in ((st.CMD_STOP, "STOP"), (st.CMD_DISABLE, "DISABLE")):
            err = ""
            for _ in range(STOP_TRIES):
                try:
                    self.dut.command(code)      # DISABLE は ENABLED 以外なら REJECTED になるが無害
                    err = ""
                    break
                except Exception as e:
                    err = f"{label}: {e}"
            if err:
                errs.append(err)
        return errs

    # ---- M 動作確認 ----

    def group_m(self) -> None:
        self.heading("M")
        ctx: Dict[str, Any] = {}
        try:
            self._m_body(ctx)
        finally:
            if "orig_max" in ctx:          # 基板に変更を加える前に抜けたときは何も送らない
                self._m_shutdown(ctx)

    def _m_preconditions(self) -> "tuple[str, str]":
        """(判定, 理由)。動かしてよければ ("", "")。FAULT は自動で CLEAR しない。"""
        d = self.dut
        state = d.get("state")
        if state == STATE_FAULT:
            return st.FAIL, f"FAULT 中（fault=0x{d.get('fault'):02X}）。原因を除いてから CLEAR_FAULT してください"
        vm = d.get("mon.vm_mv")
        lo, hi = st.VM_RANGE_MV
        if state == STATE_NO_VM or not lo <= vm <= hi:
            return st.FAIL, f"VM が正常でない（{vm} mV、STATE={state}、範囲 {lo}..{hi} mV）"
        if d.get("shaft_angle") == st.SHAFT_INVALID:
            return st.FAIL, "角度センサが無効"
        if d.get("running") or d.get("status") & 1:
            return st.SKIP, "すでに動作中"
        return "", ""

    def _m_body(self, ctx: Dict[str, Any]) -> None:
        d = self.dut
        result, why = self._m_preconditions()
        if result:
            self.add("M.pre", "開始前条件", result, limit="FAULT でない・VM 正常・センサ有効", note=why)
            return
        ms, gear, spr = d.get("cfg.microstep"), d.get("cfg.gear_ratio"), d.get("cfg.steps_per_rev")
        orig_max = d.get("cfg.max_speed")
        n_out = steps_per_output_rev(gear, spr, ms)
        steps = deg_to_steps(self.theta, n_out) if n_out > 0 else 0
        if steps <= 0:
            self.add("M.setup", "試験設定", st.FAIL, steps, "step", ">0",
                     f"GEAR_RATIO={gear} STEPS_PER_REV={spr} MICROSTEP={ms}")
            return
        speed = move_speed_sps(n_out, ms, orig_max)
        ang = d.get("shaft_angle")
        msg = (f"モータを動かします。出力軸を現在の角度 {ang / 100.0:+.2f} deg から "
               f"+{self.theta:g} deg -> -{self.theta:g} deg -> 元の角度 の順に往復させます"
               f"（±{steps} step、{speed} step/s）。\n軸や周囲に触れないでください。実行しますか？")
        if self.prompt(msg).strip().lower() not in ("y", "yes"):
            self.add("M.confirm", "実行の確認", st.SKIP, note="確認ダイアログで中止")
            return
        self.sleep(0)                          # 確認中に中止されていたら何もしない
        result, why = self._m_preconditions()  # 確認を待つ間に状態が変わっていないか
        if result:
            self.add("M.pre", "開始前条件", result, limit="FAULT でない・VM 正常・センサ有効", note=why)
            return
        self.add("M.pre", "開始前条件", st.PASS, f"{d.get('mon.vm_mv')} mV", limit="FAULT でない・VM 正常・センサ有効")

        ctx["orig_max"] = orig_max
        r = self._wr_u(st.R_MAX_SPEED, 4, speed)
        self.add("M.setup", "往復の速度（MAX_SPEED を一時変更）", st.PASS if r == 0 else st.FAIL, speed, "step/s",
                 "CMD_RESULT=0", f"元値 {orig_max}、GEAR_RATIO={gear} STEPS_PER_REV={spr} MICROSTEP={ms}、CMD_RESULT={r}")
        if r:
            return
        res = 0
        if d.get("state") != STATE_ENABLED:
            res = d.command(st.CMD_ENABLE)
        ok = self.wait_until(lambda: d.get("state") == STATE_ENABLED, 1.0)
        self.add("M.enable", "ENABLE で励磁", st.PASS if ok and res == 0 else st.FAIL, f"STATE={d.get('state')}",
                 limit="STATE=2", note=f"CMD_RESULT={res}")
        if not ok or res:
            return
        self.sleep(SETTLE_S)
        a0 = d.get("shaft_angle")
        if a0 == st.SHAFT_INVALID:
            self.add("M.pre_angle", "開始角度", st.FAIL, "センサ無効")
            return
        ctx["a0"] = a0
        self.add("M.start", "開始角度", st.INFO, a0 / 100.0, "deg")
        for i, (label, delta) in enumerate((("開始 -> +θ", steps), ("+θ -> -θ", -2 * steps), ("-θ -> 開始", steps)), 1):
            if not self._m_leg(ctx, i, label, delta, speed, n_out):
                return
        now = d.get("shaft_angle")
        err = None if now == st.SHAFT_INVALID else angle_diff(now, a0)
        tol = angle_tolerance(self.theta)
        ok = err is not None and abs(err) <= tol
        ctx["returned"] = ok
        if ok:
            self.add("M.return", "開始角度に戻った", st.PASS, round(err, 2), "deg", f"0±{tol:.2f} deg",
                     f"開始角度 {a0 / 100.0:+.2f} / 現在 {now / 100.0:+.2f}")

    def _m_leg(self, ctx: Dict[str, Any], n: int, label: str, delta: int, speed: int, n_out: int) -> bool:
        """1 区間の移動と判定。次の区間へ進んでよければ True。"""
        d = self.dut
        a0 = ctx["a0"]
        self.sleep(0)
        start_pos, start_ang = d.get("position"), d.get("shaft_angle")
        if start_ang == st.SHAFT_INVALID:
            self.add(f"M.leg{n}_move", f"{label} 移動", st.FAIL, limit="完了", note="角度センサが無効")
            return False
        target = start_pos + delta
        timeout = abs(delta) / speed * 3 + 2.0
        ctx["moved"] = True
        res = self.dut.reg_write(st.R_MOVE_REL, int(delta).to_bytes(4, "little", signed=True))
        if res:
            self.add(f"M.leg{n}_move", f"{label} 移動", st.FAIL, limit="CMD_RESULT=0",
                     note=f"MOVE_REL の CMD_RESULT={res}")
            return False
        t0 = self.now()
        why = ""
        while True:
            pos, status, ang, state = d.get("position"), d.get("status"), d.get("shaft_angle"), d.get("state")
            if state == STATE_FAULT:
                why = f"FAULT 0x{d.get('fault'):02X}"
            elif state != STATE_ENABLED:
                why = f"励磁が切れた（STATE={state}）"
            elif ang == st.SHAFT_INVALID:
                why = "角度センサが無効になった"
            elif abs(angle_diff(ang, a0)) > self.theta + OVERSHOOT_MARGIN_DEG:
                why = (f"実角度が開始角度から {angle_diff(ang, a0):+.2f} deg（上限 "
                       f"±{self.theta + OVERSHOOT_MARGIN_DEG:g} deg）")
            elif pos == target and not status & 1:
                break
            elif self.now() - t0 > timeout:
                why = f"{timeout:.1f} s で完了せず"
            if why:
                errs = self.safe_stop()
                if errs:
                    why += "。STOP/DISABLE に失敗: " + "; ".join(errs)
                self.add(f"M.leg{n}_move", f"{label} 移動", st.FAIL, limit="完了", note=why + "。直ちに停止")
                return False
            self.sleep(0.02)
        self.sleep(SETTLE_S)
        end_pos, end_ang = d.get("position"), d.get("shaft_angle")
        diff = end_pos - start_pos
        pos_ok = diff == delta
        self.add(f"M.leg{n}_pos", f"{label} position 差分", st.PASS if pos_ok else st.FAIL, diff, "step", f"={delta}")
        exp_deg = delta * 360.0 / n_out
        tol = angle_tolerance(exp_deg)
        if end_ang == st.SHAFT_INVALID:
            self.add(f"M.leg{n}_angle", f"{label} 軸角度の回転量", st.FAIL, "センサ無効",
                     limit=f"{exp_deg:+.2f}±{tol:.2f} deg")
            return False
        moved = angle_diff(end_ang, start_ang)
        amount_ok = abs(abs(moved) - abs(exp_deg)) <= tol
        sign_ok = abs(moved) > MOVE_DETECT_DEG and moved * exp_deg > 0
        self.add(f"M.leg{n}_angle", f"{label} 軸角度の回転量", st.PASS if amount_ok else st.FAIL, round(moved, 2),
                 "deg", f"{exp_deg:+.2f}±{tol:.2f} deg")
        self.add(f"M.leg{n}_sign", f"{label} 回転方向", st.PASS if sign_ok else st.FAIL,
                 "+" if moved > 0 else ("-" if moved < 0 else "0"), limit="+" if exp_deg > 0 else "-",
                 note="" if sign_ok else "残りの移動は行わない")
        return pos_ok and sign_ok     # 回転量の不一致だけでは中断せず、開始角度まで戻す

    def _m_shutdown(self, ctx: Dict[str, Any]) -> None:
        """STOP -> DISABLE し、MAX_SPEED を戻す。ここでは sleep しない（中止で中断されないように）。"""
        d = self.dut
        errs = self.safe_stop()
        orig = ctx["orig_max"]
        try:
            r = self._wr_u(st.R_MAX_SPEED, 4, orig)
            if r:
                errs.append(f"MAX_SPEED の復元が CMD_RESULT={r}")
        except Exception as e:
            errs.append(f"MAX_SPEED の復元: {e}")
        try:
            now_max, state = d.get("cfg.max_speed"), d.get("state")
            val = f"MAX_SPEED={now_max} STATE={state}"
            if now_max != orig:
                errs.append(f"MAX_SPEED が元値 {orig} でない")
            if state == STATE_ENABLED:
                errs.append("STATE が ENABLED のまま")
        except Exception as e:
            val = "確認不能"
            errs.append(f"確認: {e}")
        self.add("M.restore", "STOP/DISABLE と設定の復元", st.FAIL if errs else st.PASS, val,
                 limit="元値に一致・STATE≠ENABLED", note="; ".join(errs) or "SAVE_SETTINGS は送っていない")
        if ctx.get("moved") and not ctx.get("returned"):
            a0 = ctx["a0"]
            try:
                now = d.get("shaft_angle")
                cur = "無効" if now == st.SHAFT_INVALID else f"{now / 100.0:+.2f} deg"
            except Exception:
                cur = "確認不能"
            self.add("M.return", "開始角度に戻った", st.FAIL, cur,
                     limit=f"0±{angle_tolerance(self.theta):.2f} deg",
                     note=f"開始角度に戻っていない（開始角度 {a0 / 100.0:+.2f} deg / 現在 {cur}）")
