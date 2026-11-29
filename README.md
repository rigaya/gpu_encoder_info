# gpu_encoder_info
by rigaya

環境をチェックして、NVEnc、QSVEnc、VCEEncが動作するGPUと対応コーデックを確認します。

## ダウンロード
[github releases](https://github.com/rigaya/gpu_encoder_info/releases)

## 使い方
展開して `gpu_encoder_info` をコマンドラインで実行してください。

## オプション
- `--json` ... 調査結果をjson出力します。
- `--inventory-only` ... GPU一覧とVRAM容量・使用量を表示します。
- `--encode-test` ... 実際にエンコードしてチェックします(遅いです)。

VRAM使用量はGPUごとに出力し、UMAでは取得できる予約VRAMを対象とします。JSONでは使用量（バイト単位）を`vram.used_bytes`、取得元を`vram.usage_source`に格納します。ドライバーや権限により取得できない場合は`null`になります。

## 想定動作環境
- Windows 10/11 x64
- Linux x64 (glibc 2.29 以降)

## ライセンス
MIT. 参考: [gpu_encoder_info_license.txt](gpu_encoder_info_license.txt).
