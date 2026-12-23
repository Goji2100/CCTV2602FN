# CCTV2602FN
ESP32-S3 CCTV (camera)

CCTV2602FN v5.6.7
Freenove ESP32-S3 WROOM)

<p align="center">
  <img src="images/image4.png" width="30%" alt="管理画面">
  <img src="images/image5.png" width="30%" alt="LIVE視聴">
  <img src="images/image6.png" width="30%" alt="再生">
</p>

<p align="center">
  <img src="images/img1.jpg" width="30%" alt="管理画面">
  <img src="images/img2.jpg" width="30%" alt="LIVE視聴">
  <img src="images/img3.jpg" width="30%" alt="再生">
</p>

<p align="center">
  <img src="images/image7.jpg" width="90%" alt="motionEye">
</p>

【概要】

Freenove ESP32-S3 WROOM CAM (8MB OPI PSRAM) 向けの 24/7 常時録画・
Web管理・高速MJPEG再生対応の防犯カメラファームウェアです。
このままでは宅内（ローカルLAN）での運用です。
宅外からのアクセスには、別途 Tailscale（Subnet Router）などの導入が必要です。

【ハードウェア・ピン配置】
- ボード: esp32-s3-devkitc-1 (qio_opi / 8MB OPI PSRAM)
- カメラ (JPEG):
    XCLK=15, SIOD=4, SIOC=5,
    Y2=11, Y3=9, Y4=8, Y5=10, Y6=12, Y7=18, Y8=17, Y9=16,
    VSYNC=6, HREF=7, PCLK=13
- microSD (SD_MMC 1-bit, 40MHz):
    CLK=39, CMD=38, D0=40
- 録画LEDインジケータ:
    GPIO 2 (オンボードLED / アクティブHIGH)

【主な機能】
- 6MB PSRAMリングバッファによる安定録画
- 10分ごとの自動ファイル分割 (yymmdd_hhmmss_x.avi)
  長くすることも可能ですが、再生時にメモリ不足を起こす可能性あり
- SD使用率90%以上で古い録画ファイルを自動削除
- SD書き込みエラー時の詳細ログ出力とラッチ停止 (データ破損防止)
- Web管理画面 (Basic認証: admin / 1234)
    - SD空き容量・使用率、録画中ファイル(黄色・太字、操作欄に赤文字「録画中」)
    - ファイル一覧の新しい順(降順)ソート
    - Wi-Fi RSSI (dBm) とチップ温度 (℃) の表示
    - LIVE視聴 (/snap)
    - 録画再生 (/play):
        - /stream (MJPEG連続再生 + fetch/ReadableStreamで時刻・シークバー完全同期)
        - 絶対時間同期 (25fps基準 / 遅れ時の追い付きスキップ / 1ms刻みの切断チェック待機)
        - idx1テーブルのPSRAMキャッシュ (2x / 4x 再生やシーク時のSDランダムアクセスを削減)
        - 再生速度切替 (1x / 2x / 4x)
        - YouTube風SVG操作ボタン: 再生・停止 / 10秒戻る/進む(|◀◀)(▶▶|) / 1フレーム戻る/進む(|◀)(▶|)
        - 「← 一覧へ戻る」
    - ダウンロード (/download)
- 起動時シリアル待機 (最大5秒) & チップ温度出力

【Web エンドポイント】
- /         : 管理画面トップ
- /snap     : LIVE視聴用JPEG取得
- /rec      : 録画制御 (?cmd=start / ?cmd=stop)
- /play     : 録画再生ページ (?file=xxx.avi)
- /frame    : 単一フレーム取得 (?file=xxx.avi&n=0 / &info=1)
- /stream   : MJPEG連続再生 (?file=xxx.avi&start=0&step=1)
- /download : AVIダウンロード (?file=xxx.avi)
- /delete   : ファイル削除 (POST, file=xxx.avi)
- /sdtest   : SD読込速度テスト (録画停止中のみ)
- /capture  : カメラ取得の一時停止/再開 (診断用)
- /mjpeg    : 外部連携用MJPEGストリーム配信 (ポート81 / 認証なし)
- /wifi     : Wi-Fi設定保存


## v5.5.5
- １ファイルの収録時間のデフォルトを20分にした（旧：10分）
  - 録画ファイルは収録時間に到達するか32,000フレームを記録した時点かどちらかで収録ファイルを切り替える
   （旧：20,000フレーム ＞ 32,000 > 25fps x 20 x 60 = 30,000）

## v5.6.7 の変更点
- motionEye などの外部カメラシステムから接続できるよう、ポート `81` に MJPEG ストリームサーバー（`/mjpeg`）を追加しました
  - **URL:** `http://<ESP32-S3のIPアドレス>:81/mjpeg`
  - **認証:** なし（同一 LAN 内での利用を想定）
  - **備考:** 既存の Web 管理画面（ポート `80`）および SD カード録画機能と並行して動作します
