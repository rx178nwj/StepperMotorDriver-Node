"""接続できないときの原因の手がかり（Qt には依存しない）。"""

from __future__ import annotations

from typing import Callable, List, Optional

from nemadbg import dfu
from nemadbg.link import LinkError

DFU_CAN_HINT = "DFU 書き込み時は CAN ケーブルを抜いてください。"


def dfu_present(tools: Optional[dfu.DfuTools] = None) -> Optional[bool]:
    """DFU デバイス（0483:DF11）の有無。STM32_Programmer_CLI が無ければ None（確認できない）。"""
    tools = tools or dfu.DfuTools()
    cli = tools.which()
    if cli is None:
        return None
    return dfu.is_dfu_listed(tools.run(cli))


def no_port_message(dfu_check: Callable[[], Optional[bool]] = dfu_present) -> str:
    found = dfu_check()
    lines = ["基板の COM ポート（0483:5740）が見つかりません。"]
    if found:
        lines.append("DFU モード（0483:DF11）のデバイスがあります。書き込み後に電源を入れ直してください。")
    elif found is None:
        lines.append("DFU モード（0483:DF11）のままの可能性があります（STM32_Programmer_CLI が無いため未確認）。")
    else:
        lines.append("DFU モードのデバイスもありません。基板の電源と USB ケーブルを確認してください。")
    lines.append(DFU_CAN_HINT)
    return "\n".join(lines)


def multiple_ports_message(ports: List[str]) -> str:
    return "該当ポートが複数あります。ポートを選んでください: " + ", ".join(ports)


def is_busy_error(e: BaseException) -> bool:
    text = str(e)
    return isinstance(e, PermissionError) or any(
        s in text for s in ("PermissionError", "Access is denied", "アクセスが拒否", "Resource busy"))


def error_message(port: str, e: BaseException) -> str:
    """ポートを開く・CONNECT するときの例外の説明。"""
    if is_busy_error(e):
        head = f"{port} は他のアプリが使用中です（nemagui、nemadbg、ターミナルなどを閉じてください）。"
    elif isinstance(e, LinkError):
        head = f"{port} から応答がありません。基板の電源・ファームを確認し、USB を挿し直してください。"
    else:
        head = f"{port} に接続できません。"
    return "\n".join([head, f"詳細: {e}", DFU_CAN_HINT])
