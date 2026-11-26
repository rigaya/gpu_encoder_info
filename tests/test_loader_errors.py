"""Linuxの実際のローダー診断が親CLIに反映されることを検証する。"""

import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


SONAME = "libgpu_encoder_info_loader_test.so.1"
SYMBOL = "gpu_encoder_info_test_symbol"
PCI_BDF = "0000:01:00.0"


def create_sysfs(sysfs):
    gpu = sysfs / "bus" / "pci" / "devices" / PCI_BDF
    gpu.mkdir(parents=True)
    for name, value in {"class": "0x030000", "vendor": "0x10de", "device": "0x2704"}.items():
        (gpu / name).write_text(value + "\n", encoding="ascii")
    (sysfs / "pci.ids").write_text("10de  NVIDIA\n\t2704  Fixture RTX\n", encoding="ascii")


def compiler(*args):
    subprocess.run(["cc", *args], check=True, timeout=30)


def make_fixtures(root):
    source = root / "library.c"
    source.write_text(f"int {SYMBOL}(void) {{ return 0; }}\n", encoding="ascii")
    library = root / SONAME
    compiler("-fPIC", "-shared", f"-Wl,-soname,{SONAME}", source, "-o", library)
    main = root / "main.c"
    main.write_text(
        f"int {SYMBOL}(void);\nint main(void) {{ return {SYMBOL}(); }}\n", encoding="ascii"
    )
    missing_library = root / "missing library" / "nvencc-probe"
    missing_library.parent.mkdir()
    compiler(main, library, "-Wl,-z,now", "-Wl,-rpath,$ORIGIN", "-o", missing_library)

    missing_symbol = root / "missing symbol" / "nvencc-probe"
    missing_symbol.parent.mkdir()
    shutil.copy2(missing_library, missing_symbol)
    source.write_text("int other_symbol(void) { return 0; }\n", encoding="ascii")
    compiler("-fPIC", "-shared", f"-Wl,-soname,{SONAME}", source, "-o", missing_symbol.parent / SONAME)
    return missing_library, missing_symbol


def make_script(path, body):
    path.parent.mkdir()
    path.write_text("#!/bin/sh\n" + body, encoding="ascii")
    path.chmod(0o755)


def run(args, env):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=30, check=False)


def parent_report(parent, sysfs, child, env, inventory_only):
    args = [
        parent, "--json", "--sysfs-root", sysfs, "--dev-root", sysfs.parent / "dev",
        "--probe-dir", child.parent,
    ]
    if inventory_only:
        args.append("--inventory-only")
    report = run(args, env)
    assert report.returncode == 0, report
    result = json.loads(report.stdout)
    assert len(result["gpus"]) == 1, result
    gpu, = result["gpus"]
    assert gpu["identity"]["pci_bdf"] == PCI_BDF, gpu
    assert (gpu["vendor"], gpu["source"]) == ("nvidia", "sysfs_pci"), gpu
    assert (gpu["name"], gpu["name_source"]) == ("Fixture RTX", "pci.ids"), gpu
    assert gpu["vram"]["dedicated_bytes"] is None, gpu
    return result, gpu


def check_failure(parent, sysfs, child, env, reason, diagnostic, module=None, symbol=None):
    direct = run([child, "--probe-inventory"], env)
    assert direct.returncode == 127 and diagnostic in direct.stderr, direct
    result, gpu = parent_report(parent, sysfs, child, env, inventory_only=False)
    cuda, = (item for item in result["diagnostics"] if item["source"] == "cuda")
    encoder = gpu["encoders"]["nvenc"]["backends"]["nvenc"]
    assert encoder["status"] == "failed", encoder
    for failure in (cuda, encoder["failure"]):
        assert failure["reason"] == reason, failure
        assert failure["module"] == module and failure["symbol"] == symbol, failure
        assert failure["exit_code"] == 127 and failure["signal"] is None, failure
        assert failure["stderr_tail"] == direct.stderr and not failure["stderr_truncated"], failure
    print(f"{reason}: {module or '-'} {symbol or '-'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent", required=True, type=Path, help="親CLIの実行ファイル")
    parser.add_argument("--nvenc", type=Path, help="libcuda.so.1に動的依存する実際のNVEnc診断子")
    parser.add_argument("--loader", type=Path, help="libcuda.so.1にキャッシュ経由でのみ到達するglibcのローダー")
    args = parser.parse_args()
    if bool(args.nvenc) != bool(args.loader):
        parser.error("--nvencと--loaderは同時に指定してください")
    parent = args.parent.resolve()
    env = dict(os.environ, LC_ALL="C")
    env.pop("LD_LIBRARY_PATH", None)
    env.pop("LD_PRELOAD", None)

    with tempfile.TemporaryDirectory(prefix="gpu-loader-test-") as tmp:
        root = Path(tmp)
        sysfs = root / "sys"
        create_sysfs(sysfs)
        missing_library, missing_symbol = make_fixtures(root)
        check_failure(parent, sysfs, missing_library, env, "library_missing",
                      "error while loading shared libraries", module=SONAME)
        check_failure(parent, sysfs, missing_symbol, env, "symbol_missing",
                      "symbol lookup error", module=str(missing_symbol), symbol=SYMBOL)

        ordinary_exit = root / "ordinary exit" / "nvencc-probe"
        make_script(ordinary_exit, "echo 'probe failed' >&2\nexit 127\n")
        check_failure(parent, sysfs, ordinary_exit, env, "crash", "probe failed")

        terminal = root / "terminal" / "nvencc-probe"
        response = json.dumps({
            "protocol": 1,
            "type": "inventory",
            "build": {"encoder": "NVEnc", "version": "test", "rev": "test"},
            "devices": [],
            "failure": None,
        })
        make_script(terminal, f"echo {shlex.quote(response)}\n"
                    "echo 'error while loading shared libraries: fake.so: cannot open shared object file' >&2\n"
                    "exit 127\n")
        result, _ = parent_report(parent, sysfs, terminal, env, inventory_only=True)
        assert {item["reason"] for item in result["diagnostics"] if item["source"] == "cuda"} == {
            "device_not_visible"
        }, result
        print("構造化された最終応答を優先")

        if args.nvenc:
            nvenc = root / "actual NVEnc" / "nvencc-probe"
            command = shlex.join([str(args.loader.absolute()), "--inhibit-cache", str(args.nvenc.resolve())])
            make_script(nvenc, f'exec {command} "$@"\n')
            check_failure(parent, sysfs, nvenc, env, "library_missing",
                          "error while loading shared libraries", module="libcuda.so.1")


if __name__ == "__main__":
    main()
