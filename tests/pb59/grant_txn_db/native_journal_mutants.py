#!/usr/bin/env python3
"""TEST-ONLY: mutants of the exact native journal, marker, #206 clearance, #208 session attestation and #210
stored-journal readback code against run_native_journal_acceptance.py.

Each mutant edits one guard (a pair mutant: a guard together with the guard that backs it up) in the exact headers and
runs only the cases aimed at it, plus the two supported positive cases (marker, and marker then clearance), on its own
new disposable instance under --root. A mutant is caught when a check fails and both positive cases still pass. Same
isolation and approval rules as the runner.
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
MARKER_CORE = SRC / "game/Entities/Player/PB59RestartGrantMarker.h"
CLEAR = SRC / "game/Entities/Player/PB59RestartGrantClearance.h"
CLEAR_MYSQL = SRC / "game/Entities/Player/PB59MySqlRestartGrantClearance.h"
PROTECTED = SRC / "database/Database/Implementation/PB59ProtectedGrantWriter.h"
POSITIVES = ["native_commit_records", "clear_after_marker"]
VERIFY = ("SELECT CAST(DATABASE() AS BINARY) = ? AND CAST(CURRENT_USER() AS BINARY) = ? \"\n"
          "            \"AND CAST(CURRENT_ROLE() AS BINARY) = ? AND @@SESSION.lock_wait_timeout = ? \"\n"
          "            \"AND @@SESSION.innodb_lock_wait_timeout = ? \"\n"
          "            \"AND (FIND_IN_SET('STRICT_ALL_TABLES', @@SESSION.sql_mode) \"\n"
          "            \"OR FIND_IN_SET('STRICT_TRANS_TABLES', @@SESSION.sql_mode))")


def verify_without(old, new):
    """#208: one attested setting of MySqlCustodySessionSettings::Verify replaced by a tautology."""
    assert VERIFY.count(old) == 1
    return (CONNECTION, VERIFY, VERIFY.replace(old, new))


# Single edits that the combinations below reuse.
E_POSITION = (MARKER, "!Integer(fields[0], position) || position != journal.members.size() ||",
              "!Integer(fields[0], position) ||")
E_GUID_ORDER = (MARKER, "item <= previous || ", "(void(previous), false) || ")
E_DIGEST = (MARKER, "        if (GrantJournalCodec::Digest(scope, root, journal->sealAllocator, journal->members,\n"
            "                journal->format, journal->planSerial) != journal->digest)\n"
            "            return std::nullopt;\n",
            "")
E_CONNECTION_ID = (CONNECTION, "ReadOne(\"SELECT CONNECTION_ID()\", {}) != connectionId ||", "")
E_THREAD_ID = (CONNECTION, "_connectionId && _connectionId == mysql_thread_id(connection) &&", "_connectionId &&")
E_JOURNAL_FLAG = (GRANT, "if (_journalStaged && CurrentInventoryWrite() == transaction && ",
                  "if (CurrentInventoryWrite() == transaction && ")
E_INVALIDATE = (GRANT, "    [[nodiscard]] bool FailWrite() noexcept\n    {\n        _connection.Invalidate();\n",
                "    [[nodiscard]] bool FailWrite() noexcept\n    {\n")
E_CALLER = (PROTECTED, "if (!_session.StageSelectedGrantJournal(*_transaction, *_authority, plan->items) || "
            "!Current() ||",
            "if (((void)_session.StageSelectedGrantJournal(*_transaction, *_authority, plan->items), false) || "
            "!Current() ||")
E_ERRNO = (CONNECTION, "\n            !mysql_errno(connection) && !mysql_warning_count",
           "\n            !mysql_warning_count")
# The connection itself invalidates the lease after any failed statement.
E_STATEMENT_INVALIDATE = [(CONNECTION, "            return true;\n        Invalidate();\n        return false;",
                           "            return true;\n        return false;"),
                          (CONNECTION, "                return affected;\n        }\n        Invalidate();\n",
                           "                return affected;\n        }\n")]
JOURNAL_FAILURES = ["journal_member_insert_fails", "writer_without_journal_insert", "killed_after_items_before_journal"]
# The drift fires on the first operator read after the INSERT, so both edits keep the read and drop the comparison.
E_MARKER_OPERATOR = [(MARKER, "[&] { return CurrentRecoveryOperator(transaction) == _operator; }",
                      "[&] { return (void)CurrentRecoveryOperator(transaction), true; }"),
                     (MARKER_CORE, "_transport.CurrentRecoveryOperator(*_transaction) == std::string_view(_operator));",
                      "((void)_transport.CurrentRecoveryOperator(*_transaction), true));")]
# Every comparison of the clearance session's operator: the review, the marker read, both sides of Execute, the
# commit, and the core's Current().
E_CLEAR_OPERATOR = [(CLEAR_MYSQL, "if (!review || CurrentClearanceOperator(transaction) != "
                     "review->inventory.binding.operatorId)", "if (!review)"),
                    (CLEAR_MYSQL, "_operator.empty() ||\n            CurrentClearanceOperator(transaction) != "
                     "_operator)\n",
                     "_operator.empty())\n"),
                    (CLEAR_MYSQL, "_operator.empty() ||\n            CurrentClearanceOperator(transaction) != "
                     "_operator || "
                     "_mutations", "_operator.empty() || _mutations"),
                    (CLEAR_MYSQL, "if (!affected || CurrentClearanceOperator(transaction) != _operator ||",
                     "if (!affected ||"),
                    (CLEAR_MYSQL, "[&] { return CurrentClearanceOperator(transaction) == _operator; }",
                     "[] { return true; }"),
                    (CLEAR, "(_operator.empty() || _transport.CurrentClearanceOperator(*_transaction) == "
                     "std::string_view(_operator))", "true")]
# name: ([(header, old, new), ...], cases). Every edit must match exactly once.
MUTANTS = {
    "marker_digest_not_recomputed": ([(MARKER, "        if (GrantJournalCodec::Digest(scope, root, "
                                       "journal->sealAllocator, journal->members,\n                journal->format, "
                                       "journal->planSerial) != journal->digest)\n            return std::nullopt;\n",
                                       "")],
                                     ["digest_replayed_from_other_root", "digest_replayed_from_other_epoch"]),
    "marker_position_unchecked": ([(MARKER, "!Integer(fields[0], position) || position != journal.members.size() ||",
                                    "!Integer(fields[0], position) ||")], ["members_reordered"]),
    "connection_reconnect_unchecked": ([(CONNECTION, "mysql_get_option(connection, MYSQL_OPT_RECONNECT, &reconnect) || "
                                         "reconnect ||", "(mysql_get_option(connection, MYSQL_OPT_RECONNECT, "
                                         "&reconnect), false) ||")],
                                       ["session_reconnect_enabled", "clear_reconnect_enabled"]),
    "connection_autocommit_unchecked": ([(CONNECTION, "!(connection->server_status & SERVER_STATUS_AUTOCOMMIT) ||",
                                          "")], ["session_autocommit_off"]),
    "connection_open_transaction_allowed": ([(CONNECTION, "if (!Healthy() || (connection->server_status & "
                                              "SERVER_STATUS_IN_TRANS) ||", "if (!Healthy() ||")],
                                            ["session_handed_over_in_transaction",
                                             "grant_lease_handed_over_in_transaction",
                                             "clear_handed_over_in_transaction"]),
    "connection_id_unchecked": ([(CONNECTION, "ReadOne(\"SELECT CONNECTION_ID()\", {}) != connectionId ||", "")],
                                ["session_lease_id_mismatch"]),
    "writer_reread_skipped": ([(GRANT, "if (!row || !VerifyStoredGrant(schema, *row))", "if (!row)")],
                              ["item_row_altered_before_reread"]),
    "writer_commits_without_journal": ([(GRANT, "if (_journalStaged && CurrentInventoryWrite() == transaction && ",
                                         "if (CurrentInventoryWrite() == transaction && ")],
                                       ["journal_member_insert_fails", "writer_without_journal_insert",
                                        "killed_after_items_before_journal"]),
    "codec_digest_ignores_root": ([(CODEC, "    Append(bytes, root.generation);\n    Append(bytes, root.ordinal);\n",
                                    "")], ["digest_replayed_from_other_root"]),
    "codec_digest_ignores_epoch": ([(CODEC, "    bytes.append(reinterpret_cast<char const*>(scope.epoch.data()), "
                                     "scope.epoch.size());\n", "")], ["digest_replayed_from_other_epoch"]),
    "selection_plan_unchecked": ([(MARKER_CORE, "selection.planSerial != review.planSerial ||", "")],
                                 ["marker_plan_serial_redigested", "clear_plan_serial_redigested",
                                  "clear_forged_plan_serial", "clear_journal_legacy_format"]),
    "clear_review_operator_unchecked": ([(CLEAR_MYSQL, "if (!review || CurrentClearanceOperator(transaction) != "
                                          "review->inventory.binding.operatorId)", "if (!review)")],
                                        ["clear_review_operator_mismatch"]),
    "clear_marker_not_compared": ([(CLEAR, "*marker != review->marker ||", "")],
                                  ["clear_marker_operator_changed", "clear_marker_approval_changed",
                                   "clear_marker_selection_changed", "clear_forged_marker_approval",
                                   "clear_forged_marker_operator"]),
    "clear_marker_approval_reusable": ([(CLEAR, "marker.markerApproval != request.approval && ", "")],
                                       ["clear_same_approval_as_marker"]),
    "clear_contents_unverified": ([(CLEAR, "*marker != review->marker ||\n                !RestartGrantDetail::"
                                    "VerifyLockedContents(_transport, *_transaction, evidence, review->inventory,\n"
                                    "                    readRoot, [&] { return Current(); }))",
                                    "*marker != review->marker)")],
                                  ["clear_selected_item_missing", "clear_original_item_missing",
                                   "clear_selected_item_in_mail", "clear_selected_item_gift_wrapped",
                                   "clear_subset_unselected_present", "clear_plan_serial_redigested"]),
    # ---- #208: each attested setting, and each place the settings are verified ----
    "session_schema_unattested": ([verify_without("CAST(DATABASE() AS BINARY) = ?", "? IS NOT NULL")],
                                  ["session_wrong_default_schema", "grant_wrong_schema_at_start",
                                   "grant_schema_drift_before_commit"]),
    "session_principal_unattested": ([verify_without("CAST(CURRENT_USER() AS BINARY) = ?", "? IS NOT NULL")],
                                     ["session_wrong_principal", "session_other_principal_expected",
                                      "grant_wrong_principal_at_start", "grant_principal_change_before_commit"]),
    "session_role_unattested": ([verify_without("CAST(CURRENT_ROLE() AS BINARY) = ?", "? IS NOT NULL")],
                                ["session_role_not_active", "session_other_role_expected",
                                 "grant_role_inactive_at_start", "grant_other_role_expected_at_start",
                                 "grant_role_drift_before_commit", "marker_role_drift_before_commit",
                                 "clear_role_drift_before_commit", "clear_role_not_active"]),
    "session_metadata_wait_unattested": ([verify_without("@@SESSION.lock_wait_timeout = ?", "? IS NOT NULL")],
                                         ["session_lock_wait_mismatch", "grant_metadata_wait_mismatch_at_start",
                                          "grant_metadata_wait_drift_before_commit",
                                          "marker_metadata_wait_drift_before_commit",
                                          "clear_metadata_wait_drift_before_commit"]),
    "session_row_wait_unattested": ([verify_without("@@SESSION.innodb_lock_wait_timeout = ?", "? IS NOT NULL")],
                                    ["row_wait_mismatch_refused_at_open", "grant_row_wait_mismatch_at_start",
                                     "grant_row_wait_drift_before_commit", "marker_row_wait_drift_before_commit",
                                     "clear_row_wait_drift_before_commit", "clear_row_wait_mismatch"]),
    "session_strict_unattested": ([verify_without("(FIND_IN_SET('STRICT_ALL_TABLES', @@SESSION.sql_mode) \"\n"
                                                  "            \"OR FIND_IN_SET('STRICT_TRANS_TABLES', "
                                                  "@@SESSION.sql_mode))", "TRUE")],
                                  ["session_not_strict", "grant_not_strict_at_start",
                                   "grant_strict_drift_before_commit", "marker_strict_drift_before_commit",
                                   "clear_strict_drift_before_commit"]),
    "session_zero_bounds_valid": ([(CONNECTION, "metadataLockWaitSeconds && rowLockWaitSeconds;", "true;")],
                                  ["clear_zero_row_bound_refused"]),
    "writer_begin_unverified": ([(GRANT, "        if (!settings.Verify(_connection))\n        {\n"
                                  "            Abandon();\n            return false;\n        }\n", "")],
                                ["grant_row_wait_mismatch_at_start", "grant_metadata_wait_mismatch_at_start",
                                 "grant_not_strict_at_start", "grant_wrong_schema_at_start",
                                 "grant_wrong_principal_at_start", "grant_other_role_expected_at_start",
                                 "grant_pool_reset_before_handoff"]),
    "writer_commit_unverified": ([(GRANT, "CurrentInventoryWrite() == transaction && _settings.Verify(_connection))",
                                   "CurrentInventoryWrite() == transaction)")],
                                 ["grant_row_wait_drift_before_commit", "grant_metadata_wait_drift_before_commit",
                                  "grant_role_drift_before_commit", "grant_strict_drift_before_commit",
                                  "grant_schema_drift_before_commit", "grant_pool_reset_before_commit",
                                  "grant_principal_change_before_commit"]),
    "lease_open_unverified": ([(MARKER, "_connection.Begin(id, true) && _settings.mysql.Verify(_connection) && "
                                "CurrentTransaction()", "_connection.Begin(id, true) && CurrentTransaction()")],
                              ["session_lock_wait_mismatch", "session_not_strict", "session_other_role_expected",
                               "session_other_principal_expected", "session_wrong_default_schema",
                               "row_wait_mismatch_refused_at_open", "clear_row_wait_mismatch",
                               "clear_zero_row_bound_refused"]),
    "lease_commit_unverified": ([(MARKER, "if (BorrowLockedPrimary(transaction) && _settings.mysql.Verify(_connection) "
                                  "&&", "if (BorrowLockedPrimary(transaction) &&")],
                                ["marker_row_wait_drift_before_commit", "marker_metadata_wait_drift_before_commit",
                                 "marker_strict_drift_before_commit", "clear_row_wait_drift_before_commit",
                                 "clear_metadata_wait_drift_before_commit", "clear_strict_drift_before_commit"]),
    "marker_commit_operator_unchecked": ([(MARKER, "[&] { return CurrentRecoveryOperator(transaction) == _operator; }",
                                           "[] { return true; }")], ["marker_operator_drift_before_commit"]),
    # ---- #210: the stored-journal readback before commit ----
    "readback_header_unverified": ([(GRANT, "if (_connection.ReadBound(GrantJournalStatement::VerifyStoredSet, set) "
                                     "!= 1 ||\n                _connection", "if (_connection")],
                                   ["journal_header_plan_altered_on_insert", "journal_header_epoch_altered_on_insert",
                                    "journal_header_count_altered_on_insert", "journal_readback_plan_denied"]),
    "readback_count_unchecked": ([(GRANT, " != 1 ||\n                _connection.ReadBound(GrantJournalStatement::"
                                   "CountStoredMembers, memberCount) != count)",
                                   " != 1 ||\n                (void(memberCount), false))")],
                                 ["journal_extra_member_on_insert"]),
    "readback_members_unverified": ([(GRANT, "                if (_connection.ReadBound(GrantJournalStatement::"
                                      "VerifyStoredMember, bindings) != 1)\n                    return FailWrite();\n",
                                      "                (void)bindings;\n")],
                                    ["journal_payload_altered_on_insert", "journal_member_moved_on_insert",
                                     "journal_member_guid_altered_on_insert", "journal_readback_payload_denied"]),
    # ---- the child (recovery) attempt negative controls ----
    "marker_children_uncounted": ([(MARKER_CORE, "                readRoot(ClearanceStatement::CountChildren) != 0 "
                                    "||\n",
                                    "")], ["marker_child_attempt_by_writer"]),
    "clear_children_uncounted": ([(CLEAR, "                !LockGrantOriginals(readRoot, request.root, writes) ||\n"
                                   "                readRoot(ClearanceStatement::CountChildren) != 0)",
                                   "                !LockGrantOriginals(readRoot, request.root, writes))")],
                                 ["clear_child_attempt_present"]),
    # ---- combinations: a guard that survives alone, together with the guards that back it up ----
    "pair_position_and_guid_order": ([E_POSITION, E_GUID_ORDER], ["members_reordered"]),
    "triple_position_guid_order_and_digest": ([E_POSITION, E_GUID_ORDER, E_DIGEST], ["members_reordered"]),
    "pair_connection_id_and_thread_id": ([E_CONNECTION_ID, E_THREAD_ID], ["session_lease_id_mismatch"]),
    "pair_journal_flag_and_invalidate": ([E_JOURNAL_FLAG, E_INVALIDATE], JOURNAL_FAILURES),
    "triple_journal_flag_invalidate_and_caller": ([E_JOURNAL_FLAG, E_INVALIDATE, E_CALLER], JOURNAL_FAILURES),
    "quad_journal_flag_invalidate_caller_and_errno": ([E_JOURNAL_FLAG, E_INVALIDATE, E_CALLER, E_ERRNO],
                                                      JOURNAL_FAILURES),
    "all_journal_failure_guards": ([E_JOURNAL_FLAG, E_INVALIDATE, E_CALLER, E_ERRNO] + E_STATEMENT_INVALIDATE,
                                   JOURNAL_FAILURES),
    "pair_marker_operator_binding": (E_MARKER_OPERATOR, ["marker_operator_drift_before_commit"]),
    "pair_clear_operator_binding": (E_CLEAR_OPERATOR, ["clear_review_operator_mismatch"]),
}
# Backed up elsewhere, so expected to survive alone. Each has a combination above that removes its backups too:
# - position: the decoder also requires strictly increasing GUIDs, and SwapPositions also changes the order the
#   digest is recomputed over;
# - connection id: Healthy() compares the lease's id with the client's thread id on every call;
# - commit without journal: the connection invalidates the lease after any failed statement, and FailWrite does
#   again; ProtectedGrantWriter never calls CommitDurably after StageSelectedGrantJournal fails; and Healthy()
#   refuses while mysql_errno is set;
# - marker commit operator: the core's Current() rereads the operator after the INSERT and refuses first;
# - review operator: Execute, the commit and the core's Current() refuse whenever the session's operator differs;
# - zero bounds: MySQL's minimum for both lock_wait_timeout and innodb_lock_wait_timeout is 1, so Verify can never
#   match a zero bound (no combination: removing that comparison is session_row_wait_unattested).
# (connection_open_transaction_allowed is caught by the grant case only: on the marker path, SET TRANSACTION ISOLATION
# LEVEL inside an open transaction fails with 1568 and backs the guard up.)
EXPECTED_SURVIVORS = {"marker_position_unchecked", "connection_id_unchecked", "writer_commits_without_journal",
                      "clear_review_operator_unchecked", "marker_commit_operator_unchecked",
                      "session_zero_bounds_valid", "pair_position_and_guid_order", "pair_journal_flag_and_invalidate",
                      "triple_journal_flag_invalidate_and_caller", "quad_journal_flag_invalidate_caller_and_errno"}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--mutants", help="comma-separated mutant names (default: all)")
    args = p.parse_args()
    chosen = set(args.mutants.split(",")) if args.mutants else set(MUTANTS)
    if chosen - set(MUTANTS):
        sys.exit(f"unknown mutants: {sorted(chosen - set(MUTANTS))}")
    root = args.root.resolve()
    root.mkdir(mode=0o700)
    ok = True
    for name, (edits, cases) in MUTANTS.items():
        if name not in chosen:
            continue
        texts = {}
        for header, old, new in edits:
            text = texts.get(header, header.read_text())
            if text.count(old) != 1:
                sys.exit(f"mutant {name}: pattern not unique in {header.name}: {old[:60]!r}")
            texts[header] = text.replace(old, new)
        cmd = [sys.executable, str(HERE / "run_native_journal_acceptance.py"), "--root", str(root / name),
               "--approval", args.approval, "--only", ",".join(POSITIVES + cases)]
        for header, text in texts.items():
            path = root / f"{name}.{header.name}"
            path.write_text(text)
            cmd += ["--override", f"{header.name}={path}"]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=2400)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        built = "cases," in r.stdout
        caught = r.returncode != 0 and bool(fails) and built
        positive_broken = any(f.startswith(f"FAIL {case}:") for case in POSITIVES for f in fails)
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
