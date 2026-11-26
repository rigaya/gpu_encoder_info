"""配布バイナリの依存ライブラリを実行せずに検査する。"""

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

BINARIES = ("gpu_encoder_info", "nvencc-probe", "qsvencc-probe", "vceencc-probe")
SYSTEM_DLLS = frozenset("""
    advapi32.dll avifil32.dll bcrypt.dll cfgmgr32.dll combase.dll comctl32.dll
    comdlg32.dll crypt32.dll d3d9.dll d3d11.dll d3d12.dll dxcore.dll dxgi.dll
    dxva2.dll gdi32.dll imagehlp.dll iphlpapi.dll kernel32.dll kernelbase.dll
    msvcrt.dll ntdll.dll ole32.dll oleaut32.dll powrprof.dll psapi.dll
    rpcrt4.dll secur32.dll setupapi.dll shcore.dll shell32.dll shlwapi.dll
    ucrtbase.dll user32.dll userenv.dll version.dll winhttp.dll winmm.dll ws2_32.dll
""".split())
DRIVER_DLLS = {
    "nvencc-probe": {"nvcuda.dll", "nvcuvid.dll", "nvencodeapi64.dll"},
    "qsvencc-probe": {"libvpl.dll", "libmfxhw64.dll", "libmfx64.dll", "libmfx64-gen.dll"},
    "vceencc-probe": {"amfrt64.dll"},
}
FFMPEG_DLL = re.compile(
    r"(?:avcodec|avdevice|avfilter|avformat|avutil|postproc|swresample|swscale)-[0-9]+\.dll\Z"
)
NPP_DLL = re.compile(r"npp[a-z0-9]+64_[0-9]+\.dll\Z")
SYSTEM_SO = frozenset("""
    ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0
    librt.so.1 libutil.so.1 libresolv.so.2 libanl.so.1
""".split())
DRIVER_SO = {
    "nvencc-probe": {"libcuda.so.1"},
    "qsvencc-probe": {"libva.so.2", "libva-drm.so.2", "libdrm.so.2"},
    "vceencc-probe": {"libva.so.2", "libva-drm.so.2", "libdrm.so.2"},
}


def pe_imports(data):
    """通常と遅延の記述子を読み、名前の仮想アドレスをファイル内の位置に変換する。"""
    pe, = struct.unpack_from("<I", data, 0x3C)
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("Invalid PE header")
    machine, sections = struct.unpack_from("<HH", data, pe + 4)
    optional_size, = struct.unpack_from("<H", data, pe + 20)
    optional = pe + 24
    magic, = struct.unpack_from("<H", data, optional)
    if machine != 0x8664 or magic != 0x20B or optional_size < 112:
        raise ValueError("Expected a Windows x64 PE file")
    image_base, = struct.unpack_from("<Q", data, optional + 24)
    count, = struct.unpack_from("<I", data, optional + 108)
    if count > (optional_size - 112) // 8:
        raise ValueError("Invalid PE data directory count")

    ranges = []
    for i in range(sections):
        address, raw_size, raw_offset = struct.unpack_from(
            "<III", data, optional + optional_size + 40 * i + 12
        )
        if raw_size and raw_offset + raw_size > len(data):
            raise ValueError("PE section extends beyond the file")
        ranges.append((address, raw_size, raw_offset))

    def file_offset(rva):
        for address, size, offset in ranges:
            if address <= rva < address + size:
                return offset + rva - address, offset + size
        raise ValueError(f"PE virtual address {rva:#x} has no file offset")

    def names(index, size, name_offset):
        if index >= count:
            return []
        rva, table_size = struct.unpack_from("<II", data, optional + 112 + index * 8)
        if rva == 0:
            return []
        start, end = file_offset(rva)
        limit = min(start + table_size, end)
        result = []
        for offset in range(start, limit - size + 1, size):
            name_rva, = struct.unpack_from("<I", data, offset + name_offset)
            if name_rva == 0:
                return result
            if index == 13:
                attributes, = struct.unpack_from("<I", data, offset)
                if not attributes & 1:
                    name_rva -= image_base
            name, boundary = file_offset(name_rva)
            result.append(data[name:data.index(b"\0", name, boundary)].decode("ascii"))
        raise ValueError("PE import table has no terminating descriptor")

    return names(1, 20, 12), names(13, 32, 4)


def windows_dependencies(path, name):
    imports, delay = pe_imports(path.read_bytes())
    print(f"{path.name}\n  import: {' '.join(imports) or '-'}\n  delay: {' '.join(delay) or '-'}")
    errors = []
    for dependency in imports:
        dll = dependency.lower()
        api_set = re.fullmatch(r"(?:api|ext)-ms-win-[a-z0-9-]+\.dll", dll)
        if dll not in SYSTEM_DLLS and not api_set:
            errors.append(f"regular import {dependency}")
    for dependency in delay:
        dll = dependency.lower()
        if (
            dll in DRIVER_DLLS.get(name, ())
            or (name != "gpu_encoder_info" and FFMPEG_DLL.fullmatch(dll))
            or (name == "nvencc-probe" and NPP_DLL.fullmatch(dll))
        ):
            continue
        errors.append(f"delay-load import {dependency}")
    return errors


def readelf(path, flag):
    env = dict(os.environ, LC_ALL="C")
    return subprocess.run(
        ["readelf", flag, "-W", str(path)], env=env, check=True, capture_output=True, text=True
    ).stdout


def linux_dependencies(path, name):
    with path.open("rb") as binary:
        header = binary.read(20)
    if len(header) != 20 or header[:6] != b"\x7fELF\x02\x01" or header[18:20] != b"\x3e\x00":
        raise ValueError("Expected a Linux x64 ELF file")
    imports = re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", readelf(path, "-d"))
    versions = re.findall(r"\bName: GLIBC_([0-9]+(?:\.[0-9]+)+)\b", readelf(path, "--version-info"))
    minimum = max(versions, key=lambda value: tuple(map(int, value.split("."))), default="-")
    print(f"{path.name}\n  NEEDED: {' '.join(imports) or '-'}\n  GLIBC: {minimum}")
    return [f"NEEDED {dependency}" for dependency in imports if dependency not in SYSTEM_SO | DRIVER_SO.get(name, set())]


def main():
    parser = argparse.ArgumentParser(description="Check distribution dependencies without running the binaries.")
    parser.add_argument("directory", type=Path, help="Distribution directory")
    parser.add_argument("--platform", choices=("linux", "windows"))
    args = parser.parse_args()
    folder = args.directory
    if not folder.is_dir():
        parser.error(f"Distribution directory not found: {folder}")
    platform = args.platform or ("windows" if (folder / "gpu_encoder_info.exe").is_file() else "linux")
    inspect = windows_dependencies if platform == "windows" else linux_dependencies
    suffix = ".exe" if platform == "windows" else ""
    failed = False
    for name in BINARIES:
        path = folder / (name + suffix)
        try:
            for error in inspect(path, name):
                print(f"{path.name}: disallowed dependency ({error})", file=sys.stderr)
                failed = True
        except (OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
            print(f"{path.name}: dependency check failed ({error})", file=sys.stderr)
            failed = True
    for path in folder.iterdir():
        name = path.name.lower()
        if name.endswith((".dll", ".so")) or ".so." in name:
            print(f"{path.name}: unexpected bundled library", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
