"""配布ディレクトリから親を起動してJSONレポートを検証する。"""

import argparse
import json
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="配布ディレクトリ")
    parser.add_argument("--platform", choices=("linux", "windows"))
    parser.add_argument("--timeout", type=int, default=300, help="親全体の制限時間（秒）")
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("制限時間には正の秒数を指定してください")
    folder = args.directory.resolve()
    platform = args.platform or ("windows" if (folder / "gpu-encoder-info.exe").is_file() else "linux")
    executable = folder / ("gpu-encoder-info.exe" if platform == "windows" else "gpu-encoder-info")
    try:
        result = subprocess.run(
            [executable, "--json"], cwd=folder, capture_output=True, timeout=args.timeout
        )
        if result.returncode != 0:
            raise ValueError(f"親CLIの終了コード {result.returncode}")
        report = json.loads(result.stdout)
        if not isinstance(report, dict) or report.get("inventory_status") not in ("complete", "partial"):
            raise ValueError("JSONのinventory_statusが想定外")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        print(f"配布版の起動確認に失敗しました ({error})", file=sys.stderr)
        return 1
    sys.stdout.buffer.write(result.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
