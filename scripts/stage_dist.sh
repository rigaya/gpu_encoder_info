#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
platform=""
nvenc=""
qsvenc=""
vceenc=""
ffmpeg_nvenc_prefix="${FFMPEG_PROBE_NVENC_PREFIX:-}"
build_root="${PROJECT_DIR}/.build"

usage() {
    echo 'Usage: stage_dist.sh --platform=linux|windows --nvenc=PATH --qsvenc=PATH --vceenc=PATH [--build-root=PATH] [--ffmpeg-nvenc-prefix=PATH]'
}

fail() {
    echo "$*" >&2
    exit 1
}

for arg in "$@"; do
    case "$arg" in
        --platform=*) platform="${arg#*=}" ;;
        --nvenc=*) nvenc="${arg#*=}" ;;
        --qsvenc=*) qsvenc="${arg#*=}" ;;
        --vceenc=*) vceenc="${arg#*=}" ;;
        --ffmpeg-nvenc-prefix=*) ffmpeg_nvenc_prefix="${arg#*=}" ;;
        --build-root=*) build_root="${arg#*=}" ;;
        --help|-h) usage; exit 0 ;;
        *) fail "Unknown option: $arg" ;;
    esac
done

case "$platform" in
    linux|windows) ;;
    *) usage >&2; fail "Set --platform to linux or windows" ;;
esac

for name in nvenc qsvenc vceenc; do
    [[ -n "${!name}" && -d "${!name}" ]] || fail "Set --${name} to the encoder source directory"
    printf -v "$name" '%s' "$(realpath -- "${!name}")"
done
[[ -n "$build_root" ]] || fail "Set --build-root to a non-empty path"
build_root="$(realpath -m -- "$build_root")"

license_src=(
    "${PROJECT_DIR}/gpu_encoder_info_license.txt"
    "${nvenc}/NVEnc_license.txt"
    "${qsvenc}/license.txt"
    "${qsvenc}/libvpl/LICENSE"
    "${vceenc}/VCEEnc_license.txt"
    "${PROJECT_DIR}/licenses/nlohmann-json.txt"
)
license_names=(gpu_encoder_info.txt NVEnc.txt QSVEnc.txt oneVPL.txt VCEEnc.txt nlohmann-json.txt)
if [[ "$platform" == linux ]]; then
    [[ -n "$ffmpeg_nvenc_prefix" && -d "$ffmpeg_nvenc_prefix" ]] ||
        fail "Set --ffmpeg-nvenc-prefix to the probe FFmpeg installation directory"
    ffmpeg_licenses="${ffmpeg_nvenc_prefix}/share/licenses/ffmpeg"
    license_src+=("${ffmpeg_licenses}/COPYING.LGPLv3" "${ffmpeg_licenses}/COPYING.GPLv3" "${PROJECT_DIR}/licenses/FFmpeg-source.txt")
    license_names+=(FFmpeg-LGPLv3.txt FFmpeg-GPLv3.txt FFmpeg-source.txt)
fi
for path in "${license_src[@]}"; do
    [[ -f "$path" ]] || fail "License file not found: $path"
done

if [[ "$platform" == linux ]]; then
    binaries=(
        "${build_root}/build_gpu_encoder_info/gpu_encoder_info"
        "${build_root}/build_nvenc_probe/nvencc-probe"
        "${build_root}/build_qsvenc_probe/qsvencc-probe"
        "${build_root}/build_vceenc_probe/vceencc-probe"
    )
else
    binaries=(
        "${PROJECT_DIR}/_build/x64/Release/gpu_encoder_info.exe"
        "${nvenc}/_build/x64/RelProbe/nvencc-probe.exe"
        "${qsvenc}/_build/x64/ReleaseProbe/qsvencc-probe.exe"
        "${vceenc}/_build/x64/RelProbe/vceencc-probe.exe"
    )
fi

for path in "${binaries[@]}"; do
    [[ -f "$path" ]] || fail "Executable not found: $path"
done

dist="${PROJECT_DIR}/dist/${platform}-x64"
mkdir -p "${dist}/licenses"
install -m 755 -- "${binaries[@]}" "$dist"
for i in "${!license_src[@]}"; do
    install -m 644 -- "${license_src[i]}" "${dist}/licenses/${license_names[i]}"
done
echo "Staged the distribution in $dist"
