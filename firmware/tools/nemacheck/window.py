"""画面（1 枚）。通信は session.Session が行い、QTimer で結果を取り出して表示する。"""

from __future__ import annotations

import queue
from typing import Dict, Optional

from PySide6.QtCore import Qt, QTimer
from PySide6.QtGui import QBrush, QColor
from PySide6.QtWidgets import (QAbstractItemView, QCheckBox, QComboBox, QDoubleSpinBox, QGroupBox, QHBoxLayout,
                               QHeaderView, QLabel, QMessageBox, QPushButton, QTableWidget, QTableWidgetItem,
                               QVBoxLayout, QWidget)

from nemadbg import selftest as st
from nemadbg.link import find_ports

from . import runner, session as ses
from .hints import hint_for

COLUMNS = ("項目ID", "名前", "値", "基準", "判定", "備考", "原因の候補")
RESULT_COLORS = {st.FAIL: "#ffc7c7", st.PASS: "#d4f4d4", st.SKIP: "#e8e8e8"}
GROUP_LABELS = {"A": "A 基本状態", "B": "B 角度センサ", "E": "E CAN", "M": "M 動作確認（モータが動く）"}
DEFAULT_CHECKED = "AB"


def usb_error_text(values: Dict[str, int]) -> str:
    if not values:
        return "読めません"
    total = sum(values.values())
    if not total:
        return "0"
    return f"{total}（" + ", ".join(f"{k}={v}" for k, v in values.items() if v) + "）"


class Window(QWidget):
    def __init__(self, session: ses.Session, port: str = "", ports=find_ports) -> None:
        super().__init__()
        self.session = session
        self._ports = ports
        self._fixed_port = port
        self.connected = False
        self.running = False
        self.setWindowTitle("nemacheck - ドライバ基板チェック" + ("（シミュレータ）" if session.sim else ""))
        self.resize(1200, 700)

        root = QVBoxLayout(self)

        conn = QGroupBox("接続")
        cv = QVBoxLayout(conn)
        row = QHBoxLayout()
        self.port_combo = QComboBox()
        self.port_combo.setEditable(True)
        self.port_combo.setMinimumWidth(140)
        self.refresh_btn = QPushButton("再検索")
        self.connect_btn = QPushButton("接続")
        self.disconnect_btn = QPushButton("切断")
        for w in (QLabel("ポート"), self.port_combo, self.refresh_btn, self.connect_btn, self.disconnect_btn):
            row.addWidget(w)
        row.addStretch()
        cv.addLayout(row)
        self.info_label = QLabel("未接続")
        self.hint_label = QLabel("")
        self.hint_label.setWordWrap(True)
        self.hint_label.setTextInteractionFlags(Qt.TextSelectableByMouse)
        self.hint_label.setStyleSheet("color: #b00020;")
        cv.addWidget(self.info_label)
        cv.addWidget(self.hint_label)
        root.addWidget(conn)

        sel = QGroupBox("チェック項目")
        sh = QHBoxLayout(sel)
        self.checks: Dict[str, QCheckBox] = {}
        for g in runner.SELECTABLE:
            box = QCheckBox(GROUP_LABELS[g])
            box.setChecked(g in DEFAULT_CHECKED)
            self.checks[g] = box
            sh.addWidget(box)
        self.theta_spin = QDoubleSpinBox()
        self.theta_spin.setRange(runner.THETA_MIN_DEG, runner.THETA_MAX_DEG)
        self.theta_spin.setValue(runner.THETA_DEFAULT_DEG)
        self.theta_spin.setSuffix(" deg")
        sh.addWidget(QLabel("M の往復角 θ ±"))
        sh.addWidget(self.theta_spin)
        sh.addStretch()
        self.run_btn = QPushButton("チェック開始")
        self.abort_btn = QPushButton("中止")
        self.abort_btn.setStyleSheet("font-weight: bold;")
        sh.addWidget(self.run_btn)
        sh.addWidget(self.abort_btn)
        root.addWidget(sel)

        self.table = QTableWidget(0, len(COLUMNS))
        self.table.setHorizontalHeaderLabels(COLUMNS)
        self.table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.table.setWordWrap(True)
        self.table.verticalHeader().setVisible(False)
        head = self.table.horizontalHeader()
        head.setSectionResizeMode(QHeaderView.Interactive)
        head.setStretchLastSection(True)
        for i, w in enumerate((110, 230, 120, 160, 50, 250)):
            self.table.setColumnWidth(i, w)
        root.addWidget(self.table, 1)

        self.overall_label = QLabel("総合判定: -")
        self.overall_label.setStyleSheet("font-size: 16px; font-weight: bold;")
        self.report_label = QLabel("レポート: -")
        self.report_label.setTextInteractionFlags(Qt.TextSelectableByMouse)
        root.addWidget(self.overall_label)
        root.addWidget(self.report_label)

        self.refresh_btn.clicked.connect(self.refresh_ports)
        self.connect_btn.clicked.connect(self.do_connect)
        self.disconnect_btn.clicked.connect(session.request_disconnect)
        self.run_btn.clicked.connect(self.do_run)
        self.abort_btn.clicked.connect(self.do_abort)

        self.confirm = self._confirm_dialog     # 試験で差し替える
        self._timer = QTimer(self)
        self._timer.timeout.connect(self.poll)
        self._timer.start(30)

        self.refresh_ports()
        self._update_buttons()
        session.start()
        if session.sim or port or self.port_combo.count() <= 1:
            self.do_connect()       # ポートが無ければ理由を表示する。複数あるときは選ばせる

    # ---- 操作 ----

    def refresh_ports(self) -> None:
        self.port_combo.clear()
        if self.session.sim:
            self.port_combo.addItem("sim")
            return
        try:
            found = self._ports()
        except Exception as e:
            found = []
            self.hint_label.setText(f"ポートを列挙できません: {e}")
        if self._fixed_port:
            found = [self._fixed_port] + [p for p in found if p != self._fixed_port]
        self.port_combo.addItems(found)

    def do_connect(self) -> None:
        port = "" if self.session.sim else self.port_combo.currentText().strip()
        self.hint_label.setText("")
        self.info_label.setText("接続中 ...")
        self.connect_btn.setEnabled(False)
        self.session.request_connect(port)

    def do_run(self) -> None:
        groups = "".join(g for g, box in self.checks.items() if box.isChecked())
        if not groups:
            self.hint_label.setText("チェック項目を選んでください")
            return
        self.hint_label.setText("")
        self.table.setRowCount(0)
        self.overall_label.setText("総合判定: 実行中 ...")
        self.overall_label.setStyleSheet("font-size: 16px; font-weight: bold;")
        self.report_label.setText("レポート: -")
        self.running = True
        self._update_buttons()
        self.session.request_run(groups, self.theta_spin.value())

    def do_abort(self) -> None:
        self.abort_btn.setEnabled(False)
        self.session.abort()

    def _confirm_dialog(self, text: str) -> bool:
        ans = QMessageBox.warning(self, "モータを動かします", text, QMessageBox.Yes | QMessageBox.No, QMessageBox.No)
        return ans == QMessageBox.Yes

    # ---- 通信スレッドからの通知 ----

    def poll(self) -> None:
        while True:
            try:
                msg = self.session.out_q.get_nowait()
            except queue.Empty:
                return
            self.handle(msg)

    def handle(self, msg: object) -> None:
        if isinstance(msg, ses.Connected):
            ci = msg.info
            self.connected = True
            self._info = (f"接続中: {msg.port}   BOARD_ID={ci.board_id}   FW {ci.fw_major}.{ci.fw_minor}   "
                          f"DEVICE_ID=0x{ci.device_id:02X}")
            self._show_info(msg.usb_errors)
        elif isinstance(msg, ses.UsbErrors):
            if self.connected:
                self._show_info(msg.values)
        elif isinstance(msg, ses.ConnectFailed):
            self.connected = False
            self.info_label.setText("未接続")
            self.hint_label.setText(msg.text)
        elif isinstance(msg, ses.Disconnected):
            self.connected = False
            self.info_label.setText("未接続")
        elif isinstance(msg, ses.ItemAdded):
            self.add_row(msg.item)
        elif isinstance(msg, ses.Confirm):
            ok = False
            try:
                ok = self.confirm(msg.text)
            finally:
                msg.answer(ok)
        elif isinstance(msg, ses.RunDone):
            self.running = False
            self.table.setRowCount(0)
            for it in msg.items:
                self.add_row(it)
            self.overall_label.setText(f"総合判定: {msg.overall}" + ("（中止）" if msg.aborted else ""))
            self.overall_label.setStyleSheet(
                f"font-size: 16px; font-weight: bold; background: {RESULT_COLORS[msg.overall]};")
            self.report_label.setText(f"レポート: {msg.report_dir}（report.txt / report.json）")
            failed = [i.note for i in msg.items if i.id == "M.return" and i.result == st.FAIL]
            self.hint_label.setText(failed[0] if failed else "")
        elif isinstance(msg, ses.RunFailed):
            self.running = False
            self.overall_label.setText("総合判定: 実行できませんでした")
            self.hint_label.setText(msg.text)
        self._update_buttons()

    def _show_info(self, usb_errors: Dict[str, int]) -> None:
        self.info_label.setText(f"{self._info}   USB通信エラー数: {usb_error_text(usb_errors)}")

    def add_row(self, it: st.Item) -> None:
        row = self.table.rowCount()
        self.table.insertRow(row)
        value = "-" if it.value is None else (f"{it.value:.4g}" if isinstance(it.value, float) else str(it.value))
        if it.unit and it.value is not None:
            value += f" {it.unit}"
        hint = hint_for(it.id) if it.result == st.FAIL else ""
        color: Optional[str] = RESULT_COLORS.get(it.result)
        for col, text in enumerate((it.id, it.name, value, it.limit or "-", it.result, it.note, hint)):
            cell = QTableWidgetItem(text)
            cell.setToolTip(text)
            if color and (it.result == st.FAIL or col == 4):
                cell.setBackground(QBrush(QColor(color)))
                cell.setForeground(QBrush(QColor("#000000")))
            self.table.setItem(row, col, cell)
        self.table.resizeRowToContents(row)
        self.table.scrollToBottom()

    def _update_buttons(self) -> None:
        idle = not self.running
        self.connect_btn.setEnabled(idle)
        self.disconnect_btn.setEnabled(idle and self.connected)
        self.refresh_btn.setEnabled(idle and not self.session.sim)
        self.port_combo.setEnabled(idle and not self.session.sim)
        self.run_btn.setEnabled(idle and self.connected)
        self.abort_btn.setEnabled(self.running)
        self.theta_spin.setEnabled(idle)
        for box in self.checks.values():
            box.setEnabled(idle)

    def closeEvent(self, event) -> None:   # type: ignore[no-untyped-def]
        """実行中なら中止し、STOP -> DISABLE と復元が終わるのを待ってから閉じる。"""
        self._timer.stop()
        self.session.shutdown()
        super().closeEvent(event)
