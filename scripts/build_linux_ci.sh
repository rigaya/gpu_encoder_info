#!/usr/bin/env bash
set -euo pipefail

bash scripts/build_dist.sh --platform=linux --nvenc=NVEnc --qsvenc=QSVEnc --vceenc=VCEEnc --jobs="${BUILD_JOBS:-$(nproc)}"
dist=dist/linux-x64
# Mesonがビルド用libvaへの探索パスを記録した場合は配布物から取り除く。
for binary in "$dist/gpu_encoder_info" "$dist"/*-probe; do
    rpath=$(patchelf --print-rpath "$binary")
    if [[ -n "$rpath" ]]; then patchelf --remove-rpath "$binary"; fi
done
python3 scripts/check_dependencies.py "$dist"
python3 scripts/smoke_test.py "$dist"
# GPUのないイメージでも、PCIのGPU行と子のローダー失敗の扱いを確認する。
python3 tests/test_loader_errors.py --parent "$dist/gpu_encoder_info" --nvenc "$dist/nvencc-probe" \
    --loader /lib64/ld-linux-x86-64.so.2
