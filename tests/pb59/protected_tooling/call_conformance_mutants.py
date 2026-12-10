#!/usr/bin/env python3
"""TEST-ONLY: mutants of the strict reference consumer in call_client.cpp (tooling task C).

Each mutant removes one rule from the strict consumer, rebuilds call_client from a copy of the source and runs the
whole conformance fixture against a fresh disposable server. A mutant counts as killed only when the run exits 1 and
prints FAIL lines; a crash or a compile failure does not count.
"""
import argparse
import json
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent

MUTANTS = {
    "no_in_trans_check": ('if (!(Status() & SERVER_STATUS_IN_TRANS))\n                return fail("transaction"',
                          'if (false)\n                return fail("transaction"'),
    "no_type_check": ("if (type != MYSQL_TYPE_LONGLONG)", "if (false)"),
    "error_after_scalar_ignored": ('if (next != 0)\n                return fail("status", next > 0',
                                   'if (next < 0)\n                return fail("status", next > 0'),
    "no_extra_set_check": ("if (statusFields != 0)", "if (false)"),
    "no_row_count_check": ("if (rows != 1)", "if (false)"),
    "no_null_check": ("if (columns[0].isNull || columns[0].error)", "if (false)"),
    "poison_keeps_session": ('''            _poisoned = true;
            _poisonStage = where;
            if (_open)
            {
                mysql_close(_db);
                events.Add("mysql_close", ",\\"after\\":\\"poison\\"");
            }
            _open = false;''', '''            (void)events;
            _poisonStage = where;'''),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    root.mkdir(parents=True)
    source = (HERE / "call_client.cpp").read_text()
    results = {}
    for name, (old, new) in MUTANTS.items():
        if source.count(old) != 1:
            print(f"{name}: substitution not found exactly once")
            results[name] = {"killed": False, "reason": "substitution not found"}
            continue
        mutant = root / f"call_client-{name}.cpp"
        mutant.write_text(source.replace(old, new))
        run = subprocess.run([sys.executable, str(HERE / "run_call_conformance.py"), "--root", str(root / name),
                              "--approval", args.approval, "--client-source", str(mutant)]
                             + (["--allow-root-daemon"] if args.allow_root_daemon else []),
                             capture_output=True, text=True)
        fails = [line.strip() for line in run.stdout.splitlines() if line.strip().startswith("FAIL ")]
        killed = run.returncode == 1 and bool(fails)
        results[name] = {"killed": killed, "exit": run.returncode, "failed_checks": len(fails), "first": fails[:6]}
        print(f"{name}: exit {run.returncode}, {len(fails)} failed checks")
        for line in fails[:6]:
            print(f"    {line}")
        if run.returncode not in (0, 1):
            print(run.stderr[-1500:])
    survived = [n for n, r in results.items() if not r["killed"]]
    print(f"killed {len(results) - len(survived)}/{len(results)}; survived: {survived}")
    (root / "call_conformance_mutants.json").write_text(json.dumps(results, indent=1) + "\n")
    sys.exit(1 if survived else 0)


if __name__ == "__main__":
    main()
