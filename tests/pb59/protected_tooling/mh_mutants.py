#!/usr/bin/env python3
"""TEST-ONLY: scratch copies of the pinned #279 sketch, each with one constraint removed, run through run_mh_check.py.

The pinned sketch is never edited. A mutant counts as killed only when the run exits 1 with FAIL lines.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_mh_check import FIXTURE, PIN  # noqa: E402

FA_KEYS = "    UNIQUE KEY (reservation_id),\n"
SPEND = "    UNIQUE KEY (ledger_instance, approval_id),\n"
EVENT = "    UNIQUE KEY (server_uuid, connection_id, thread_id, transaction_event_id),\n"
SELF = "    CHECK (permit_id != reservation_id),\n"
CONSUMED = "    consumed BOOLEAN NOT NULL DEFAULT FALSE,\n"
RES_END = "    expires_at DATETIME(6) NOT NULL,\n" + SPEND + EVENT + "    CHECK (installation_id > 0"
EFF_PERMIT = "    UNIQUE KEY (permit_id)"
EFF_REVIEW = "    UNIQUE KEY (installation_id, realm_id, restore_epoch, review_digest)\n"
OPERATOR = "        AND OCTET_LENGTH(operator_id) BETWEEN 1 AND 128 AND consumed IN (0,1))"
ACK_KEY = "    reservation_id BINARY(32) PRIMARY KEY,\n    store_generation"

MUTANTS = {
    "no_authorization_reservation_unique": (CONSUMED + FA_KEYS, CONSUMED),
    "no_authorization_spend_unique": (FA_KEYS + SPEND, FA_KEYS),
    "no_authorization_event_unique": (SPEND + EVENT + SELF, SPEND + SELF),
    "no_permit_reservation_check": (SELF, ""),
    "no_reservation_spend_unique": (RES_END, RES_END.replace(SPEND, "")),
    "no_ack_primary_key": (ACK_KEY, ACK_KEY.replace("PRIMARY KEY", "NOT NULL")),
    "no_effect_permit_unique": (EFF_PERMIT + ",\n" + EFF_REVIEW, EFF_REVIEW),
    "no_effect_review_unique": (EFF_PERMIT + ",\n" + EFF_REVIEW, EFF_PERMIT + "\n"),
    "no_operator_length_check": (OPERATOR, "        AND consumed IN (0,1))"),
    "no_consumed_domain_check": (OPERATOR, OPERATOR.replace(" AND consumed IN (0,1))", ")")),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True)
    parser.add_argument("--approval", required=True)
    parser.add_argument("--allow-root-daemon", action="store_true")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--only")
    parser.add_argument("--check-patterns", action="store_true", help="only check that each pattern applies")
    args = parser.parse_args()
    original = subprocess.run(["git", "-C", args.repo, "show", f"{PIN}:{FIXTURE}/schema.design.sql.in"],
                              capture_output=True, text=True, check=True).stdout
    root = Path(args.root)
    if args.check_patterns:
        for name, (old, _new) in MUTANTS.items():
            print(f"{name} {original.count(old)}")
        return
    root.mkdir(parents=True)
    results = {}
    for name, (old, new) in MUTANTS.items():
        if args.only and name not in args.only.split(","):
            continue
        if original.count(old) != 1:
            print(f"{name}: pattern found {original.count(old)} times")
            results[name] = "invalid"
            continue
        copy = root / f"{name}.sql"
        copy.write_text(original.replace(old, new))
        r = subprocess.run([sys.executable, str(HERE / "run_mh_check.py"), "--root", str(root / name),
                            "--approval", args.approval, "--repo", args.repo, "--sketch-mutant", str(copy)]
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
