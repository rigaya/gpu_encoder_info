"""親CLIを偽の診断子で検証する。"""

import argparse
import collections
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

CODECS = ("h264", "hevc", "av1")
ENCODERS = {"nvidia": "nvenc", "intel": "qsvenc", "amd": "vceenc"}
CHILDREN = {"nvidia": "nvencc-probe", "intel": "qsvencc-probe", "amd": "vceencc-probe"}
VENDORS = {"nvidia": 0x10DE, "intel": 0x8086, "amd": 0x1002}
NATIVE = {"nvidia": "nvenc", "intel": "qsv", "amd": "amf"}


def target(bdf, index, luid=None, actions=None):
    return {"bdf": bdf, "luid": luid, "index": index, "actions": actions or {}}


def windows_path(path):
    if os.name == "nt":
        return str(path)
    return subprocess.check_output(["wslpath", "-w", path], text=True).strip()


def run(parent, args):
    completed = subprocess.run(
        [parent, *args], capture_output=True, timeout=30, cwd=parent.parent, check=False
    )
    assert completed.returncode == 0, (completed.returncode, completed.stdout, completed.stderr)
    return completed.stdout.decode("utf-8").replace("\r\n", "\n")


def backend(gpu):
    expected = ENCODERS[gpu["vendor"]]
    assert set(gpu["encoders"]) == set(ENCODERS.values()), gpu
    for name, result in gpu["encoders"].items():
        if name != expected:
            assert result["status"] == "not_applicable", result
    return gpu["encoders"][expected]


def milliseconds(value):
    assert type(value) in (int, float) and math.isfinite(value) and value >= 0, value
    return value


def check_timing(report, entries, inventory_only):
    total = milliseconds(report["elapsed_ms"])
    inventory = milliseconds(report["inventory_elapsed_ms"])
    tests = milliseconds(report["test_elapsed_ms"])
    assert inventory + tests <= total + 1e-6, report

    inventory_probes = report["inventory_probes"]
    expected_inventory = {"nvenc"} if any(entry["event"] == "inventory_start" for entry in entries) else set()
    assert set(inventory_probes) == expected_inventory, inventory_probes
    for timing in inventory_probes.values():
        assert milliseconds(timing["elapsed_ms"]) <= inventory, timing

    backends = collections.defaultdict(list)
    reports = 0
    for gpu in report["gpus"]:
        encoder = ENCODERS[gpu["vendor"]]
        result = backend(gpu)
        explicit = result.get("backends", {})
        for name in explicit:
            backends[encoder, name].append(gpu["id"])
        trials = list(explicit.values())
        if "auto_result" in result:
            trials.append(result["auto_result"])
        for trial in trials:
            for details in trial["details"].values():
                if "elapsed_ms" in details:
                    assert milliseconds(details["elapsed_ms"]) <= tests, details
                    reports += 1
    assert reports == sum(entry["event"] == "report" for entry in entries), report

    listed = {
        (encoder, name)
        for encoder, timings in report["probe_devices"].items()
        for name in timings
    }
    assert listed == set(backends), report["probe_devices"]
    for encoder, timings in report["probe_devices"].items():
        for name, timing in timings.items():
            assert timing["gpu_ids"] == backends[encoder, name], timing
            assert milliseconds(timing["elapsed_ms"]) <= tests, timing
    if inventory_only:
        assert tests == 0 and report["probe_devices"] == {}, report


def check_calls(entries, windows):
    listed = collections.Counter()
    sizes = set()
    processes = set()
    sequence = []
    for entry in entries:
        event = entry["event"]
        args = entry["args"]
        if event == "devices":
            assert args[:2] == ["--probe-devices", "--backend"] and len(args) == 3, entry
            listed[(entry["child"], args[2])] += 1
        elif event == "report":
            required = {
                "--input-csp": "nv12",
                "--input-res": "1280x720",
                "--fps": "30",
                "-i": "-",
                "-o": "NUL" if windows else "/dev/null",
                "--output-format": "raw",
            }
            assert args[0] == "--probe-report" and "--raw" in args, entry
            assert all(args[args.index(key) + 1] == val for key, val in required.items()), entry
            codec = args[args.index("-c") + 1]
            assert codec in CODECS, entry
            if entry["child"] == CHILDREN["nvidia"]:
                assert "--backend" not in args, entry
            elif windows:
                assert args[args.index("--backend") + 1] != "auto", entry
            index = int(args[args.index("-d") + 1])
            identifier = (entry["child"], index)
            if not sequence or sequence[-1] != identifier:
                assert identifier not in sequence, entries
                sequence.append(identifier)
            payload = entry["input"]
            assert payload["bytes"] == 1280 * 720 * 3 // 2 * 4 and payload["varied"], entry
            sizes.add(payload["fingerprint"])
            assert entry["process"] not in processes, entry
            processes.add(entry["process"])
    assert len(sizes) <= 1, sizes
    assert all(count == 1 for count in listed.values()), listed
    return listed


def create_sysfs(sysfs, gpu_rows):
    listing = sysfs / "bus" / "pci" / "devices"
    listing.mkdir(parents=True)
    for vendor, info in gpu_rows:
        node = listing / info["bdf"]
        node.mkdir()
        for field, value in {"class": 0x030000, "vendor": VENDORS[vendor], "device": 0xABC}.items():
            (node / field).write_text(f"0x{value:x}\n", encoding="ascii")


def check_vram_usage(parent, runtime, amd):
    sysfs = runtime / "vram-sysfs"
    create_sysfs(sysfs, [("amd", amd)])
    node = sysfs / "bus" / "pci" / "devices" / amd["bdf"]
    (node / "driver").symlink_to("/bus/pci/drivers/amdgpu")
    (node / "mem_info_vram_total").write_text("8589934592\n", encoding="ascii")
    used = node / "mem_info_vram_used"
    args = ["--inventory-only", "--sysfs-root", str(sysfs)]
    for value, expected, label in [
        (None, None, "unknown"),
        ("unavailable", None, "unknown"),
        ("0", 0, "0.0 MiB"),
        ("2147483648", 2147483648, "2.0 GiB"),
    ]:
        if value is not None:
            used.write_text(value + "\n", encoding="ascii")
        gpu, = json.loads(run(parent, args + ["--json"]))["gpus"]
        assert gpu["vram"]["used_bytes"] == expected, gpu
        assert gpu["vram"]["usage_source"] == ("amdgpu" if expected is not None else None), gpu
        assert f", used {label}\n" in run(parent, args)
    print("VRAM usage reports bytes, zero and unavailable values correctly")


def execute(parent, fake, runtime, name, configured, gpu_rows, windows,
            render_text=False, inventory_only=False, pci_ids=None, encode_test=True):
    stage = runtime / name
    probes = stage / "fake probes \u00e9\u6df1"
    probes.mkdir(parents=True)
    app = stage / "application"
    app.mkdir()
    executable = app / parent.name
    shutil.copy2(parent, executable)
    config = {CHILDREN[vendor]: spec for vendor, spec in configured.items()}
    fixture = probes / "fixture.json"
    fixture.write_text(json.dumps(config), encoding="utf-8")
    calls = probes / "calls.jsonl"
    calls.touch()
    for child in config:
        shutil.copy2(fake, probes / (child + (".exe" if windows else "")))

    args = ["--timeout", "3" if windows else "1", "--probe-dir", windows_path(probes) if windows else str(probes)]
    if not windows:
        sysfs = stage / "sys"
        create_sysfs(sysfs, gpu_rows)
        if pci_ids is not None:
            (sysfs / "pci.ids").write_text(pci_ids, encoding="utf-8")
        # 既定のCUDA一覧取得と、差し替え先による一覧取得の両方を観測する。
        if "nvidia" in configured:
            shutil.copy2(fake, app / CHILDREN["nvidia"])
            (app / "fixture.json").symlink_to(fixture)
            (app / "calls.jsonl").symlink_to(calls)
        args += ["--sysfs-root", str(sysfs), "--dev-root", str(stage / "dev")]
    if inventory_only:
        args.append("--inventory-only")
    elif encode_test:
        args.append("--encode-test")
    report = json.loads(run(executable, [*args, "--json"]))
    entries = [json.loads(line) for line in calls.read_text(encoding="utf-8").splitlines()]
    listed = check_calls(entries, windows)
    check_timing(report, entries, inventory_only)
    if not windows and any(vendor == "nvidia" for vendor, _ in gpu_rows):
        order = [entry["event"] for entry in entries]
        assert order[:2] == ["inventory_start", "inventory_done"], order
    text = run(executable, args) if render_text else ""
    assert "elapsed" not in text.lower(), text
    return report, listed, entries, text


def check_baseline(parent, fake, runtime, gpu_rows, windows):
    configured = {}
    for vendor, info in gpu_rows:
        if vendor == "amd":
            continue
        if vendor == "nvidia" and info["index"] == 31:
            info["actions"] = {"nvenc": dict(zip(CODECS, ("crash", "timeout", "library_missing")))}
            info.update(cuda_compute_capability="8.9", driver_version="617.04")
        elif vendor == "nvidia":
            info["actions"] = {"nvenc": {"hevc": "mismatch", "av1": "unknown"}}
        elif vendor == "intel":
            info["actions"] = {"qsv": {"h264": "warning"}}
            info["name"] = "Fixture Intel GPU \u00e9"
            if windows:
                info["actions"]["qsv"].update({"hevc": "mismatch", "av1": "unknown"})
        spec = configured.setdefault(vendor, {"targets": [], "auto_backend": "vaapi"})
        spec["targets"].append(info)
        if windows and vendor == "intel" and info["luid"]:
            spec["list_luid_only"] = True

    report, listed, entries, text = execute(
        parent, fake, runtime, "baseline", configured, gpu_rows, windows, render_text=True
    )
    assert report["schema_version"] == 1, report
    assert len(report["gpus"]) == len(gpu_rows), report
    by_bdf = {row["identity"]["pci_bdf"]: row for row in report["gpus"]}
    assert len(by_bdf) == len(gpu_rows), report
    expected_lists = {(CHILDREN["nvidia"], "nvenc"), (CHILDREN["intel"], "qsv")}
    if not windows:
        expected_lists.add((CHILDREN["intel"], "vaapi"))
    assert set(listed) == expected_lists, (entries, report)
    tests = 6 if windows else 15
    assert sum(entry["event"] == "report" for entry in entries) == tests, entries

    for vendor, info in gpu_rows:
        row = by_bdf[info["bdf"]]
        assert row["vendor"] == vendor, row
        result = backend(row)
        if vendor == "nvidia":
            assert result["cuda_compute_capability"] == info.get("cuda_compute_capability"), result
            assert result["driver_version"] == info.get("driver_version"), result
        selected = result["backends"][NATIVE[vendor]]
        if vendor == "amd":
            assert result["status"] == selected["status"] == "failed", row
            assert selected["failure"]["reason"] == "probe_missing", row
        elif vendor == "nvidia" and info["index"] == 31:
            assert selected["status"] == "failed", row
            assert selected["codecs"] == dict(zip(CODECS, ("crash", "timeout", "library_missing"))), row
            assert selected["details"]["h264"]["failure"]["stage"] == "encode", row
            assert selected["details"]["hevc"]["failure"]["stage"] == "encode", row
            assert selected["details"]["hevc"]["elapsed_ms"] >= (2950 if windows else 950), row
            assert selected["details"]["av1"]["failure"]["module"] == "fixture-driver.dll", row
        else:
            if vendor == "nvidia":
                assert selected["status"] == "available", row
            else:
                assert selected["status"] == "partial", row
                assert selected["details"]["h264"]["warnings"][0]["code"] == 4, row
            assert selected["codecs"]["h264"] == "encoded", row
            assert selected["details"]["h264"]["target_verified"] is True, row
            if vendor == "nvidia" or windows:
                assert selected["codecs"]["hevc"] == "device_mismatch", row
                assert selected["codecs"]["av1"] == "unverified", row
                for codec in ("hevc", "av1"):
                    assert selected["details"][codec]["target_verified"] is False, row
        if vendor != "amd":
            assert selected["encoder_device_index"] == info["index"], row

        if not windows and vendor == "intel":
            assert (row["name"], row["name_source"]) == (info["name"], "qsvenc"), row
            assert result["auto"] == {codec: "vaapi" for codec in CODECS}, row
            assert result["auto_result"]["status"] == "available", row
            assert all(status == "encoded" for status in result["auto_result"]["codecs"].values()), row
    if not windows:
        names = [(row["name"], row["name_source"]) for row in report["gpus"] if row["vendor"] == "nvidia"]
        assert names == [("same GPU name", "cuda")] * 2, report
    for sample in (
        "NVEnc", "QSVEnc", "VCEEnc", "H.264", "fixture-driver.dll", "failed", "n/a",
        "crash", "timeout", "probe missing", "GPU mismatch", "unverified",
    ):
        assert sample in text, (sample, text)
    assert "partial" in text, text
    assert ".)" not in text, text
    if not windows:
        assert "Fixture Intel GPU \u00e9" in text, text
        assert "H.264 / HEVC / AV1 (auto -> vaapi)" in text, text
    reasons = ("crash", "timeout", "GPU mismatch", "unverified", "library missing")
    for line in text.splitlines():
        if any(reason in line for reason in reasons) and any(codec in line for codec in ("H.264", "HEVC", "AV1")):
            assert line.lstrip().startswith(("H.264 ", "HEVC ", "AV1 ")) and " / " not in line, line
    print(f"Baseline passed ({len(report['gpus'])} GPUs, {tests} encode tests)")
    print(text, end="")


def check_unmatched(parent, fake, runtime, amd, windows):
    for mode in ("identity_unavailable", "unverified", "device_not_visible"):
        info = dict(amd)
        for backend_name in ("amf", "vaapi", "auto"):
            info["actions"] = {**info["actions"], backend_name: {codec: "unknown" for codec in CODECS}}
        if mode == "device_not_visible":
            info.update(bdf="0000:7f:1f.7", luid="0000000000000000" if windows else None)
        configured = {"amd": {"targets": [info], "auto_backend": "vaapi", "identity_unavailable": mode == "identity_unavailable"}}
        report, _, entries, text = execute(
            parent, fake, runtime, mode, configured, [("amd", amd)], windows, render_text=True
        )
        row = next(row for row in report["gpus"] if row["vendor"] == "amd")
        result = backend(row)["backends"]["amf"]
        assert result["target_verified"] is False, result
        reports = sum(entry["event"] == "report" for entry in entries)
        if mode == "unverified":
            assert reports == (3 if windows else 9), entries
            assert result["status"] == "unverified", result
            assert result["codecs"] == {codec: "unverified" for codec in CODECS}, result
        else:
            assert reports == 0, entries
            expected = "unverified" if mode == "identity_unavailable" else "failed"
            assert result["status"] == expected and result["failure"]["reason"] == mode, result
        if not windows:
            expected_name = ("probe GPU name", "vceenc") if mode == "unverified" else ("AMD 1002:0abc", "pci_id")
            assert (row["name"], row["name_source"]) == expected_name, row
        label = {"identity_unavailable": "GPU identity unavailable", "unverified": "unverified",
                 "device_not_visible": "GPU not visible"}[mode]
        assert label in text, (label, text)
        print(f"{mode} case passed")
        print(text, end="")


def check_auto_indices(parent, fake, runtime, intel):
    info = dict(intel, indices={"qsv": 33, "vaapi": 64})
    configured = {"intel": {"targets": [info], "auto_backend": "vaapi"}}
    report, _, entries, text = execute(
        parent, fake, runtime, "auto-indices", configured, [("intel", intel)], False, render_text=True,
        pci_ids="8086  Intel\n\t0abc  PCI IDs GPU\n",
    )
    gpu = report["gpus"][0]
    assert (gpu["name"], gpu["name_source"]) == ("PCI IDs GPU", "pci.ids"), gpu
    result = backend(gpu)
    assert result["auto_result"]["status"] == "unverified", result
    assert result["auto_result"]["failure"]["reason"] == "identity_unavailable", result
    assert {name: details["encoder_device_index"] for name, details in result["backends"].items()} == {
        "qsv": 33, "vaapi": 64
    }, result
    assert sum(entry["event"] == "report" for entry in entries) == 6, entries
    assert all("auto" not in entry["args"] for entry in entries), entries
    print("Only explicit backend tests ran because the device indices differ")
    print(text, end="")


def check_capabilities(parent, fake, runtime, gpu_rows, windows):
    configured = {}
    for vendor, info in gpu_rows:
        info = info.copy()
        if vendor == "amd":
            info["encode"] = None
            info["encode_test_visible"] = False
        configured.setdefault(vendor, {"targets": []})["targets"].append(info)
    report, listed, entries, text = execute(
        parent, fake, runtime, "capabilities", configured, gpu_rows, windows, render_text=True, encode_test=False
    )
    assert all(entry["event"] != "report" for entry in entries), entries
    for gpu in report["gpus"]:
        result = backend(gpu)
        assert "auto_result" not in result and "auto" not in result, result
        if gpu["vendor"] == "nvidia":
            info = next(info for _, info in gpu_rows if info["bdf"] == gpu["identity"]["pci_bdf"])
            assert result["cuda_compute_capability"] == info.get("cuda_compute_capability"), result
            assert result["driver_version"] == info.get("driver_version"), result
        for name, details in result["backends"].items():
            assert listed[(CHILDREN[gpu["vendor"]], name)] == 1, entries
            assert details["target_verified"] is True, details
            if gpu["vendor"] == "amd":
                assert set(details["codecs"].values()) == {"session_open_failed"}, details
                assert details["details"]["av1"]["failure"]["reason"] == "session_open_failed", details
            else:
                assert details["codecs"] == dict(zip(CODECS, ("supported", "supported", "unsupported_codec"))), details
    assert "OK  H.264 / HEVC" in text and "AV1 unsupported" in text, text
    print("Capability checks passed without running an encode test")

    amd = next(row for row in gpu_rows if row[0] == "amd")
    report, _, entries, _ = execute(
        parent, fake, runtime, "encode-hidden", {"amd": configured["amd"]}, [amd], windows
    )
    assert not any(entry["event"] == "report" for entry in entries), entries
    result = backend(next(gpu for gpu in report["gpus"] if gpu["vendor"] == "amd"))
    assert result["backends"]["amf"]["failure"]["reason"] == "device_not_visible", result

    nvidia = next(info for vendor, info in gpu_rows if vendor == "nvidia")
    hidden = dict(nvidia, encode=None, encode_test_visible=False)
    report, _, entries, _ = execute(
        parent, fake, runtime, "nvenc-encode-hidden", {"nvidia": {"targets": [hidden]}}, [("nvidia", nvidia)], windows
    )
    assert not any(entry["event"] == "report" for entry in entries), entries
    result = backend(next(gpu for gpu in report["gpus"] if gpu["vendor"] == "nvidia"))
    assert result["backends"]["nvenc"]["failure"]["reason"] == "device_not_visible", result
    assert result["cuda_compute_capability"] == nvidia["cuda_compute_capability"], result
    assert result["driver_version"] == nvidia["driver_version"], result


def main():
    parser = argparse.ArgumentParser(description="Test the parent CLI with fake probes.")
    parser.add_argument("--parent", type=Path, required=True)
    parser.add_argument("--fake", type=Path, required=True)
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    fake = args.fake.resolve(strict=True)
    windows = parent.suffix.lower() == ".exe"
    if windows:
        inventory = json.loads(run(parent, ["--inventory-only", "--json"]))
        gpu_rows = [
            (vendor, target(row["identity"]["pci_bdf"], index, row["identity"]["luid"]))
            for vendor, index in [("nvidia", 31), ("intel", 71), ("amd", 91)]
            for row in inventory["gpus"] if row["vendor"] == vendor
        ]
        assert len(gpu_rows) == 3 and {vendor for vendor, _ in gpu_rows} == set(VENDORS), inventory
    else:
        gpu_rows = [
            ("nvidia", target("abcd:01:00.0", 31)),
            ("nvidia", target("abcd:02:00.0", 93)),
            ("intel", target("0000:04:00.0", 71)),
            ("amd", target("0000:0f:00.0", 91)),
        ]
    amd = next(info for vendor, info in gpu_rows if vendor == "amd")
    work_dir = parent.parent if windows else None
    with tempfile.TemporaryDirectory(prefix="probe fixtures ", dir=work_dir) as staging:
        runtime = Path(staging)
        check_baseline(parent, fake, runtime, gpu_rows, windows)
        check_capabilities(parent, fake, runtime, gpu_rows, windows)
        check_unmatched(parent, fake, runtime, amd, windows)
        if not windows:
            check_vram_usage(parent, runtime, amd)
            intel = next(info for vendor, info in gpu_rows if vendor == "intel")
            check_auto_indices(parent, fake, runtime, intel)
        configurations = {}
        for vendor, info in gpu_rows:
            configurations.setdefault(vendor, {"targets": [], "auto_backend": "vaapi"})["targets"].append(info)
        report, _, entries, _ = execute(
            parent, fake, runtime, "inventory-only", configurations, gpu_rows, windows, inventory_only=True
        )
        assert all(entry["event"].startswith("inventory_") for entry in entries), entries
        assert all(backend(row)["status"] == "not_tested" for row in report["gpus"]), report
        print("Inventory-only mode ran no encode tests")


if __name__ == "__main__":
    main()
