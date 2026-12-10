#!/usr/bin/env python3
"""TEST-ONLY: mutants of definition_attestation.py (tooling task D).

Each mutant removes one rule from a copy of the attestation module and reruns the whole disposable acceptance against
it (--attest-dir). A mutant counts as killed only when the run exits 1 and prints FAIL lines.
"""
import argparse
import json
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent

MUTANTS = {
    "ignore_unknown": ('reasons.append(f"unknown {key}")', "pass"),
    "ignore_missing": ('reasons.append(f"missing {key}")', "pass"),
    "ignore_routine_definer": ('''"SQL_DATA_ACCESS", "SECURITY_TYPE", "SQL_MODE", "ROUTINE_COMMENT", "DEFINER",''',
                               '''"SQL_DATA_ACCESS", "SECURITY_TYPE", "SQL_MODE", "ROUTINE_COMMENT",'''),
    "ignore_security_type": ('''"SQL_DATA_ACCESS", "SECURITY_TYPE", "SQL_MODE",''',
                             '''"SQL_DATA_ACCESS", "SQL_MODE",'''),
    "ignore_routine_sql_mode": ('''"SECURITY_TYPE", "SQL_MODE", "ROUTINE_COMMENT"''',
                                '''"SECURITY_TYPE", "ROUTINE_COMMENT"'''),
    "ignore_routine_charset": (
        '''                  "CHARACTER_SET_CLIENT", "COLLATION_CONNECTION", "DATABASE_COLLATION")
PARAMETER_FIELDS''', '''                  "DATABASE_COLLATION")
PARAMETER_FIELDS'''),
    "ignore_parameters": ('objects[key]["PARAMETERS"].append(param)', "pass"),
    "ignore_trigger_order": ('"EVENT_OBJECT_TABLE", "ACTION_ORDER",', '"EVENT_OBJECT_TABLE",'),
    "ignore_event_status": ('"STARTS", "ENDS", "STATUS",', '"STARTS", "ENDS",'),
    "trust_claimed_digest": ('    reasons = report["reasons"]\n',
                             '    reasons = report["reasons"]\n    if claimed:\n        report["accept"] = True\n'
                             '        return report\n'),
    "skip_manifest_pin": ("if actual != pinned_digest:", "if False:"),
    "skip_authority_identity": ("if current != authority:", "if False:"),
    "skip_visibility_check": ("if missing or unknown:", "if False:"),
    "skip_unreadable_check": ("if value == NULL and field in", "if False and field in"),
    "skip_definer_check": ("        elif not exists:", "        elif False:"),
    "skip_event_scheduler": ('if state["event_scheduler"] != manifest["event_scheduler"]:', "if False:"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    root.mkdir(parents=True)
    source = (HERE / "definition_attestation.py").read_text()
    results = {}
    for name, (old, new) in MUTANTS.items():
        if source.count(old) != 1:
            print(f"{name}: substitution not found exactly once")
            results[name] = {"killed": False, "reason": "substitution not found"}
            continue
        mdir = root / f"attest-{name}"
        mdir.mkdir()
        (mdir / "definition_attestation.py").write_text(source.replace(old, new))
        run = subprocess.run([sys.executable, str(HERE / "run_definition_attestation.py"), "--root", str(root / name),
                              "--approval", args.approval, "--attest-dir", str(mdir)]
                             + (["--allow-root-daemon"] if args.allow_root_daemon else []),
                             capture_output=True, text=True)
        fails = [line.strip() for line in run.stdout.splitlines() if line.strip().startswith("FAIL ")]
        killed = run.returncode == 1 and bool(fails)
        results[name] = {"killed": killed, "exit": run.returncode, "failed_checks": len(fails), "first": fails[:6]}
        print(f"{name}: exit {run.returncode}, {len(fails)} failed checks")
        for line in fails[:4]:
            print(f"    {line}")
        if run.returncode not in (0, 1):
            print(run.stderr[-1500:])
    survived = [n for n, r in results.items() if not r["killed"]]
    print(f"killed {len(results) - len(survived)}/{len(results)}; survived: {survived}")
    (root / "definition_attestation_mutants.json").write_text(json.dumps(results, indent=1) + "\n")
    sys.exit(1 if survived else 0)


if __name__ == "__main__":
    main()
