#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HWENC_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
default_source="${HWENC_ROOT}/build_ffmpeg/build_dll/x64/ffmpeg"
source_dir="${FFMPEG_PROBE_SOURCE:-$default_source}"
build_root="${FFMPEG_PROBE_BUILD_ROOT:-${HWENC_ROOT}/build_ffmpeg/probe}"
variant="all"
jobs=""
if_missing=false

for arg in "$@"; do
    case "$arg" in
        --variant=*) variant="${arg#*=}" ;;
        --source=*) source_dir="${arg#*=}" ;;
        --build-root=*) build_root="${arg#*=}" ;;
        --jobs=*) jobs="${arg#*=}" ;;
        --if-missing) if_missing=true ;;
        --help|-h)
            cat <<'USAGE'
使い方: build_ffmpeg_probe.sh [--variant=nvenc|vaapi|all]
                             [--source=PATH] [--build-root=PATH] [--jobs=N] [--if-missing]

ソースの既定値はFFMPEG_PROBE_SOURCE、ビルド先の既定値はFFMPEG_PROBE_BUILD_ROOTでも指定できます。
--if-missingは、対象の静的ライブラリがそろっている場合に再ビルドを省略します。
USAGE
            exit 0
            ;;
        *) echo "不明なオプション: $arg" >&2; exit 1 ;;
    esac
done

case "$variant" in
    nvenc|vaapi) variants=("$variant") ;;
    all) variants=(nvenc vaapi) ;;
    *) echo "不明なバリアント: $variant" >&2; exit 1 ;;
esac

build_root="$(realpath -m -- "$build_root")"
source_dir="$(realpath -m -- "$source_dir")"
default_source="$(realpath -m -- "$default_source")"
source_id="$source_dir"
if [[ -e "${source_dir}/.git" ]]; then
    source_id+=$'\n'"$(git -C "$source_dir" rev-parse HEAD)"
fi
jobs="${jobs:-$(nproc)}"
if [[ ! "$jobs" =~ ^[1-9][0-9]*$ ]]; then
    echo "--jobsには正の整数を指定してください" >&2
    exit 1
fi

probe_ffmpeg_exists() {
    local prefix="$1"
    local component
    for component in libavutil libavcodec libavformat libavfilter libavdevice libswresample; do
        [[ -f "${prefix}/lib/pkgconfig/${component}.pc" && -f "${prefix}/lib/${component}.a" ]] || return 1
        [[ "$(PKG_CONFIG_PATH="${prefix}/lib/pkgconfig" pkg-config --variable=prefix "$component")" == "$prefix" ]] || return 1
    done
    if [[ -f "${prefix}/.probe-source" ]]; then
        [[ "$(cat "${prefix}/.probe-source")" == "$source_id" ]]
    else
        # ソースの記録がない旧ビルドはワークスペースの既定構成だけ再利用する。
        [[ "$source_dir" == "$default_source" ]]
    fi
}

build_probe_ffmpeg() (
    local name="$1"
    local target_dir="${build_root}/${name}"
    local prefix="${target_dir}/build"
    local work_dir
    mkdir -p "$target_dir"
    exec 9>"${target_dir}/.build.lock"
    flock 9
    if $if_missing && probe_ffmpeg_exists "$prefix"; then
        return 0
    fi
    if [[ ! -x "${source_dir}/configure" ]]; then
        echo "FFmpegのソースが見つかりません: $source_dir" >&2
        return 1
    fi
    work_dir="$(mktemp -d "${target_dir}/work.XXXXXX")"
    trap 'find "$work_dir" -depth -delete' EXIT
    mkdir -p "${work_dir}/src" "${work_dir}/obj"

    # 本体と同じソースを使う。ソース内で構成したビルドの生成物を除き、
    # 元のソースや本体の依存ライブラリを書き換えずに別の構成でビルドする。
    rsync -a \
        --exclude='/.git' --exclude='/.version' \
        --exclude='/config.*' --exclude='/config_components.*' \
        --exclude='/ffbuild/.config' --exclude='/ffbuild/config.*' --exclude='/ffbuild/bin2c' \
        --exclude='/checkasm*_generated.*' --exclude='/doc/config.texi' \
        --exclude='/ffmpeg' --exclude='/ffprobe' --exclude='/ffmpeg_g' --exclude='/ffprobe_g' \
        --exclude='/libavutil/avconfig.h' --exclude='/libavutil/ffversion.h' \
        --exclude='/libavcodec/codec_list.c' --exclude='/libavcodec/bsf_list.c' \
        --exclude='/libavcodec/parser_list.c' --exclude='/libavformat/protocol_list.c' \
        --exclude='/libavformat/muxer_list.c' --exclude='/libavformat/demuxer_list.c' \
        --exclude='/libavfilter/filter_list.c' --exclude='/libavdevice/outdev_list.c' \
        --exclude='/libavdevice/indev_list.c' --exclude='*.o' --exclude='*.d' --exclude='*.a' \
        --exclude='*.so' --exclude='*.so.*' --exclude='*.pc' --exclude='*.version' \
        "${source_dir%/}/" "${work_dir}/src/"

    local configure_args=(
        "--prefix=${prefix}"
        --enable-version3 --disable-everything --disable-autodetect
        --disable-programs --disable-network --disable-doc --disable-debug
        --enable-static --disable-shared --enable-pthreads
        --disable-swscale
    )
    if [[ "$name" == "vaapi" ]]; then
        # 診断でハードウェアの符号化経路を開くために必要なエンコーダーを組み込む。
        configure_args+=(--enable-vaapi --enable-libdrm
            --enable-encoder=h264_vaapi,hevc_vaapi,av1_vaapi,vp9_vaapi)
    fi

    cd "${work_dir}/obj"
    echo "FFmpegの診断用ビルド: ${name}"
    "${work_dir}/src/configure" "${configure_args[@]}"
    make -j"$jobs"
    make install DESTDIR="${work_dir}/install"
    mkdir -p "$prefix"
    rsync -a "${work_dir}/install${prefix}/" "${prefix}/"
    printf '%s\n' "$source_id" > "${prefix}/.probe-source"
    echo "FFmpegの診断用ビルド完了: ${prefix}"
)

for name in "${variants[@]}"; do
    build_probe_ffmpeg "$name"
done
