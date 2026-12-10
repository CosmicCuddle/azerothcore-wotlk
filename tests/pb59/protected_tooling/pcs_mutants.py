#!/usr/bin/env python3
"""TEST-ONLY: helper mutants for run_pcs_check.py. Each mutant is a scratch copy of the pinned header with one check
removed; the pinned header itself is never edited. A mutant is killed only when the suite exits 1 with FAIL lines.
"""
import argparse
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_pcs_check as pcs  # noqa: E402

MUTANTS = {
    "no_unsigned_check": ("!(field->flags & UNSIGNED_FLAG) || ", ""),
    "no_in_trans_check": ("(connection->server_status & SERVER_STATUS_IN_TRANS) &&", "true &&"),
    "no_readonly_check": ("!(connection->server_status & SERVER_STATUS_IN_TRANS_READONLY) &&", "true &&"),
    "no_warning_check": ("!mysql_warning_count(connection);", "true;"),
    "no_connection_id_check": ("mysql_thread_id(connection) == connectionId &&", "true &&"),
    "no_second_fetch_check": ("if (mysql_stmt_fetch(statement) != MYSQL_NO_DATA || !healthy() ||",
                              "if (!healthy() ||"),
    "no_extra_set_check": ("mysql_stmt_field_count(statement) != 0)", "false)"),
    "no_null_check": ("!= 0 || _isNull || _error ||", "!= 0 || _error ||"),
    "reusable": ("if (std::exchange(_attempted, true))", "if (false)"),
}

EQUIVALENT = {"no_extra_set_check"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    root.mkdir(parents=True)
    original = subprocess.run(["git", "-C", args.repo, "show", f"{pcs.PIN}:{pcs.HEADER[0]}"], capture_output=True,
                              text=True, check=True).stdout
    results = {}
    for name, (old, new) in MUTANTS.items():
        if original.count(old) != 1:
            print(f"{name}: pattern not found exactly once")
            results[name] = "invalid"
            continue
        header = root / f"{name}.h"
        header.write_text(original.replace(old, new))
        r = subprocess.run([sys.executable, str(HERE / "run_pcs_check.py"), "--root", str(root / name),
                            "--approval", args.approval, "--repo", args.repo, "--builds", "plain",
                            "--mutant-header", str(header)] + (["--allow-root-daemon"] if args.allow_root_daemon
                                                               else []), capture_output=True, text=True)
        fails = [line.strip() for line in r.stdout.splitlines() if line.strip().startswith("FAIL")]
        results[name] = "killed" if r.returncode == 1 and fails else f"SURVIVED rc={r.returncode}"
        print(f"{name}: {results[name]}")
        for line in fails[:4]:
            print(f"    {line[:200]}")
    counted = {k: v for k, v in results.items() if k not in EQUIVALENT}
    killed = sum(v == "killed" for v in counted.values())
    equivalent = ", ".join(f"{k}={results[k]}" for k in EQUIVALENT)
    print(f"killed {killed}/{len(counted)} (equivalent, not counted: {equivalent})")
    sys.exit(0 if killed == len(counted) else 1)


if __name__ == "__main__":
    main()
