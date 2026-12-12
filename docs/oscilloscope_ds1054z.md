# オシロスコープ RIGOL DS1054Z の PC 制御

RIGOL DS1054Z（4ch / 50 MHz）を USB で PC につなぎ、Python から SCPI コマンドで操作する方法をまとめる。

## 1. 環境

| 項目 | 内容 |
|---|---|
| 本体 | RIGOL DS1054Z、FW 00.04.04.SP4、S/N DS1ZA221001740 |
| ドライバ / VISA | NI-VISA 26.5.0（`winget install NI.ni-visa`） |
| Python | `py`（3.13）+ `pyvisa`、`matplotlib` |
| VISA リソース | `USB0::0x1AB1::0x04CE::DS1ZA221001740::INSTR` |

NI-VISA を入れる前は、デバイスマネージャで「DS1000Z Series」がエラー（Code 28: ドライバ未インストール）になる。
入れたあとは「USB Test and Measurement Device (IVI)」として正常に認識される。

Python パッケージのインストール:

```powershell
py -m pip install pyvisa matplotlib
```

## 2. 接続確認

```powershell
py -c "import pyvisa; print(pyvisa.ResourceManager().open_resource('USB0::0x1AB1::0x04CE::DS1ZA221001740::INSTR').query('*IDN?'))"
```

`RIGOL TECHNOLOGIES,DS1054Z,DS1ZA221001740,00.04.04.SP4` と返れば正常。

## 3. 基本の書き方

```python
import pyvisa

s = pyvisa.ResourceManager().open_resource('USB0::0x1AB1::0x04CE::DS1ZA221001740::INSTR')
s.timeout = 20000                          # 画面写真や波形は時間がかかるので長めにする
s.write(':CHAN1:SCAL 1')                   # 設定はコマンドを送るだけ
print(s.query(':MEAS:ITEM? FREQ,CHAN1'))   # 値を読むときは ? 付きで問い合わせる
```

## 4. よく使うコマンド

| 目的 | コマンド |
|---|---|
| 取り込みの開始・停止・単発 | `:RUN` / `:STOP` / `:SING` |
| 自動調整 | `:AUT` |
| チャンネルの表示 | `:CHAN1:DISP ON` |
| 縦軸の V/div・位置 | `:CHAN1:SCAL 1` / `:CHAN1:OFFS -2` |
| 結合 | `:CHAN1:COUP DC`（または `AC`） |
| プローブ倍率 | `:CHAN1:PROB 10`（×10 プローブのとき） |
| 帯域を 20 MHz に制限 | `:CHAN1:BWL 20M`（ノイズが多いとき） |
| 横軸の s/div・位置 | `:TIM:MAIN:SCAL 5e-6` / `:TIM:MAIN:OFFS 0` |
| トリガの掛け方 | `:TRIG:SWE AUTO`（または `NORM` / `SING`） |
| エッジトリガ | `:TRIG:EDG:SOUR CHAN1` / `:TRIG:EDG:SLOP POS` / `:TRIG:EDG:LEV 1.5` |
| トリガの状態 | `:TRIG:STAT?`（`TD`=掛かった、`WAIT`=待機中、`RUN`、`AUTO`、`STOP`） |
| 測定値 | `:MEAS:ITEM? VPP,CHAN1` |

`:MEAS:ITEM?` で使える主な項目は VMAX, VMIN, VPP, VAVG, VRMS, FREQ, PER, PDUT, RTIM, FTIM。
測定値が `9.9E37` のときは「測定できない」という意味で、信号がない、または画面に周期が入っていない場合に出る。

## 5. 画面写真を保存する

```python
s.write(':DISP:DATA? ON,OFF,PNG')
raw = s.read_raw()
n = int(raw[1:2])                 # IEEE ブロック形式: #<桁数><バイト数><データ>
size = int(raw[2:2 + n])
with open('screen.png', 'wb') as f:
    f.write(raw[2 + n:2 + n + size])
```

## 6. 波形データを読み出す

```python
s.write(':WAV:SOUR CHAN1')
s.write(':WAV:MODE NORM')
s.write(':WAV:FORM BYTE')
p = [float(x) for x in s.query(':WAV:PRE?').split(',')]
xinc, xorg, xref, yinc, yorg, yref = p[4:10]
b = s.query_binary_values(':WAV:DATA?', datatype='B', container=list)
t = [xorg + i * xinc for i in range(len(b))]
v = [(x - yorg - yref) * yinc for x in b]
```

- `NORM` モードでは画面に表示されている 1200 点が取れる。
- もっと細かいデータが欲しいときは、`:STOP` のあとに `:WAV:MODE RAW` に切り替え、`:WAV:STAR` / `:WAV:STOP` で区間を分けてメモリから読み出す。
- 縦の分解能は 8 bit。1 V/div のとき 1 段階は約 0.04 V。

## 7. グラフにする

縦軸はオシロ画面と同じ範囲（中心 −offset、上下 4 マス分）に固定する。
自動調整にすると、1 段階分のノイズが信号のように大きく見えてしまう。

```python
import matplotlib.pyplot as plt

sc = float(s.query(':CHAN1:SCAL?'))
off = float(s.query(':CHAN1:OFFS?'))
fig, ax = plt.subplots(figsize=(10, 3))
ax.plot([x * 1e6 for x in t], v, color='#d4c000', lw=0.9)
ax.set_ylim(-off - 4 * sc, -off + 4 * sc)
ax.set_xlabel('t [us]'); ax.set_ylabel('CH1 [V]'); ax.grid(True)
fig.savefig('waveform.png', dpi=110)
```

チャンネルの色はオシロ画面に合わせると見比べやすい（CH1 黄 `#d4c000`、CH2 水色 `#00b8c8`、CH3 紫 `#c000c0`、CH4 青 `#1f6fff`）。

## 8. このプロジェクトでの測り方の目安

- **STEP/DIR などのパルス**: パルスが出る端子のチャンネルで立ち上がりエッジにトリガを掛ける。`:TRIG:SWE SING` にしてから `:SING` を送ると 1 回分だけ確実に取り込める。
- **繰り返し信号（PWM など）**: 画面に 2〜5 周期入るように s/div を合わせると、FREQ や PDUT が測れる。

## 9. 注意

- **プローブのグラウンドはアース（と USB 経由で PC の GND）につながっている。** 回路の GND 以外の点（相出力、電流検出抵抗の高電圧側など）にグラウンドクリップを付けるとショートする。2 点間の電圧は 2 チャンネルで測って引き算する。
- プローブ本体のスイッチ（×1 / ×10）と `:CHANn:PROB` の設定をそろえる。そろっていないと電圧が 10 倍ずれる。
- `:AUT` を使うと、チャンネルやトリガの設定が書き換わる。
