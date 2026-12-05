"""Exercise the isolated C++ approval ledger against real disposable SQLite files."""

from contextlib import closing
import sqlite3
import subprocess


def exercise_approval_ledger(binary, work):
    committed, spent, refused, unconfirmed = range(4)
    absent, exact, conflicting, unknown = range(4)
    count = 0

    def check(condition, message):
        nonlocal count
        count += 1
        if not condition:
            raise AssertionError(message)

    def command(action, path, approval, variant="exact"):
        return [str(binary), action, str(path), str(approval), variant]

    def run(action, path, approval, variant="exact"):
        result = subprocess.run(command(action, path, approval, variant), check=True,
                                timeout=10, capture_output=True, text=True)
        return int(result.stdout)

    def initialize(path, instance=61, version=1, primary_key=True):
        key = "PRIMARY KEY" if primary_key else ""
        with closing(sqlite3.connect(path)) as db, db:
            db.execute("CREATE TABLE approval_ledger_identity (instance_id BLOB NOT NULL, format INTEGER NOT NULL)")
            db.execute("INSERT INTO approval_ledger_identity VALUES (?, ?)", (bytes([instance]) + bytes(31), version))
            db.execute(f"""CREATE TABLE approval_spend (
                approval_id BLOB NOT NULL {key} CHECK(length(approval_id) = 32),
                evidence BLOB NOT NULL
            ) STRICT""")

    ledger = work / "independent-approval.sqlite"
    check(run("spend", ledger, 1) == unconfirmed, "a missing ledger cannot spend")
    check(run("read", ledger, 1) == unknown and not ledger.exists(), "missing ledger stays missing")
    initialize(ledger)

    check(run("read", ledger, 1) == absent, "fresh approval is absent")
    check(run("spend", ledger, 1) == committed, "first process commits the spend")
    check(run("read", ledger, 1) == exact, "separate process sees the exact durable receipt")
    check(run("spend", ledger, 1) == spent, "same receipt cannot be spent after reopening")
    for variant in ("purpose", "root", "lease", "timeline"):
        check(run("read", ledger, 1, variant) == conflicting, f"{variant} change conflicts on status")
        check(run("spend", ledger, 1, variant) == spent, f"{variant} change cannot bypass uniqueness")
    check(run("read", ledger, 1) == exact, "rejected attempts cannot overwrite the original receipt")
    check(run("spend", ledger, 0) == refused, "zero approval ID is rejected")
    check(run("spend", ledger, 2, "expired") == refused, "expired receipt is rejected")
    check(run("read", ledger, 2) == absent, "validation failures did not consume approval")

    custody = work / "disposable-custody.sqlite"
    with closing(sqlite3.connect(custody, isolation_level=None)) as db:
        db.execute("CREATE TABLE custody (held INTEGER NOT NULL)")
        db.execute("INSERT INTO custody VALUES (1)")
        db.execute("BEGIN IMMEDIATE")
        db.execute("UPDATE custody SET held = 0")
        check(run("spend", ledger, 3) == committed, "separate authority commits while custody is open")
        db.execute("ROLLBACK")
        check(db.execute("SELECT held FROM custody").fetchone() == (1,), "custody rollback preserves held key")
        check(run("read", ledger, 3) == exact, "custody rollback cannot undo the spend")

    exited = subprocess.run(command("exit-after-spend", ledger, 4), timeout=10)
    check(exited.returncode == 91, "process exits immediately after committed spend, before returning a receipt")
    check(run("read", ledger, 4) == exact, "a receipt remains pending after child disappears before handoff")
    check(run("spend", ledger, 4) == spent, "a lost handoff cannot issue a second spend")

    with closing(sqlite3.connect(ledger, isolation_level=None)) as db:
        db.execute("BEGIN IMMEDIATE")
        check(run("spend", ledger, 5) == unconfirmed, "busy authority fails closed")
        db.execute("ROLLBACK")
        check(run("read", ledger, 5) == absent, "busy attempt did not create a receipt")

        db.execute("BEGIN")
        db.execute("SELECT approval_id FROM approval_spend").fetchall()
        check(run("spend", ledger, 5) == unconfirmed, "blocked authority COMMIT never acknowledges a spend")
        db.execute("ROLLBACK")
        check(run("read", ledger, 5) == absent, "failed COMMIT closed the uncommitted transaction")

    first = command("wait-spend", ledger, 6)
    second = command("wait-spend", ledger, 6, "purpose")
    with subprocess.Popen(first, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as a, \
            subprocess.Popen(second, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as b:
        for contender in (a, b):
            contender.stdin.write("x")
            contender.stdin.flush()
        outcomes = [int(contender.communicate(timeout=10)[0]) for contender in (a, b)]
        check(a.returncode == 0 and b.returncode == 0, "both spend processes returned")
    check(outcomes.count(committed) == 1 and set(outcomes) <= {committed, spent, unconfirmed},
          "exactly one concurrent cross-purpose spend was acknowledged")
    states = [run("read", ledger, 6, variant) for variant in ("exact", "purpose")]
    check(sorted(states) == [exact, conflicting], "only the winning receipt survived")

    for name, options in (("wrong-instance", {"instance": 62}), ("wrong-format", {"version": 4294967297}),
                          ("wrong-schema", {"primary_key": False})):
        path = work / f"{name}.sqlite"
        initialize(path, **options)
        check(run("spend", path, 7) == unconfirmed, f"{name} did not authorize a spend")
    wrong_instance = work / "wrong-instance.sqlite"
    check(run("read", wrong_instance, 7) == unknown, "wrong instance cannot report absent")
    wal = work / "wal.sqlite"
    initialize(wal)
    with closing(sqlite3.connect(wal)) as db:
        check(db.execute("PRAGMA journal_mode = WAL").fetchone() == ("wal",), "fixture enabled WAL")
    check(run("spend", wal, 7) == unconfirmed, "an unapproved journal mode cannot authorize a spend")

    drift = work / "schema-drift.sqlite"
    initialize(drift)
    with closing(sqlite3.connect(drift)) as db, db:
        db.execute("""CREATE TRIGGER changed_receipt AFTER INSERT ON approval_spend
            BEGIN UPDATE approval_spend SET evidence = X'00' WHERE approval_id = NEW.approval_id; END""")
    check(run("spend", drift, 8) == unconfirmed, "a schema with triggers cannot acknowledge a spend")
    check(run("read", drift, 8) == absent, "schema refusal did not insert a receipt")
    print(f"durable approval ledger: {count} checks, 0 failures")
