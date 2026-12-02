#!/usr/bin/env python3
"""Negative controls for run_custody_db_acceptance.py: each mutant must make the DB run FAIL.

For each mutant, copies only the files the run needs into a new directory under --root, applies one exact
source or schema edit, and runs that copy's runner for the cases that must catch it, on its own new disposable
instance. A mutant that still passes is reported as a SURVIVOR and the script exits 1. Same approval rules.
"""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path

WRITER = "src/server/database/Database/Implementation/PB59CustodyWriter.h"
BOOT = "src/server/database/Database/Implementation/PB59CustodyBoot.h"
CLEARANCE = "src/server/database/Database/Implementation/PB59CustodyClearance.h"
SCHEMA = "data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in"
COPY = [WRITER, BOOT, CLEARANCE, SCHEMA, "tests/pb59/custody_db/mysql_marker_session.h",
        "tests/pb59/custody_db/custody_db_cases.cpp", "tests/pb59/custody_db/run_custody_db_acceptance.py"]

# (name, file, exact old text, new text, cases that must fail)
MUTANTS = [
    ("no_generation_fence", WRITER,
     "if (!_session.BeginAttested() || LockGeneration() != attempt.generation)\n            return unconfirmed;\n"
     "        std::array const scope",
     "if (!_session.BeginAttested() || !LockGeneration())\n            return unconfirmed;\n"
     "        std::array const scope",
     ["stale_writer_fenced"]),
    ("no_root_member_check", WRITER,
     "if (attempt != root && ReadInteger(Statement::LockRootMember",
     "if (false && ReadInteger(Statement::LockRootMember",
     ["recovery_new_item", "recovery_new_only"]),
    ("owner_insert_failure_ignored", WRITER,
     "            !ExecuteOne(Statement::InsertOwner, _scope.installation, _scope.realm, writes.ownerGuid,\n"
     "                attempt.generation, attempt.ordinal) ||\n",
     "            (static_cast<void>(ExecuteOne(Statement::InsertOwner, _scope.installation, _scope.realm,\n"
     "                writes.ownerGuid, attempt.generation, attempt.ordinal)), false) ||\n",
     ["duplicate_owner"]),
    ("no_prior_custody_lock", WRITER,
     "_scope.realm, _scope.installation, _scope.realm, _scope.installation, _scope.realm) != 0)",
     "_scope.realm, _scope.installation, _scope.realm, _scope.installation, _scope.realm) > 1)",
     ["allocation_blocked", "forward_persists", "crash_after_commit"]),
    ("no_unique_recovery_root", SCHEMA,
     "  UNIQUE KEY `uq_pb59_recovery_root` (`installation_id`, `realm_id`, `root_generation`, `root_ordinal`),\n",
     "  KEY `uq_pb59_recovery_root` (`installation_id`, `realm_id`, `root_generation`, `root_ordinal`),\n",
     ["recovery_exact"]),
    ("no_active_item_key", SCHEMA,
     "  PRIMARY KEY (`installation_id`, `realm_id`, `item_guid`),\n  KEY `ix_pb59_active_item_root`",
     "  KEY `pk_removed` (`installation_id`, `realm_id`, `item_guid`),\n  KEY `ix_pb59_active_item_root`",
     ["duplicate_item"]),
    ("boot_ignores_uncleared_roots", BOOT,
     "\"SELECT EXISTS (SELECT 1 FROM pb59_custody_active_owner) \"\n"
     "        \"OR EXISTS (SELECT 1 FROM pb59_custody_active_item) \"\n"
     "        \"OR EXISTS (SELECT 1 FROM pb59_custody_attempt WHERE kind = 1 AND cleared_at IS NULL) \"",
     "\"SELECT EXISTS (SELECT 1 FROM pb59_custody_active_owner WHERE 0) \"\n"
     "        \"OR EXISTS (SELECT 1 FROM pb59_custody_active_item WHERE 0) \"\n"
     "        \"OR EXISTS (SELECT 1 FROM pb59_custody_attempt WHERE 0) \"",
     ["crash_after_commit", "lost_acknowledgement"]),
    ("clearance_skips_inventory_verification", CLEARANCE,
     "LockHistory(request) &&\n            _session.VerifyWholeInventory(request) && RecordAndRelease",
     "LockHistory(request) &&\n            RecordAndRelease",
     ["clear_refusals"]),
    ("clearance_ignores_store_epoch", CLEARANCE,
     "if (Read(Statement::LockStore, _scope.installation, _scope.realm, Format, _scope.epoch) != root.generation ||",
     "if (false ||",
     ["clear_refusals"]),
    ("clearance_ignores_member_order", CLEARANCE,
     "if (ReadAttempt(memberQuery, attempt, position) != items[position])",
     "if (!ReadAttempt(memberQuery, attempt, position))",
     ["clear_refusals"]),
    ("clearance_ignores_recovery_child", CLEARANCE,
     "ReadAttempt(ClearanceStatement::CountChildren, root) != std::uint64_t(request.recovery.has_value()))",
     "!ReadAttempt(ClearanceStatement::CountChildren, root))",
     ["clear_refusals"]),
]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    source = Path(__file__).resolve().parents[3]
    root = args.root.resolve()
    if root.exists():
        sys.exit(f"refused: {root} exists")
    root.mkdir(mode=0o700)
    survivors = []
    for index, (name, target, old, new, cases) in enumerate(MUTANTS):
        tree = root / str(index) / "s"
        for rel in COPY:
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / rel, tree / rel)
        text = (tree / target).read_text()
        if text.count(old) != 1:
            sys.exit(f"mutant {name}: anchor not found exactly once in {target}")
        (tree / target).write_text(text.replace(old, new))
        cmd = [sys.executable, str(tree / "tests/pb59/custody_db/run_custody_db_acceptance.py"),
               "--root", str(root / str(index) / "r"), "--approval", args.approval]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        for case in cases:
            cmd += ["--case", case]
        r = subprocess.run(cmd, capture_output=True, text=True)
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL ")]
        caught = r.returncode == 1 and fails and not r.stdout.startswith("refused")
        print(f"{'CAUGHT ' if caught else 'SURVIVED'} {name}: {len(fails)} failing checks"
              + (f" e.g. {fails[0]}" if fails else f" rc={r.returncode} {r.stderr.strip()[-200:]}"))
        if not caught:
            survivors.append(name)
    print(f"{len(MUTANTS) - len(survivors)}/{len(MUTANTS)} mutants caught")
    sys.exit(1 if survivors else 0)


if __name__ == "__main__":
    main()
