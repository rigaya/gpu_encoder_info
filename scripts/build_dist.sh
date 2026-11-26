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
Usage: build_dist.sh --platform=linux|windows --nvenc=PATH --qsvenc=PATH --vceenc=PATH
                      [--ffmpeg-nvenc-prefix=PATH] [--ffmpeg-vaapi-prefix=PATH]
                      [--build-root=PATH] [--meson=PATH] [--jobs=N]

Provide the encoder sources and their submodules. The four executables are staged in dist/<platform>-x64.
Linux requires x86_64, Meson, Ninja, CMake, the CUDA Toolkit, and OpenCL, VA-API, and DRM development files.
On Linux, use FFmpeg installed by the probe_nvenc and probe_vaapi targets in build_scripts.
You can also set FFMPEG_PROBE_NVENC_PREFIX and FFMPEG_PROBE_VAAPI_PREFIX. The default build directory is .build.
Build for Windows from WSL with Visual Studio 2022 and the encoder dependencies installed on Windows.
For a non-default Visual Studio installation, set VCVARS64 to the Windows path to vcvars64.bat.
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
jobs="${jobs:-$(nproc)}"
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || fail "Set --jobs to a positive integer"

if [[ "$platform" == linux ]]; then
    for variant in nvenc vaapi; do
        prefix_var="ffmpeg_${variant}_prefix"
        [[ -n "${!prefix_var}" && -d "${!prefix_var}" ]] ||
            fail "Set --ffmpeg-${variant}-prefix to the probe FFmpeg installation directory"
        printf -v "$prefix_var" '%s' "$(realpath -- "${!prefix_var}")"
        for component in libavutil libavcodec libavformat libavfilter libavdevice libswresample; do
            [[ -f "${!prefix_var}/lib/${component}.a" && -f "${!prefix_var}/lib/pkgconfig/${component}.pc" ]] ||
                fail "Missing probe FFmpeg static library or pkg-config file (${!prefix_var}, ${component})"
        done
    done
fi

build_meson() {
    local source="$1" build="$2" target="$3"
    shift 3
    local setup_args=()
    [[ ! -f "${build}/meson-private/coredata.dat" ]] || setup_args+=(--reconfigure)
    "${meson_cmd[@]}" setup "${setup_args[@]}" --buildtype=release "$@" "$build" "$source"
    "${meson_cmd[@]}" compile -j "$jobs" -C "$build" "$target"
}

build_linux() {
    [[ "$(uname -m)" == x86_64 ]] || fail "Building the Linux package requires an x86_64 host"
    local meson_cmd=("$meson")
    if [[ "$meson" == *.py ]]; then
        [[ -f "$meson" ]] || fail "Meson not found: $meson"
        meson_cmd=(python3 "$meson")
    else
        command -v "$meson" >/dev/null || fail "Meson not found: $meson"
    fi

    # NVEncのMeson構成とCUDAコンパイラの検索で同じツールキットを使う。
    local cuda="${CUDA_PATH:-/usr/local/cuda}"
    if [[ -x "${cuda}/bin/nvcc" ]]; then
        export PATH="${cuda}/bin:${PATH}"
    fi

    # Mesonへ明示的に渡すパスにも、イメージのlibvaなどの検索先を残す。
    local nvenc_pc="${ffmpeg_nvenc_prefix}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"
    local vaapi_pc="${ffmpeg_vaapi_prefix}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"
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
        fail "Build the Windows package from WSL with Windows interoperability enabled"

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
            [[ -f "${solutions[i]}" ]] || fail "Solution not found: ${solutions[i]}"
            win_sln="$(wslpath -w "$(realpath -- "${solutions[i]}")")"
            [[ "$win_sln" != *[\"$'\r\n']* ]] || fail "The solution path contains an unsupported character: $win_sln"
            printf 'MSBuild.exe "%s" /p:Configuration=%s /p:Platform=x64 /t:Build /m:%s /nr:false /nologo\r\n' \
                "${win_sln//%/%%}" "${configs[i]}" "$jobs"
            printf 'if errorlevel 1 exit /b 1\r\n'
        done
    } > "$bat"
    cmd.exe /D /C "$(wslpath -w "$bat")"
)

if [[ "$platform" == linux ]]; then
    build_linux
else
    [[ "${VCVARS64:-}" != *[\"$'\r\n']* ]] || fail "The VCVARS64 path contains an unsupported character"
    build_windows
fi

bash "${SCRIPT_DIR}/stage_dist.sh" --platform="$platform" --nvenc="$nvenc" --qsvenc="$qsvenc" --vceenc="$vceenc" \
    --build-root="$build_root" --ffmpeg-nvenc-prefix="$ffmpeg_nvenc_prefix"
