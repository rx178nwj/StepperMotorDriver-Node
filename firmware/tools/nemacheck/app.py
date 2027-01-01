"""起動処理。`python -m nemacheck [--port COMx] [--sim]`。"""

from __future__ import annotations

import argparse
import sys
from typing import List, Optional


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog="nemacheck", description="NEMA23 ステッピングモータドライバの簡易チェック GUI")
    ap.add_argument("--port", help="COM ポート名（省略時は VID 0483 / PID 5740 のポートを自動検出）")
    ap.add_argument("--sim", action="store_true", help="実機の代わりに擬似デバイスを使う")
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        from PySide6.QtWidgets import QApplication
    except ImportError:
        print("PySide6 が必要です: pip install -r requirements-gui.txt", file=sys.stderr)
        return 1
    from nemagui.app import setup_font

    from .session import Session
    from .window import Window

    app = QApplication.instance() or QApplication(sys.argv[:1])
    setup_font(app)
    session = Session(sim=args.sim)
    try:
        win = Window(session, args.port or "")
        win.show()
        return app.exec()
    finally:
        session.shutdown()
