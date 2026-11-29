# gpu_encoder_info
by rigaya

Shows which GPUs can encode H.264 / HEVC / AV1 with NVEnc, QSVEnc and VCEEnc.

## Download
[github releases](https://github.com/rigaya/gpu_encoder_info/releases)

## Usage
Extract all files into the same folder and run `gpu_encoder_info`.

- `--json` ... Output in JSON.
- `--inventory-only` ... GPU一覧とVRAM容量・使用量を表示する。
- `--encode-test` ... Check by actually encoding a few frames.

VRAM使用量はGPUごとに出力し、UMAでは取得できる予約VRAMを対象とします。JSONでは使用量（バイト単位）を`vram.used_bytes`、取得元を`vram.usage_source`に格納します。ドライバーや権限により取得できない場合は`null`になります。

JSONの`gpus[].encoders.nvenc`には、NVEncの診断結果とともに`cuda_compute_capability`（例は`"8.9"`）と`driver_version`（NVIDIAドライバー版の先頭2成分。例は`"617.14"`）が入ります。値を取得できない場合は`null`です。

## Requirements
Windows 10/11 x64, or Linux x64 (glibc 2.29 or later).

## License
MIT. See [gpu_encoder_info_license.txt](gpu_encoder_info_license.txt).
