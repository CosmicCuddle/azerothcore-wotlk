#!/usr/bin/env python3
"""TEST-ONLY: run run_hp_check.py once per deliberate fault in the reference handoff driver.

Each fault breaks one part of the protocol rule. A fault counts as killed only when the run exits 1 with FAIL lines.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_hp_check import FAULTS  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--only")
    args = parser.parse_args()
    root = Path(args.root)
    root.mkdir(parents=True)
    results = {}
    for name in FAULTS:
        if args.only and name not in args.only.split(","):
            continue
        r = subprocess.run([sys.executable, str(HERE / "run_hp_check.py"), "--root", str(root / name),
                            "--approval", args.approval, "--repo", args.repo, "--fault", name]
                           + (["--allow-root-daemon"] if args.allow_root_daemon else []),
                           capture_output=True, text=True)
        fails = [line.strip() for line in r.stdout.splitlines() if line.strip().startswith("FAIL")]
        if r.returncode == 1 and fails:
            results[name] = "killed"
        elif r.returncode == 0 and not fails:
            results[name] = "survived"
        else:
            results[name] = f"broken rc={r.returncode} {r.stderr[-300:]}"
        print(f"{name}: {results[name]}", flush=True)
        for line in fails[:4]:
            print(f"    {line[:200]}", flush=True)
        subprocess.run(["rm", "-rf", str(root / name / "data")], check=False)
    killed = sum(v == "killed" for v in results.values())
    print(f"killed {killed}/{len(results)}")
    sys.exit(0 if killed == len(results) else 1)


if __name__ == "__main__":
    main()
