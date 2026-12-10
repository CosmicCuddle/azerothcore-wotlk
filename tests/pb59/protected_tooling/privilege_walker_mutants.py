#!/usr/bin/env python3
"""TEST-ONLY: each mutant removes one safeguard from a copy of privilege_walker.py; the acceptance run must fail.

A mutant that survives (exit 0) means the acceptance cases do not pin that safeguard. Every run uses its own fresh
disposable mysqld under --root/<mutant>; runs are sequential (one mysqld at a time).
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MUTANTS = {
    "no_role_recursion": [("visit(child, path + [node])", "pass")],
    "ignore_mandatory_roles": [("mandatory = _mandatory(oracle)", "mandatory = []")],
    "login_state_only": [('("all", granted)', '("all", login)')],
    "ignore_role_admin_option": [('role_admin.add(("role_admin", r[0], r[1]))', "pass"),
                                 ('grants.add(("role_admin", child[0], child[1]))', "pass")],
    "ignore_proxy_grants": [('grants.add(("proxy", puser, phost))', "pass")],
    "ignore_unknown": [("unknown = sorted(set(unknown))", "unknown = []")],
    "ignore_probe_disagreement": [("    if probes is not None:\n        for p in probes:",
                                   "    if False:\n        for p in probes:")],
    "no_cycle_detection": [("            if node in path:", "            if False:")],
    "ignore_activate_all": [('activate_all = oracle.value("SELECT @@GLOBAL.activate_all_roles_on_login") == "1"',
                             "activate_all = False")],
    "identity_trusts_declaration": [('"exact": chosen == (user, host)', '"exact": True')],
    "ignore_unlocked_roles": [("        elif row[0][0] != \"Y\":", "        elif False:")],
}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    source = (HERE / "privilege_walker.py").read_text()
    args.root.mkdir(parents=True, mode=0o700)
    results = {}
    for name, edits in MUTANTS.items():
        text = source
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit(f"mutant {name}: pattern found {text.count(old)} times: {old!r}")
            text = text.replace(old, new)
        mdir = args.root / f"walker-{name}"
        mdir.mkdir()
        (mdir / "privilege_walker.py").write_text(text)
        cmd = [sys.executable, str(HERE / "run_privilege_walker_acceptance.py"), "--root", str(args.root / name),
               "--approval", args.approval, "--walker-dir", str(mdir)]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=1200)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        results[name] = {"exit": r.returncode, "killed": r.returncode == 1 and bool(fails), "failed_checks": fails}
        print(f"{name}: exit {r.returncode}, {len(fails)} failed checks", flush=True)
        for line in fails[:4]:
            print("   ", line[:200])
    out = args.root / "privilege_walker_mutants.json"
    out.write_text(json.dumps(results, indent=1) + "\n")
    survived = [n for n, v in results.items() if not v["killed"]]
    print(f"killed {len(results) - len(survived)}/{len(results)}; survived: {survived}")
    sys.exit(1 if survived else 0)


if __name__ == "__main__":
    main()
