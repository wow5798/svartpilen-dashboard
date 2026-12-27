# Svartpilen 701 ダッシュボード

Husqvarna Svartpilen 701（2019年式）用のサブメーター。
Waveshare ESP32-S3-Touch-LCD-4.3B（800×480）に、車両CAN・iPhone・IMUから取った情報を表示する。

![メイン画面](docs/images/IMG_1458.JPG)

| 項目 | 内容 |
|---|---|
| ボード | Waveshare ESP32-S3-Touch-LCD-4.3B（B版）。ESP32-S3、PSRAM 8 MB、Flash 16 MB |
| 表示 | 4.3インチ RGB LCD 800×480、GT911タッチ |
| UI | LVGL 9（`esp_lvgl_adapter`） |
| SDK | ESP-IDF 5.5.6 |
| CAN | TWAI、500 kbit/s、**受信専用（LISTEN ONLY）** |
| iPhone連携 | BLE（NimBLE）：時刻（CTS）、再生中の曲（AMS）、通知（ANCS）、曲送り（HID） |
| IMU | LSM6DSOX（I2C 0x6A/0x6B）または MPU-6050（I2C 0x68）、STEMMA QT。起動時に自動検出し、両方つながっていればLSM6DSOXを優先 |

## 安全上の約束

- CANは常に `TWAI_MODE_LISTEN_ONLY`。フレームの送信、ACK、ECUへの書き込みや診断コマンドは一切しない。
- 基板のCAN終端抵抗（120Ω、DIPスイッチ上段）は**OFF**のまま。車両側に終端は既にある。
- CAN信号の意味や倍率は、実車ログかユーザーの確認がない限り確定しない。
- WDTを無効にしたり、タイムアウトを安易に延ばしたりしない。

詳しくは [CAN_DATASHEET.md](CAN_DATASHEET.md) を参照。

## 画面

画面は3枚。メイン画面から左右にスワイプして切り替える。
どの画面でも（RIDE HISTORYの詳細・走行ラインを含む）**下にスワイプするとスクリーンショット**をSDの `SHOTS/SSnnnnn.JPG` に保存する（800×480、JPEG 品質90）。iPhoneへはBLEで送れる（下記「スクリーンショットをiPhoneへ」）。

```
 [リーン角] ←右スワイプ─ [メイン] ─左スワイプ→ [RIDE HISTORY]
```

### メイン画面

| 場所 | 表示 | 情報源 |
|---|---|---|
| ヘッダー | `SVARTPILEN 701`、燃料計（10セグメント＋残量L）、時計、CAN状態 | 燃料：推定（下記）。時計：iPhone CTS |
| 通知帯 | 着信中・LINE・不在着信（iPhoneの通知が消えると消える。スマホ／LINEアイコン付き） | ANCS |
| ENGINE RPM | 回転数バー、数値 | `0x120` D0-D1 |
| SPEED | 車速（km/h） | `0x12B` 前輪速 ÷17.49（前輪が0なら後輪） |
| GEAR | N（緑）、1〜6（オレンジ） | `0x129` D0 上位4bit |
| COOLANT | 水温（℃） | `0x540`（D0=02）D6-D7 ÷10 |
| RIDE TIME | 今日の走行時間 | 車速 1 km/h 以上の時間 |
| THROTTLE | スロットル開度 | `0x120` |
| DISTANCE | 今日の走行距離 | 車輪速の積分 |
| 曲名の行 | 再生中の曲名（白）、残り時間 | AMS |

- 燃料計を1.5秒長押しすると給油画面（REFUEL）が開く。実際の給油量を入れて `SET FULL` を押すと満タンになり、燃費係数を学習する。詳しくは [main/README_FUEL_GAUGE.md](main/README_FUEL_GAUGE.md)。
- 通知表示の詳しい仕様は [main/README_FOOTER_NOTICE.md](main/README_FOOTER_NOTICE.md)。

### リーン角画面（メインから右スワイプ）

![リーン角画面](docs/images/IMG_1456.JPG)

- バイクの正面図のワイヤーフレームが、リーン角に合わせて傾く。
- 左上にRPMバーとギア、右上に車速。
- 左右それぞれ、起動（またはリセット）から**最大角だったコーナー**（MAX L / R）を表示する。
  - コーナーは、10 km/h以上でリーン角が15°以上になったところから、5°未満に戻るまで（前後1.6秒を含む、最長32秒）。0.2秒以上続いた最大角が15°未満なら数えない。
  - 枠の中にそのコーナーの走行ライン（進入方向が上、白丸が入口、大きい白丸が最大角の地点、色はリーン角：<10°灰、10°緑、20°黄、30°橙、40°以上赤）。
  - 下に最大角を大きく、その外側に最大角の時の車速・RPM・ギア。より深いコーナーを抜けると入れ替わる。
  - まだ無い間は枠に `MAX CORNER L / R` と出る。
- 目盛り上の灰色の印は、起動（またはリセット）からの左右の最大角（10 km/h以上で0.2秒以上続いた角度だけ）。
- ボタン
  - `MAX RESET`：最大角の印と最大コーナーをリセット（DI0ボタンの短押しでも同じ）
  - `UPRIGHT`：校正 1。車体をまっすぐ立てて静止させて押す
  - `LEAN L`：校正 2。車体を左（サイドスタンド側）に傾けて押す
- 校正結果はNVSに保存されるので、取り付け向きは問わない。校正はセンサーごとに別々に保存される（MPU-6050は `imu` / `cal`、LSM6DSOXは `imu` / `cal_lsm`）ので、センサーを替えたらそのセンサーで校正し直す。LSM6DSOX の取り付け・校正・確認の手順は [docs/lsm6dsox-setup.md](docs/lsm6dsox-setup.md)。

### RIDE HISTORY（メインから左スワイプ）

1日1行の走行履歴。1ページ9行で、先頭の行が今日（日付がオレンジ）。

![RIDE HISTORY](docs/images/IMG_1455.JPG)

| 列 | 内容 |
|---|---|
| DATE | 日付と曜日（`2026/12/07 (月)`、日曜は赤、土曜は青） |
| DISTANCE | 距離（km） |
| SPEED：AVG | 60 km/h以上で走っている間の平均速度（km/h） |
| SPEED：MAX | 最高速度（km/h、約0.5秒で平滑化） |
| LEAN：AVG L / R | 左右それぞれ、5°以上傾いている間の平均リーン角 |
| LEAN：MAX L / R | 左右それぞれの最大リーン角（0.2秒以上続いた角度だけ） |
| RIDE TIME | 走行時間（車速 1 km/h 以上）。`1h 5m` 形式 |

SPEEDの列は水色、LEANの列は黄緑で表示する。

- リーン角は10 km/h以上の時だけ数える（サイドスタンドや駐車時の傾きを除くため）。
- 記録が足りない値は `--`。平均速度は1分未満、平均リーン角は10秒未満のとき。
- 一番下に今月の合計（距離・時間は合計、MAXは月の最大）。
- 上スワイプで古い日へページ送り（最後のページの次は先頭＝今日に戻る）、右スワイプでメインに戻る。
- 行をタップすると詳細が出る（月の合計の行も可）。MAX SPEEDの時のギア・回転数・リーン角（+が右）と、左右それぞれ最大リーン角の時のギア・回転数・車速。2026-12-09より前の日は `--`。どこかをタップで閉じる。

  ![RIDE HISTORYの詳細](docs/images/IMG_1454.JPG)

- 詳細でMAX LEAN L / Rのカードをタップすると、その最大リーン角の前後約10秒（計20秒、5 Hz）の走行ラインが出る。
  - ジャイロのヨーレート（真の鉛直軸まわり）と車輪速から推測航法で描く。GPSは無いので地図ではなく「曲がり方の形」。進入方向を上にする。
  - 線の色はその地点のリーン角（<10°灰、10°緑、20°黄、30°橙、40°以上赤）。白丸がSTART、縁取りの丸が最大角の地点。右下に縮尺。
  - その日の最大角を更新するたびに取り直し、更新から10秒後に確定する。保存は新しい30日分（`history` パーティションの `tracks`）。月の行には無い。
- 行を長押しすると削除の確認が出る。過去の日は削除、今日の行は今日の記録を0に戻す。
- 距離が100 m未満（0.0 km）の日は記録しない。

## ハードウェア

### 使用部品

| 部品 | 用途 |
|---|---|
| [Waveshare ESP32-S3-Touch-LCD-4.3B](https://docs.waveshare.com/ESP32-S3-Touch-LCD-4.3B) | 本体（ESP32-S3、4.3インチ 800×480 タッチLCD、CANトランシーバー） |
| [Adafruit MPU-6050 6 DoF Accel and Gyro Sensor（STEMMA QT / Qwiic）](https://www.adafruit.com/product/3886) | リーン角用のIMU |
| Adafruit LSM6DSOX 9 DoF（製品4517、LSM6DSOX+LIS3MDL、STEMMA QT） | リーン角用のIMU（MPU-6050の置き換え候補。地磁気は使わない） |
| [シリコーンゴム マルチコア シールドケーブル](https://ja.aliexpress.com/item/1005008002305022.html) | 車両との配線 |
| [住友電装 090型 HM 防水 6極 カプラー](https://www.amazon.co.jp/dp/B071199NND) | 車両側との接続 |
| microSD 64 GB（FAT32） | 走行履歴のCSV書き出し |

### 接続

| 接続 | ピン | 備考 |
|---|---|---|
| CAN TX / RX | GPIO15 / GPIO16 | 基板上のトランシーバー。TXは使わない |
| I2C | GPIO8（SDA）/ GPIO9（SCL） | タッチ、CH422G、IMUで共用 |
| DI0ボタン | CH422G EXIO0 | DI0とGNDの間に無電圧接点のボタン |
| DI1ボタン | CH422G EXIO5 | DI1とGNDの間に無電圧接点のボタン。押すたびに画面が循環する |
| microSD（SPI） | GPIO11（MOSI）/ GPIO12（SCK）/ GPIO13（MISO）、CSはCH422G EXIO4 | CSはマウント後ずっとLow（マウント前にCS Highで空クロックを送って同期）。MISOは内部プルアップ必須（無いとCRCエラー）。10 MHz。DI0の読み取りとはロックで排他 |

- **DI0ボタン**：短押しで次の曲、0.7秒長押しで前の曲（BLE HID）。リーン角画面を開いている間の短押しは最大角のリセット、設定（GoProプリセット）画面での短押しは次のプリセットへの切替（未接続時は接続）になる。
- **DI1ボタン**：押すたびに DASH → HISTORY → SETTINGS → LEAN と画面が循環する。
- **電源**：バイクのUSB電源から取る。MacのUSBだけで動かすと画面が上下にずれることがあった。
- GPIO全体の割り当ては [esp32-s3-touch-lcd-43b-gpio-datasheet.md](esp32-s3-touch-lcd-43b-gpio-datasheet.md) を参照。B無し版とは割り当てが違う。

## iPhoneとの接続

1. BLEスキャナーアプリ（BLE Scannerなど）で `SVARTPILEN-701` に接続する。iOSの 設定 > Bluetooth の「その他のデバイス」には出てこない。
2. ダッシュボードの画面に6桁のコードが出るので、iPhoneに出る入力欄に入れてペアリングする（パスキー認証）。
3. ペアリング後に出てくる「システム通知を共有」をオンにする（ANCS）。
4. 以後は 設定 > Bluetooth の「自分のデバイス」に載り、自動で再接続して、接続のたびに時刻を合わせる。

- コードを入れずにペアリングした機器（Just Works）や、以前の方式で登録した機器は、暗号化した時点で登録を消して切断する。その場合はiPhoneで登録を解除してから、コードでペアリングし直す。
- スクリーンショット転送のサービスは、パスキー認証済みの接続からしか読み書きできない。
- 接続は1台だけ。iPhoneとつながっている間は接続不可のアドバタイズしか出さない。

専用アプリは不要（最初の接続にBLEスキャナーアプリを使うだけ）。時刻が一度も合っていない間は、走行距離・時間を「日付未確定」として貯めておき、時刻が合った時点でその日に足す。

## データの保存

| 保存先 | 内容 | 書き込むタイミング |
|---|---|---|
| NVS `trip` / `state` | 今日の距離・時間・速度・リーン角 | 最大60秒ごと（100 m か 60秒分たまったら）、停車5秒後、日付の確定時と変更時 |
| `history` パーティション（NVS、64 KB） | 1日1キーで過去の日（キー名 `yyyymmdd`） | 日付が変わった時に前日分を1回だけ |
| NVS `fuel` | 燃料残量、学習した係数 | trip と同じ方針。リセット時は即時 |
| NVS `imu` / `cal`・`cal_lsm` | IMUの校正（センサーごと） | 校正した時 |
| NVS `diag` | 異常リセットの回数と最後の原因 | 起動時 |
| `coredump` パーティション | クラッシュ時のコアダンプ | クラッシュ時 |
| microSD `SHOTS/` | スクリーンショット | 下スワイプ時 |
| microSD `LEAN/LEANnnnn.CSV` | リーン角診断ログ（1Hz、起動ごとに新規）。活用手順は `docs/lean-log-guide.md` | 走行中2秒ごとに追記 |
| microSD `RIDES.CSV` | 過去の日の履歴（CSV、新しい日が先頭）。`history` パーティションの写し | 起動時と、日の記録・削除のたびに全体を書き直す |

保存形式を変えても、古い形式のデータはそのまま読み込める。

`RIDES.CSV` の列：`date, weekday, distance_km, ride_time_min, avg_speed_kmh, max_speed_kmh, avg_lean_l_deg, avg_lean_r_deg, max_lean_l_deg, max_lean_r_deg`、続けて最高速度の時の `gear, rpm, lean_deg`、最大リーン角L・Rの時の `gear, rpm, kmh`。画面で `--` になる値は空欄。今日の分は日付が変わって履歴に入った時に加わる。カードはフォーマットしない（FAT32で用意する）。

## ソース構成

| ファイル | 役割 |
|---|---|
| `main/main.c` | メイン画面、スワイプ、各モジュールの起動 |
| `main/can_bus.c` | TWAI受信（LISTEN ONLY）、スナップショット |
| `main/can_decoder.c` | RPM・ギア・車輪速・水温などのデコード |
| `main/can_diag.c` | 診断用：CANのバイト変化をログに出す（`CONFIG_SVARTPILEN_CAN_DIAG_LOG`） |
| `main/trip_odometer.c` | 今日の距離・時間・速度・リーン角の集計と保存 |
| `main/ride_history.c` | 日ごとの履歴（`history` パーティション） |
| `main/history_view.c` | RIDE HISTORY画面 |
| `main/imu_lean.c` | IMU（LSM6DSOX / MPU-6050）からリーン角を計算、校正、フリーズ復旧 |
| `main/lean_view.c` | リーン角画面 |
| `main/fuel_gauge.c` | 仮想燃料計 |
| `main/ble_time.c` | BLE接続管理、CTSで時刻合わせ |
| `main/ble_ams.c` / `ble_ancs.c` / `ble_hid.c` | 曲名、通知、曲送り |
| `main/ble_shot.c` | スクリーンショットのBLE転送（GATTサーバー） |
| `docs/shots.html` | 転送を受け取るWebページ（Bluefyで開く） |
| `main/di_button.c` | DI0ボタン |
| `main/sd_card.c` | microSDのマウント、履歴のCSV書き出し、スクリーンショット保存 |
| `main/fw_update.c` | SDカードからのファームウェア更新、更新後の確定 |
| `main/sys_diag.c` | リセット原因、スタック・ヒープ残量のログ |
| `components/waveshare_rgb_lcd_port.c` | LCD・タッチ・I2Cの初期化 |

### リーン角の計算

ジャイロのロール角速度を積分し、ゆっくり基準値に引き寄せる。

- 停車中：加速度から求めた重力の傾き（時定数 0.5秒）
- 走行中：`atan(車速 × ヨーレート / g)`（時定数 2秒、車速はCANの車輪速）

ジャイロのバイアス（ゼロ点のズレ）は次の2つの場面で少しずつ学習する。ヨーレートのバイアスは走行中の基準値を速度に比例してずらす（2 dps・72 km/hで約4°）ため、直進時の偽のバンク角の主因になる。

- 停車して静止しているとき（エンジンのアイドリング振動でも学習できるよう判定は緩め）
- 20 km/h以上で直進・直立が数秒続いたとき（直立は加速度で判定するので、表示がずれていても学習は止まらない）

センサーが応答しなくなった場合（フリーズ、コネクタの接触不良など）は、再初期化を試み、続くようならI2Cバスのリセットも行う。シリアルログには毎秒 `lean= acc= ref= roll= yaw= bias_u= str= v=` が出るので、直進時の `yaw=` のずれやバイアス学習の成立（`str=` の蓄積）を確認できる。

## ビルドと書き込み

```bash
source ~/.espressif/v5.5.6/esp-idf/export.sh
idf.py build
idf.py -p /dev/cu.usbmodem1101 flash
```

- Kconfig（`main/Kconfig.projbuild`、`sdkconfig.defaults`）を変えた後は `idf.py reconfigure`。
- シリアルポートを開くとボードがリセットされる。

### アプリサイズの上限

`CONFIG_SPIRAM_XIP_FROM_PSRAM` でアプリのコードとrodataを起動時にPSRAMへコピーする。
フレームバッファやLVGLのヒープも同じPSRAMを使うので、**アプリは約3.3 MB以下**に保つ。
6.7 MBのビルドは、フレームバッファを確保できずに起動を繰り返した（現在は約2.6 MB）。
大きなフォントや画像を足す前にサイズを確認すること。

### 日本語フォント

曲名と通知は BIZ UDゴシック 28 px、2 bpp（`main/font_jp_title_28.c`）の1つだけを使う。
`main/generate_jp_title_font.ps1` で生成する（`lv_font_conv`）。
生成後、`lvgl/lvgl.h` のインクルードを `lvgl.h` に直す。

### 主な設定

| 設定 | 理由 |
|---|---|
| `CONFIG_LCD_RGB_RESTART_IN_VSYNC` / `CONFIG_LCD_RGB_ISR_IRAM_SAFE` | Flash書き込み中などに画面がずれないようにする |
| ピクセルクロック 14 MHz | 同上 |
| `CONFIG_SVARTPILEN_CAN_BITRATE` | CANの速度（500 kbit/s） |
| `CONFIG_SVARTPILEN_CAN_DIAG_LOG` | CANのバイト変化ログ（診断用） |
| `CONFIG_SVARTPILEN_CAN_LOG_12B` / `_540` | 個別IDのログ（通常はオフ） |

## パーティション

| 名前 | 種類 | サイズ |
|---|---|---|
| nvs | nvs | 24 KB |
| phy_init | phy | 4 KB |
| ota_0 | app | 4 MB（旧factoryと同じ位置） |
| coredump | coredump | 128 KB |
| history | nvs | 64 KB |
| otadata | ota | 8 KB |
| ota_1 | app | 4 MB |

nvs・coredump・historyの位置は以前と同じなので、テーブルを変えても保存データは残る。

## スクリーンショットをiPhoneへ

iPhoneのSafariはWeb Bluetoothに非対応なので、Web Bluetooth対応ブラウザ **Bluefy** で `docs/shots.html` を開く。

1. ダッシュボードとiPhoneがつながった状態で、Bluefyでページを開いて「接続」を押し、`SVARTPILEN-701` を選ぶ。
2. 一覧から「開く」で受信し、「写真に保存 / 共有」（または画像の長押し）で写真に保存する。
3. 要らない画像は、一覧か表示中の画像の「削除」で、確認のあとダッシュボードのSDカードから消す（1枚ずつ）。番号は使い回さない。

- ダッシュボードはiPhoneとつながっている間も、名前だけの接続不可アドバタイズ（300 ms）を続ける。Bluefyはそれを見つけ、既存のBLEリンクでGATTを使う。
- サービス `5a1e0001-7b3c-4c8e-9d2f-6a1b2c3d4e5f`：LIST（読み出し、ファイル一覧）、CTRL（書き込み `GET SSnnnnn.JPG` / `DEL SSnnnnn.JPG`）、DATA（通知、`[offset u32][データ]`、`0xFFFFFFFF`+サイズで開始、`0xFFFFFFFE`でエラー、`0xFFFFFFFD`で削除完了）。消せるのは `SHOTS/` の `SSnnnnn.JPG` だけ。

## SDカードからのファームウェア更新

1. `idf.py build` でできる `build/lvgl_v9_demo.bin` を、SDカードの直下に `UPDATE.BIN` という名前でコピーする。
2. カードを挿して電源を入れる。起動時に `FIRMWARE UPDATE nn %` と出て、もう一方のOTA領域に書き込み、再起動する。
3. 書き込んだファイルは `UPDATED.BIN` に名前が変わる（同じファイルで繰り返さない）。別のプロジェクトのファイルや壊れたファイルは `UPDATE.BAD` になる。動いているものと同じファームウェアなら書き込まずに `UPDATED.BIN` にする。

新しいファームウェアは起動後20秒動いた時点で確定する。それより前にリセットやクラッシュが起きると、ブートローダーが前のファームウェアに戻す（`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`）。

## 未対応・今後の予定

- リーン角の値を実走で確かめる。
- Googleマップのナビ通知（ANCS）の確認。
- ウインカーはCANに出ていないので表示しない。
