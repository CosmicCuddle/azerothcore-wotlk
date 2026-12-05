#!/usr/bin/env python3
"""TEST-ONLY: mutants of the exact native #202/#203 code against run_native_journal_acceptance.py.

Each mutant changes one guard in one exact header and runs only the cases aimed at it, plus the supported positive
case, on its own new disposable instance under --root. A mutant is caught when a check fails and the positive case
still passes. Same isolation and approval rules as the runner.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[2] / "src/server"
MARKER = SRC / "game/Entities/Player/PB59MySqlRestartGrantMarker.h"
CONNECTION = SRC / "database/Database/Implementation/PB59MySqlCustodyConnection.h"
GRANT = SRC / "database/Database/Implementation/PB59MySqlGrantTransaction.h"
CODEC = SRC / "database/Database/Implementation/PB59GrantJournalCodec.h"
POSITIVE = "native_commit_records"
# name: (header, old, new, cases)
MUTANTS = {
    "marker_digest_not_recomputed": (MARKER, "        if (GrantJournalCodec::Digest(scope, root, "
                                     "journal->sealAllocator, journal->members) != journal->digest)\n"
                                     "            return std::nullopt;\n", "",
                                     ["digest_replayed_from_other_root", "digest_replayed_from_other_epoch"]),
    "marker_lock_wait_unattested": (MARKER, "@@SESSION.lock_wait_timeout = ?", "? IS NOT NULL",
                                    ["session_lock_wait_mismatch", "session_pool_reset_before_handoff"]),
    "marker_strict_unattested": (MARKER, "FIND_IN_SET('STRICT_ALL_TABLES', @@SESSION.sql_mode)", "TRUE",
                                 ["session_not_strict"]),
    "marker_role_unattested": (MARKER, "CAST(CURRENT_ROLE() AS BINARY) = ?", "? IS NOT NULL",
                               ["session_role_not_active"]),
    "marker_principal_unattested": (MARKER, "CAST(CURRENT_USER() AS BINARY) = ?", "? IS NOT NULL",
                                    ["session_wrong_principal"]),
    "marker_position_unchecked": (MARKER, "!Integer(fields[0], position) || position != journal.members.size() ||",
                                  "!Integer(fields[0], position) ||", ["members_reordered"]),
    "connection_reconnect_unchecked": (CONNECTION, "mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || "
                                       "reconnect ||", "(mysql_get_option(connection, MYSQL_OPT_RECONNECT, "
                                       "&reconnect), false) ||", ["session_reconnect_enabled"]),
    "connection_autocommit_unchecked": (CONNECTION, "!(connection->server_status & SERVER_STATUS_AUTOCOMMIT) ||", "",
                                        ["session_autocommit_off"]),
    "connection_open_transaction_allowed": (CONNECTION, "if (!Healthy() || (connection->server_status & "
                                            "SERVER_STATUS_IN_TRANS) ||", "if (!Healthy() ||",
                                            ["session_handed_over_in_transaction",
                                             "grant_lease_handed_over_in_transaction"]),
    "connection_id_unchecked": (CONNECTION, "ReadOne(\"SELECT CONNECTION_ID()\", {}) != connectionId ||", "",
                                ["session_lease_id_mismatch"]),
    "writer_reread_skipped": (GRANT, "if (!row || !VerifyStoredGrant(schema, *row))", "if (!row)",
                              ["item_row_altered_before_reread"]),
    "writer_commits_without_journal": (GRANT, "if (_journalStaged && CurrentInventoryWrite() == transaction)",
                                       "if (CurrentInventoryWrite() == transaction)",
                                       ["journal_member_insert_fails", "writer_without_journal_insert",
                                        "killed_after_items_before_journal"]),
    "codec_digest_ignores_root": (CODEC, "    Append(bytes, root.generation);\n    Append(bytes, root.ordinal);\n", "",
                                  ["digest_replayed_from_other_root"]),
    "codec_digest_ignores_epoch": (CODEC, "    bytes.append(reinterpret_cast<char const*>(scope.epoch.data()), "
                                   "scope.epoch.size());\n", "", ["digest_replayed_from_other_epoch"]),
}
# Backed up elsewhere, so expected to survive:
# - role and principal: without the role or as the world principal the lease has no custody privileges at all;
# - position: the member query orders by position and the decoder requires strictly increasing GUIDs;
# - connection id: Healthy() compares the lease's id with the client's thread id on every call;
# (connection_open_transaction_allowed is caught by the grant case only: on the marker path, SET TRANSACTION ISOLATION
# LEVEL inside an open transaction fails with 1568 and backs the guard up.)
# - commit without journal: a failed journal insert has already invalidated the lease.
EXPECTED_SURVIVORS = {"marker_role_unattested", "marker_principal_unattested", "marker_position_unchecked",
                      "connection_id_unchecked", "writer_commits_without_journal"}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    root = args.root.resolve()
    root.mkdir(mode=0o700)
    ok = True
    for name, (header, old, new, cases) in MUTANTS.items():
        text = header.read_text()
        if text.count(old) != 1:
            sys.exit(f"mutant {name}: pattern not unique")
        path = root / f"{name}.h"
        path.write_text(text.replace(old, new))
        cmd = [sys.executable, str(HERE / "run_native_journal_acceptance.py"), "--root", str(root / name),
               "--approval", args.approval, "--override", f"{header.name}={path}",
               "--only", ",".join([POSITIVE] + cases)]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=1200)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        built = "cases," in r.stdout
        caught = r.returncode != 0 and bool(fails) and built
        positive_broken = any(f.startswith(f"FAIL {POSITIVE}:") for f in fails)
        expected = name not in EXPECTED_SURVIVORS
        ok = ok and built and caught == expected and not positive_broken
        label = "caught  " if caught else "SURVIVED" if built else "NO BUILD"
        last = r.stdout.strip().splitlines()[-1][:160] if r.stdout.strip() else r.stderr.strip()[-160:]
        note = " (expected: backed up elsewhere)" if not expected else ""
        print(f"{label} {name}{note}: {len(fails)} failed checks; "
              f"first: {fails[0][:160] if fails else last}{'; POSITIVE CASE BROKEN' if positive_broken else ''}")
    print("all mutants as expected" if ok else "MUTANT RESULTS UNEXPECTED")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
