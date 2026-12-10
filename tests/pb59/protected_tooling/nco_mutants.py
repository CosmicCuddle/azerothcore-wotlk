#!/usr/bin/env python3
"""TEST-ONLY: mutants of the native owner headers for run_nco_check.py. Each mutant is a scratch copy of one pinned
header with one check removed; the pinned headers are never edited. A mutant is killed only when the suite exits 1
with FAIL lines. Mutants of the event-observation SQL that survive are reported as clauses this suite cannot tell
apart on MySQL 8.0.46, not as proven redundant.
"""
import argparse
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_nco_check as nco  # noqa: E402

OWNER = "PB59MySqlCustodyConnection.h"
IDENTITY = "PB59PreparedCallTransactionIdentity.h"
I20 = " " * 20
MUTANTS = {
    "no_commit_guard": (OWNER, "if (_protectedCallStarted)\n", "if (false)\n"),
    "no_first_event_check": (OWNER, "MatchesPhysicalThread() &&\n" + I20 + "_protectedCallIdentity.Verify() && "
                             "verifyAuthority()", "MatchesPhysicalThread() &&\n" + I20 + "verifyAuthority()"),
    "no_second_event_check": (OWNER, "verifyAuthority() &&\n" + I20 + "_protectedCallIdentity.Verify() && Current();",
                              "verifyAuthority() &&\n" + I20 + "Current();"),
    "no_authority_check": (OWNER, "_protectedCallIdentity.Verify() && verifyAuthority() &&",
                           "_protectedCallIdentity.Verify() && (verifyAuthority(), true) &&"),
    "sql_no_active_state": (IDENTITY, "AND tx.END_EVENT_ID IS NULL AND tx.STATE = 'ACTIVE' ", ""),
    "sql_no_instrumented_thread": (IDENTITY, "AND worker.INSTRUMENTED = 'YES' ", ""),
    "sql_no_instrument_enabled": (IDENTITY, "AND EXISTS (SELECT 1 FROM performance_schema.setup_instruments "
                                  "\"\n            \"WHERE NAME = 'transaction' AND ENABLED = 'YES') ", ""),
    "sql_no_consumers": (IDENTITY, "AND 3 = (SELECT COUNT(*) FROM performance_schema.setup_consumers WHERE ENABLED = "
                         "'YES' \"\n            \"AND NAME IN ('global_instrumentation', 'thread_instrumentation', "
                         "'events_transactions_current'))", "\"\n            \""),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--only")
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    root.mkdir(parents=True)
    paths = {pathlib.Path(p).name: p for p, _ in nco.PINNED}
    results = {}
    for name, (header, old, new) in MUTANTS.items():
        if args.only and name not in args.only.split(","):
            continue
        original = subprocess.run(["git", "-C", args.repo, "show", f"{nco.PIN}:{paths[header]}"],
                                  capture_output=True, text=True, check=True).stdout
        if original.count(old) != 1:
            print(f"{name}: pattern found {original.count(old)} times")
            results[name] = "invalid"
            continue
        copy = root / f"{name}.h"
        copy.write_text(original.replace(old, new))
        r = subprocess.run([sys.executable, str(HERE / "run_nco_check.py"), "--root", str(root / name),
                            "--approval", args.approval, "--repo", args.repo, "--builds", "plain",
                            "--mutant", f"{header}={copy}"] + (["--allow-root-daemon"] if args.allow_root_daemon
                                                               else []), capture_output=True, text=True)
        fails = [line.strip() for line in r.stdout.splitlines() if line.strip().startswith("FAIL")]
        if r.returncode == 1 and fails:
            results[name] = "killed"
        elif r.returncode == 0 and not fails:
            results[name] = "survived"
        else:
            results[name] = f"broken rc={r.returncode} {r.stderr[-300:]}"
        print(f"{name}: {results[name]}")
        for line in fails[:4]:
            print(f"    {line[:200]}")
    behavioural = {k: v for k, v in results.items() if not k.startswith("sql_")}
    killed = sum(v == "killed" for v in behavioural.values())
    print(f"behavioural mutants killed {killed}/{len(behavioural)}")
    print("observation SQL clauses: " + ", ".join(f"{k}={v}" for k, v in results.items() if k.startswith("sql_")))
    sys.exit(0 if killed == len(behavioural) and "invalid" not in results.values() else 1)


if __name__ == "__main__":
    main()
