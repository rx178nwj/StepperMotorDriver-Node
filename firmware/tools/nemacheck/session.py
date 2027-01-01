"""通信スレッド（Qt には依存しない）。Link を持つのはこのスレッドだけで、UI とは queue.Queue で話す。

中止は abort() で旗を立て、チェックの sleep から KeyboardInterrupt を送出して行う。
"""

from __future__ import annotations

import queue
import threading
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

from nemadbg import selftest as st
from nemadbg.link import ConnectInfo, Link, find_ports, open_serial

from . import diagnose
from .runner import Checker, default_report_base, new_report_dir

SLEEP_SLICE_S = 0.05


# ---- スレッド -> UI ----

@dataclass
class Connected:
    info: ConnectInfo
    port: str
    usb_errors: Dict[str, int] = field(default_factory=dict)


@dataclass
class ConnectFailed:
    text: str


@dataclass
class Disconnected:
    pass


@dataclass
class UsbErrors:
    values: Dict[str, int]


@dataclass
class ItemAdded:
    item: st.Item


@dataclass
class Confirm:
    """モータを動かす前の確認。UI は answer() で答える。"""

    text: str
    done: threading.Event = field(default_factory=threading.Event)
    ok: bool = False

    def answer(self, ok: bool) -> None:
        self.ok = ok
        self.done.set()


@dataclass
class RunDone:
    items: List[st.Item]
    overall: str
    report_dir: Path
    aborted: bool


@dataclass
class RunFailed:
    text: str


class Session(threading.Thread):
    """接続・切断・チェックの実行を順に処理する。

    link_factory : ポート名（sim なら空文字）を受けて Link を返す。None なら実ポートを開く。
    env          : 時計・sleep・CAN の差し替え（試験用）。
    """

    def __init__(self, sim: bool = False, timeout_s: float = 0.2,
                 link_factory: Optional[Callable[[str], Link]] = None, env: Optional[st.SelftestEnv] = None,
                 report_base: Optional[Path] = None, ports: Callable[[], List[str]] = find_ports,
                 dfu_check: Callable[[], Optional[bool]] = diagnose.dfu_present) -> None:
        super().__init__(name="nemacheck-session", daemon=False)   # 停止・復元の途中で打ち切られないように
        self.sim = sim
        self._timeout = timeout_s
        self._factory = link_factory or self._open_link
        self._env = env or st.SelftestEnv()
        self.report_base = report_base or default_report_base()
        self._ports = ports
        self._dfu_check = dfu_check
        self.in_q: "queue.Queue[Any]" = queue.Queue()
        self.out_q: "queue.Queue[Any]" = queue.Queue()
        self._abort = threading.Event()
        self._link: Optional[Link] = None
        self._ci: Optional[ConnectInfo] = None

    def _open_link(self, port: str) -> Link:
        if self.sim:
            from nemadbg.sim import SimSerial   # 実機を使わないときだけ読み込む

            return Link(SimSerial(warmup_ms=200), timeout_s=self._timeout)
        return Link(open_serial(port), timeout_s=self._timeout)

    # ---- UI 側から呼ぶ ----

    def request_connect(self, port: str = "") -> None:
        self.in_q.put(("connect", port))

    def request_disconnect(self) -> None:
        self.in_q.put(("disconnect", None))

    def request_run(self, groups: str, theta_deg: float) -> None:
        self._abort.clear()     # ここで消す（スレッドが取り出す前に押された中止を失わないように）
        self.in_q.put(("run", (groups, theta_deg)))

    def abort(self) -> None:
        self._abort.set()

    def shutdown(self, timeout: Optional[float] = None) -> None:
        """実行中なら中止して、停止・復元と切断が終わるのを待つ。"""
        self._abort.set()
        self.in_q.put(("quit", None))
        if self.is_alive():
            self.join(timeout)

    # ---- スレッド本体 ----

    def run(self) -> None:
        while True:
            kind, arg = self.in_q.get()
            if kind == "quit":
                break
            try:
                if kind == "connect":
                    self._connect(arg)
                elif kind == "disconnect":
                    self._close()
                    self.out_q.put(Disconnected())
                elif kind == "run":
                    self._run_check(*arg)
            except Exception as e:
                msg = f"{type(e).__name__}: {e}"
                self.out_q.put(RunFailed(msg) if kind == "run" else ConnectFailed(msg))
        self._close()

    def _close(self) -> None:
        link, self._link, self._ci = self._link, None, None
        if link is None:
            return
        try:
            link.disconnect()
        except Exception:
            pass
        try:
            link.close()
        except Exception:
            pass

    def _connect(self, port: str) -> None:
        self._close()
        if not self.sim and not port:
            ports = self._ports()
            if not ports:
                self.out_q.put(ConnectFailed(diagnose.no_port_message(self._dfu_check)))
                return
            if len(ports) > 1:
                self.out_q.put(ConnectFailed(diagnose.multiple_ports_message(ports)))
                return
            port = ports[0]
        name = "シミュレータ" if self.sim else port
        link = None
        try:
            link = self._factory(port)
            ci = link.connect()
        except Exception as e:
            if link is not None:
                link.close()
            text = diagnose.error_message(name, e)
            if not self.sim and not self._ports():
                text = diagnose.no_port_message(self._dfu_check) + "\n" + text
            self.out_q.put(ConnectFailed(text))
            return
        self._link, self._ci = link, ci
        if ci.device_id != st.EXPECTED_DEVICE_ID:
            self._close()
            self.out_q.put(ConnectFailed(
                f"DEVICE_ID が 0x{ci.device_id:02X} です（本機は 0x{st.EXPECTED_DEVICE_ID:02X}）。別の機器につながっています"))
            return
        self.out_q.put(Connected(ci, name, self._usb_errors()))

    def _usb_errors(self) -> Dict[str, int]:
        """usb_stats の異常カウンタ。読めなければ空。"""
        try:
            dut = st.Dut(self._link, self._ci)
            return {k: int(dut.get("usb_stats." + k)) for k in st.USB_ERROR_FIELDS}
        except Exception:
            return {}

    # ---- チェック ----

    def _sleep(self, s: float) -> None:
        while True:
            if self._abort.is_set():
                raise KeyboardInterrupt
            if s <= 0:
                return
            step = min(s, SLEEP_SLICE_S)
            self._env.sleep(step)
            s = round(s - step, 6)

    def _prompt(self, text: str) -> str:
        req = Confirm(text)
        self.out_q.put(req)
        while not req.done.wait(SLEEP_SLICE_S):
            if self._abort.is_set():
                raise KeyboardInterrupt
        return "y" if req.ok else "n"

    def _run_check(self, groups: str, theta_deg: float) -> None:
        if self._link is None or self._ci is None:
            self.out_q.put(RunFailed("接続していません"))
            return
        env = st.SelftestEnv(sleep=self._sleep, clock=self._env.clock, scope_factory=self._env.scope_factory,
                             can_factory=self._env.can_factory)
        out_dir = new_report_dir(self.report_base)
        checker = Checker(self._link, self._ci, groups, theta_deg, str(out_dir), self.sim, env, self._prompt,
                          on_item=lambda it: self.out_q.put(ItemAdded(it)))
        checker.run()
        self.out_q.put(UsbErrors(self._usb_errors()))
        self.out_q.put(RunDone(list(checker.items), checker.overall(), out_dir, checker.aborted))
