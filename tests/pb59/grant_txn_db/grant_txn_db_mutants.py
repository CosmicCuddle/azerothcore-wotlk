#!/usr/bin/env python3
"""TEST-ONLY: each mutant of the exact #190/#195 headers must make run_grant_txn_db_acceptance.py fail.

Same isolation and approval rules as the runner. Each mutant gets its own new disposable instance under --root.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
IMPL = HERE.parents[2] / "src/server/database/Database/Implementation"
TXN, WRITER = "PB59MySqlGrantTransaction.h", "PB59ProtectedGrantWriter.h"
MUTANTS = {
    "reconnect_allowed": (TXN, "|| reconnect ||", "|| false ||"),
    "replace_instead_of_insert": (TXN, ("INSERT INTO `", "mysql_stmt_affected_rows(statement.get()) == 1 &&"),
                                  ("REPLACE INTO `", "true &&")),
    "commit_result_ignored": (TXN, ("mysql_commit(_connection.get()) == 0 && Healthy() && !InTransaction()",),
                              ("(mysql_commit(_connection.get()), true)",)),
    "abandon_keeps_connection": (TXN, "        _active = false;\n        _connection.reset();\n",
                                 "        _active = false;\n"),
    "no_custody_retained": (WRITER, "            if (startedPlan)\n"
                            "                session.RetainGrantCustody(startedPlan);\n", ""),
    "connection_identity_unchecked": (TXN, ("ReadOne(\"SELECT CONNECTION_ID()\", {}) != transaction.connection ||",
                                            "_transaction.connection == mysql_thread_id(connection) &&"),
                                      ("", "")),
    # #195: warnings are now refused by the connection-level check in Healthy().
    "warning_refusal_bypassed": (TXN, "!mysql_errno(connection) && !mysql_warning_count(connection) &&",
                                 "!mysql_errno(connection) &&"),
}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root = args.root.resolve()
    root.mkdir(mode=0o700)
    caught = 0
    for name, (header, old, new) in MUTANTS.items():
        text = (IMPL / header).read_text()
        for o, n in zip(*((old, new) if isinstance(old, tuple) else ((old,), (new,)))):
            if text.count(o) != 1:
                sys.exit(f"mutant {name}: pattern not unique")
            text = text.replace(o, n)
        path = root / f"{name}.h"
        path.write_text(text)
        cmd = [sys.executable, str(HERE / "run_grant_txn_db_acceptance.py"), "--root", str(root / name),
               "--approval", args.approval, "--override", f"{header}={path}"]
        # A quoted #include searches the includer's directory first, so a mutated writer header is only picked up if
        # the transaction header that includes it sits beside it in the build directory (the runner copies it).
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        ok = r.returncode != 0 and fails
        caught += bool(ok)
        print(f"{'caught  ' if ok else 'SURVIVED'} {name}: {len(fails)} failed checks; first: "
              f"{fails[0][:150] if fails else r.stderr.strip()[-200:]}")
    print(f"{caught}/{len(MUTANTS)} caught")
    sys.exit(0 if caught == len(MUTANTS) else 1)


if __name__ == "__main__":
    main()
