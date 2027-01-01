"""FAIL した項目の原因の候補（項目 ID ごとの短いヒント）。"""

from __future__ import annotations

import re

HINTS = {
    "A.device_id": "別の機器に接続している／ファームが違う",
    "A.vm": "電源電圧・配線・電流制限を確認（VM は 12 V）",
    "A.vdda": "3.3 V 電源の異常／USB の給電不足",
    "A.mcu_temp": "過熱または内部温度の校正異常",
    "A.board_temp": "NTC の断線・はんだ不良／基板の過熱",
    "A.stack": "ファームのスタック不足の兆候",
    "A.usb_errors": "USB ケーブル・ハブ・ノイズを確認",
    "B.i2c_ok": "AS5600 の配線・コネクタ（J9）の緩み",
    "B.i2c_fail": "I2C の接触不良・ノイズ",
    "B.fail_streak": "AS5600 が応答しない。コネクタ（J9）を挿し直す",
    "B.magnet": "磁石の位置・距離・向きを確認",
    "E.device_id": "CAN の配線・終端（SW2 の CAN_TERM）・ビットレート・アダプタを確認",
    "E.board_id": "BOARD_ID（DIP）の設定違い／同じ ID の基板がある",
    "E.position": "CAN と USB の値の不一致（移動中でないか確認）",
    "E.err_busoff": "終端抵抗・CANH/CANL の配線を確認",
    "E.err_passive": "終端抵抗・CANH/CANL の配線・ビットレートを確認",
    "E.err_rx_overrun": "受信処理の取りこぼし（ファームの負荷）",
    "E.rx_frames": "基板がフレームを受信していない。配線・終端を確認",
    "E.tx_frames": "基板が応答を送れていない。ACK を返す相手・配線を確認",
    "M.pre": "FAULT の原因、VM 電源、角度センサの接続を確認",
    "M.setup": "GEAR_RATIO / STEPS_PER_REV / MICROSTEP の設定を確認",
    "M.enable": "VM・FAULT レジスタを確認",
    "M.move": "FAULT（モータ配線・はんだ）、脱調、リミット停止、COMM_TIMEOUT≠0（USB のみだと停止する）、GEAR_RATIO の設定違いを確認",
    "M.pos": "移動の中断（STOP・リミット・FAULT）／別のマスタからの操作",
    "M.angle": "GEAR_RATIO の設定違い、脱調（電流・負荷）、バックラッシュ、磁石の取り付けを確認",
    "M.sign": "回転方向が逆。FLAGS bit0（DIR 反転）・bit2（センサ DIR、PA7_MODE=1 のとき）・モータ配線を確認",
    "M.return": "脱調・バックラッシュ・中断。軸の位置を確認してから再実行",
    "M.restore": "基板の状態を確認し、必要なら VM 電源を切る",
    "M.pre_angle": "角度センサの接続を確認",
    "X.abort": "ユーザーが中止した",
}


def hint_for(item_id: str) -> str:
    if item_id.endswith(".error"):
        return "通信異常の可能性。USB ケーブル・基板の電源を確認して再接続"
    # M.leg1_angle -> M.angle
    return HINTS.get(re.sub(r"^M\.leg\d_", "M.", item_id), "")
