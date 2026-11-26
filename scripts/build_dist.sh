#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
platform=""
nvenc=""
qsvenc=""
vceenc=""
ffmpeg_nvenc_prefix="${FFMPEG_PROBE_NVENC_PREFIX:-}"
ffmpeg_vaapi_prefix="${FFMPEG_PROBE_VAAPI_PREFIX:-}"
build_root="${PROJECT_DIR}/.build"
meson="${MESON:-meson}"
jobs=""

usage() {
    cat <<'USAGE'
使い方: build_dist.sh --platform=linux|windows --nvenc=PATH --qsvenc=PATH --vceenc=PATH
                      [--ffmpeg-nvenc-prefix=PATH] [--ffmpeg-vaapi-prefix=PATH]
                      [--build-root=PATH] [--meson=PATH] [--jobs=N]

子のソースとサブモジュールを用意してください。親と子の計4実行ファイルをdist/<platform>-x64へ配置します。
Linuxのビルドにはx86_64、Meson、Ninja、CMake、CUDA Toolkit、OpenCL/VA-API/DRMの開発用ファイルが必要です。
Linuxではbuild_scriptsのprobe_nvencとprobe_vaapiでインストールしたFFmpegを指定してください。
FFMPEG_PROBE_NVENC_PREFIXとFFMPEG_PROBE_VAAPI_PREFIXでも指定できます。中間生成物の既定の保存先は.buildです。
WindowsはWSL上で実行し、Windows側のVisual Studio 2022と各子のビルド依存物を使用します。
Visual Studioの既定のCommunity版以外では、VCVARS64にvcvars64.batのWindowsパスを指定してください。
USAGE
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
        --ffmpeg-vaapi-prefix=*) ffmpeg_vaapi_prefix="${arg#*=}" ;;
        --build-root=*) build_root="${arg#*=}" ;;
        --meson=*) meson="${arg#*=}" ;;
        --jobs=*) jobs="${arg#*=}" ;;
        --help|-h) usage; exit 0 ;;
        *) fail "不明なオプション: $arg" ;;
    esac
done

case "$platform" in
    linux|windows) ;;
    *) usage >&2; fail "--platformにlinuxまたはwindowsを指定してください" ;;
esac

for name in nvenc qsvenc vceenc; do
    [[ -n "${!name}" && -d "${!name}" ]] || fail "--${name}に子のソースディレクトリを指定してください"
    printf -v "$name" '%s' "$(realpath -- "${!name}")"
done
[[ -n "$build_root" ]] || fail "--build-rootには空でないパスを指定してください"
build_root="$(realpath -m -- "$build_root")"
jobs="${jobs:-$(nproc)}"
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || fail "--jobsには正の整数を指定してください"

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
    for variant in nvenc vaapi; do
        prefix_var="ffmpeg_${variant}_prefix"
        [[ -n "${!prefix_var}" && -d "${!prefix_var}" ]] ||
            fail "--ffmpeg-${variant}-prefixに診断用FFmpegのインストール先を指定してください"
        printf -v "$prefix_var" '%s' "$(realpath -- "${!prefix_var}")"
        for component in libavutil libavcodec libavformat libavfilter libavdevice libswresample; do
            [[ -f "${!prefix_var}/lib/${component}.a" && -f "${!prefix_var}/lib/pkgconfig/${component}.pc" ]] ||
                fail "診断用FFmpegの静的ライブラリまたはpkg-config定義が見つかりません (${!prefix_var}, ${component})"
        done
    done
    ffmpeg_licenses="${ffmpeg_nvenc_prefix}/share/licenses/ffmpeg"
    license_src+=("${ffmpeg_licenses}/COPYING.LGPLv3" "${ffmpeg_licenses}/COPYING.GPLv3" "${PROJECT_DIR}/licenses/FFmpeg-source.txt")
    license_names+=(FFmpeg-LGPLv3.txt FFmpeg-GPLv3.txt FFmpeg-source.txt)
fi
for path in "${license_src[@]}"; do
    [[ -f "$path" ]] || fail "ライセンス文書が見つかりません: $path"
done

build_meson() {
    local source="$1" build="$2" target="$3"
    shift 3
    local setup_args=()
    [[ ! -f "${build}/meson-private/coredata.dat" ]] || setup_args+=(--reconfigure)
    "${meson_cmd[@]}" setup "${setup_args[@]}" --buildtype=release "$@" "$build" "$source"
    "${meson_cmd[@]}" compile -j "$jobs" -C "$build" "$target"
}

build_linux() {
    [[ "$(uname -m)" == x86_64 ]] || fail "Linux配布ビルドにはx86_64の環境が必要です"
    local meson_cmd=("$meson")
    if [[ "$meson" == *.py ]]; then
        [[ -f "$meson" ]] || fail "Mesonが見つかりません: $meson"
        meson_cmd=(python3 "$meson")
    else
        command -v "$meson" >/dev/null || fail "Mesonが見つかりません: $meson"
    fi

    # NVEncのMeson構成とCUDAコンパイラの検索で同じツールキットを使う。
    local cuda="${CUDA_PATH:-/usr/local/cuda}"
    if [[ -x "${cuda}/bin/nvcc" ]]; then
        export PATH="${cuda}/bin:${PATH}"
    fi

    local nvenc_pc="${ffmpeg_nvenc_prefix}/lib/pkgconfig"
    local vaapi_pc="${ffmpeg_vaapi_prefix}/lib/pkgconfig"
    build_meson "$PROJECT_DIR" "${build_root}/build_gpu_encoder_info" gpu_encoder_info
    build_meson "$nvenc" "${build_root}/build_nvenc_probe" nvencc-probe \
        -Dnvenc_probe=true -Dnvenc_dev_ptx=false -Dnvenc_cuda_cc= \
        "-Dnvenc_cuda_dir=${CUDA_PATH:-}" "--pkg-config-path=${nvenc_pc}"
    build_meson "$qsvenc" "${build_root}/build_qsvenc_probe" qsvencc-probe \
        -Dqsvenc_probe=true "--pkg-config-path=${vaapi_pc}"
    build_meson "$vceenc" "${build_root}/build_vceenc_probe" vceencc-probe \
        -Dvceenc_probe=true "--pkg-config-path=${vaapi_pc}"
}

build_windows() (
    command -v cmd.exe >/dev/null && command -v wslpath >/dev/null ||
        fail "Windows配布ビルドはWindows相互運用を有効にしたWSLで実行してください"

    local vcvars="${VCVARS64:-C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat}"
    local solutions=(
        "${PROJECT_DIR}/gpu_encoder_info.sln" "${nvenc}/NVEnc.sln"
        "${qsvenc}/QSVEnc.sln" "${vceenc}/VCEEnc.sln"
    )
    local configs=(Release RelProbe ReleaseProbe RelProbe)
    local work_dir
    work_dir="$(mktemp -d)"
    trap 'find "$work_dir" -depth -delete' EXIT
    local bat="${work_dir}/build.bat"
    local i win_sln

    # cmd.exeから引数を渡し直さず、空白を含むソリューションパスを引用符で保護する。
    {
        printf '@echo off\r\nsetlocal DisableDelayedExpansion\r\n'
        printf 'call "%s"\r\nif errorlevel 1 exit /b 1\r\n' "${vcvars//%/%%%%}"
        for i in "${!solutions[@]}"; do
            [[ -f "${solutions[i]}" ]] || fail "ソリューションが見つかりません: ${solutions[i]}"
            win_sln="$(wslpath -w "$(realpath -- "${solutions[i]}")")"
            [[ "$win_sln" != *[\"$'\r\n']* ]] || fail "ソリューションのパスに使用できない文字があります: $win_sln"
            printf 'MSBuild.exe "%s" /p:Configuration=%s /p:Platform=x64 /t:Build /m:%s /nr:false /nologo\r\n' \
                "${win_sln//%/%%}" "${configs[i]}" "$jobs"
            printf 'if errorlevel 1 exit /b 1\r\n'
        done
    } > "$bat"
    cmd.exe /D /C "$(wslpath -w "$bat")"
)

if [[ "$platform" == linux ]]; then
    build_linux
    binaries=(
        "${build_root}/build_gpu_encoder_info/gpu_encoder_info"
        "${build_root}/build_nvenc_probe/nvencc-probe"
        "${build_root}/build_qsvenc_probe/qsvencc-probe"
        "${build_root}/build_vceenc_probe/vceencc-probe"
    )
else
    [[ "${VCVARS64:-}" != *[\"$'\r\n']* ]] || fail "VCVARS64のパスに使用できない文字があります"
    build_windows
    binaries=(
        "${PROJECT_DIR}/_build/x64/Release/gpu_encoder_info.exe"
        "${nvenc}/_build/x64/RelProbe/nvencc-probe.exe"
        "${qsvenc}/_build/x64/ReleaseProbe/qsvencc-probe.exe"
        "${vceenc}/_build/x64/RelProbe/vceencc-probe.exe"
    )
fi

for path in "${binaries[@]}"; do
    [[ -f "$path" ]] || fail "実行ファイルが見つかりません: $path"
done

dist="${PROJECT_DIR}/dist/${platform}-x64"
mkdir -p "${dist}/licenses"
install -m 755 -- "${binaries[@]}" "$dist"
for i in "${!license_src[@]}"; do
    install -m 644 -- "${license_src[i]}" "${dist}/licenses/${license_names[i]}"
done
echo "配布ファイルを配置しました: $dist"
