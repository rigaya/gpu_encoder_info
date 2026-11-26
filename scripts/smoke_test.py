"""配布ディレクトリから親を起動してJSONレポートを検証する。"""

import argparse
import json
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description="Run the packaged CLI and check its JSON report.")
    parser.add_argument("directory", type=Path, help="Distribution directory")
    parser.add_argument("--platform", choices=("linux", "windows"))
    parser.add_argument("--timeout", type=int, default=300, help="Time limit for the whole command in seconds")
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("Set --timeout to a positive number of seconds")
    folder = args.directory.resolve()
    platform = args.platform or ("windows" if (folder / "gpu_encoder_info.exe").is_file() else "linux")
    executable = folder / ("gpu_encoder_info.exe" if platform == "windows" else "gpu_encoder_info")
    try:
        result = subprocess.run(
            [executable, "--json"], cwd=folder, capture_output=True, timeout=args.timeout
        )
        if result.returncode != 0:
            raise ValueError(f"The parent CLI exited with code {result.returncode}")
        report = json.loads(result.stdout)
        if not isinstance(report, dict) or report.get("inventory_status") not in ("complete", "partial"):
            raise ValueError("Unexpected inventory_status in the JSON report")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        print(f"Distribution smoke test failed ({error})", file=sys.stderr)
        return 1
    sys.stdout.buffer.write(result.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
