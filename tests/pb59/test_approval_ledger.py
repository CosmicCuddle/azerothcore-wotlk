"""Exercise the isolated C++ approval ledger against real disposable SQLite files."""

from contextlib import closing
import sqlite3
import subprocess


def initialize_approval_ledger(path, instance=61, version=3, primary_key=True, link_columns=True):
    key = "PRIMARY KEY" if primary_key else ""
    links = "" if not link_columns else """,
        marker_approval_id BLOB CHECK(marker_approval_id IS NULL OR length(marker_approval_id) = 32),
        marker_evidence BLOB,
        CHECK ((marker_approval_id IS NULL) = (marker_evidence IS NULL))
    """
    with closing(sqlite3.connect(path)) as db, db:
        db.execute("CREATE TABLE approval_ledger_identity (instance_id BLOB NOT NULL, format INTEGER NOT NULL)")
        db.execute("INSERT INTO approval_ledger_identity VALUES (?, ?)", (bytes([instance]) + bytes(31), version))
        db.execute(f"""CREATE TABLE approval_spend (
            approval_id BLOB NOT NULL {key} CHECK(length(approval_id) = 32),
            evidence BLOB NOT NULL{links}
        ) STRICT""")
        db.execute("""CREATE TABLE approval_resolution (
            approval_id BLOB NOT NULL PRIMARY KEY CHECK(length(approval_id) = 32),
            evidence BLOB NOT NULL,
            outcome INTEGER NOT NULL CHECK(outcome IN (1, 2))
        ) STRICT""")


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

    def status(path, approval, variant="exact"):
        result = subprocess.run(command("signed-read", path, approval, variant), check=True,
                                timeout=10, capture_output=True, text=True)
        return tuple(map(int, result.stdout.split()))

    def race(first, second):
        with subprocess.Popen(first, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as a, \
                subprocess.Popen(second, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as b:
            for contender in (a, b):
                contender.stdin.write("x")
                contender.stdin.flush()
            outcomes = [int(contender.communicate(timeout=10)[0]) for contender in (a, b)]
            check(a.returncode == 0 and b.returncode == 0, "both spend processes returned")
        return outcomes

    ledger = work / "independent-approval.sqlite"
    check(run("spend", ledger, 1) == unconfirmed, "a missing ledger cannot spend")
    check(run("read", ledger, 1) == unknown and not ledger.exists(), "missing ledger stays missing")
    initialize_approval_ledger(ledger)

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
    outcomes = race(first, second)
    check(outcomes.count(committed) == 1 and set(outcomes) <= {committed, spent, unconfirmed},
          "exactly one concurrent cross-purpose spend was acknowledged")
    states = [run("read", ledger, 6, variant) for variant in ("exact", "purpose")]
    check(sorted(states) == [exact, conflicting], "only the winning receipt survived")

    for name, options in (("wrong-instance", {"instance": 62}), ("wrong-format", {"version": 4294967299}),
                          ("old-format", {"version": 2, "link_columns": False}),
                          ("missing-links", {"link_columns": False}),
                          ("wrong-schema", {"primary_key": False})):
        path = work / f"{name}.sqlite"
        initialize_approval_ledger(path, **options)
        check(run("spend", path, 7) == unconfirmed, f"{name} did not authorize a spend")
        check(run("read", path, 7) == unknown, f"{name} did not admit an exact status read")
        check(run("disposition", path, 7) == 2, f"{name} did not admit startup")
    wrong_instance = work / "wrong-instance.sqlite"
    check(run("read", wrong_instance, 7) == unknown, "wrong instance cannot report absent")
    wal = work / "wal.sqlite"
    initialize_approval_ledger(wal)
    with closing(sqlite3.connect(wal)) as db:
        check(db.execute("PRAGMA journal_mode = WAL").fetchone() == ("wal",), "fixture enabled WAL")
    check(run("spend", wal, 7) == unconfirmed, "an unapproved journal mode cannot authorize a spend")

    drift = work / "schema-drift.sqlite"
    initialize_approval_ledger(drift)
    with closing(sqlite3.connect(drift)) as db, db:
        db.execute("""CREATE TRIGGER changed_receipt AFTER INSERT ON approval_spend
            BEGIN UPDATE approval_spend SET evidence = X'00' WHERE approval_id = NEW.approval_id; END""")
    check(run("spend", drift, 8) == unconfirmed, "a schema with triggers cannot acknowledge a spend")
    check(run("read", drift, 8) == unknown, "a schema with triggers cannot report a receipt")
    with closing(sqlite3.connect(drift)) as db:
        check(db.execute("SELECT COUNT(*) FROM approval_spend").fetchone() == (0,),
              "schema refusal did not insert a receipt")

    reconciliation = work / "disposition.sqlite"
    initialize_approval_ledger(reconciliation)
    all_reconciled, pending, disposition_unknown = 1, 0, 2
    still_held, success = 4, 5
    startup_held, startup_ready = 1, 2

    def seed_resolution(path, approval, outcome):
        with closing(sqlite3.connect(path)) as db, db:
            db.execute("INSERT INTO approval_resolution SELECT approval_id, evidence, ? FROM approval_spend "
                       "WHERE approval_id = ?", (outcome, bytes([approval]) + bytes(31)))

    check(run("disposition", reconciliation, 0) == all_reconciled, "empty ledger admits")
    check(run("disposition", reconciliation, 0, "lost-fence") == disposition_unknown, "lost startup fence refuses")
    check(run("spend", reconciliation, 1) == committed, "spend exists before status reconciliation")
    check(run("disposition", reconciliation, 0) == pending, "a pending spend blocks startup")
    check(run("admit", reconciliation, 0) == startup_held, "empty custody keys cannot hide a lost acknowledgement")
    seed_resolution(reconciliation, 1, 2)
    check(run("read", reconciliation, 1) == success, "restart reads the exact terminal disposition")
    check(run("spend", reconciliation, 1) == spent, "reconciliation never revives a spend")
    check(run("disposition", reconciliation, 0) == all_reconciled, "all exact terminal records permit startup check")
    check(run("admit", reconciliation, 0) == startup_ready, "reconciled ledger and empty custody keys admit")

    check(run("spend", reconciliation, 2, "timeline") == committed, "spend on an independently retained timeline")
    check(run("disposition", reconciliation, 0) == pending, "an older timeline cannot be filtered out at startup")
    seed_resolution(reconciliation, 2, 1)
    check(run("read", reconciliation, 2, "timeline") == still_held, "durable held is distinct from success")
    check(run("disposition", reconciliation, 0) == all_reconciled, "both dispositions are resolved")
    check(run("admit-held", reconciliation, 0) == startup_held, "a terminal held execution retains custody")
    with closing(sqlite3.connect(reconciliation)) as db, db:
        db.execute("UPDATE approval_resolution SET evidence = X'00' WHERE outcome = 2")
    check(run("read", reconciliation, 1) == unknown, "mismatched durable bytes invalidate exact status")
    check(run("disposition", reconciliation, 0) == pending, "mismatched disposition cannot admit startup")

    ordered = work / "ordered-clearance.sqlite"
    initialize_approval_ledger(ordered)
    check(run("ordered-no-prerequisite", ordered, 21) == refused, "restart clearance must use the ordering gate")
    check(run("ordered-spend", ordered, 21) == refused, "a missing marker receipt cannot authorize clearance")
    check(run("ordered-marker", ordered, 20) == committed, "marker spend survives a separate process")
    check(run("admit", ordered, 0) == startup_held, "pending marker keeps startup closed")
    check(run("ordered-spend", ordered, 21) == refused, "a pending marker cannot authorize clearance")
    seed_resolution(ordered, 20, 1)
    check(run("ordered-spend", ordered, 21) == refused, "a terminal held marker cannot authorize clearance")
    check(run("admit-held", ordered, 0) == startup_held, "marker settlement with held custody keeps startup closed")
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET outcome = 2, evidence = X'00'")
    check(run("ordered-spend", ordered, 21) == unconfirmed, "unknown marker disposition cannot authorize clearance")
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET evidence = (SELECT evidence FROM approval_spend)")
    check(run("ordered-spend", ordered, 21, "other-receipt") == refused, "a conflicting marker receipt refuses")
    check(run("ordered-spend", ordered, 21, "other-timeline") == refused, "a marker from another timeline refuses")
    check(run("ordered-read", ordered, 21) == absent, "all prerequisite failures leave clearance unspent")
    with closing(sqlite3.connect(ordered, isolation_level=None)) as db:
        db.execute("BEGIN")
        db.execute("SELECT evidence FROM approval_spend").fetchall()
        check(run("ordered-spend", ordered, 21) == unconfirmed, "uncertain clearance commit cannot be acknowledged")
        db.execute("ROLLBACK")
    check(run("ordered-read", ordered, 21) == absent, "blocked clearance commit leaves no partial spend")
    outcomes = race(command("ordered-wait", ordered, 21), command("ordered-wait", ordered, 22, "lease"))
    check(outcomes.count(committed) == 1 and set(outcomes) <= {committed, refused, unconfirmed},
          "distinct approvals in two processes cannot both spend for the same marker")
    winner, loser = (21, 22) if outcomes[0] == committed else (22, 21)
    winning_variant, losing_variant = ("exact", "lease") if winner == 21 else ("lease", "exact")
    check(run("ordered-read", ordered, winner, winning_variant) == exact, "the winning receipt survives restart")
    check(run("ordered-read", ordered, loser, losing_variant) == absent, "the competing approval stays unspent")
    check(run("ordered-spend", ordered, loser, losing_variant) == refused, "a pending sibling bars a fresh process")
    check(run("ordered-spend", ordered, winner, winning_variant) == spent, "restart cannot repeat the same spend")
    seed_resolution(ordered, winner, 1)
    check(run("ordered-read", ordered, winner, winning_variant) == still_held, "the original spend remains held")
    check(run("ordered-spend", ordered, winner, winning_variant) == spent, "held settlement cannot revive an approval")
    exited = subprocess.run(command("ordered-exit", ordered, 23), timeout=10)
    check(exited.returncode == 91, "clearance process stopped at the acknowledged spend boundary")
    check(run("ordered-read", ordered, 23) == exact, "reopening preserves the pending clearance after lost handoff")
    check(run("ordered-spend", ordered, 24) == refused, "the lost acknowledgment bars another clearance")
    check(run("admit", ordered, 0) == startup_held, "pending clearance keeps startup closed")
    seed_resolution(ordered, 23, 1)
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET evidence = X'00' WHERE approval_id = ?", (bytes([23]) + bytes(31),))
    check(run("ordered-read", ordered, 23) == unknown, "a mismatched held disposition remains unknown")
    check(run("ordered-spend", ordered, 24) == refused, "unknown sibling disposition bars clearance")
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET evidence = (SELECT evidence FROM approval_spend "
                   "WHERE approval_id = approval_resolution.approval_id) WHERE approval_id = ?",
                   (bytes([23]) + bytes(31),))
    check(run("ordered-spend", ordered, 24) == committed, "exact held dispositions allow a fresh clearance")
    seed_resolution(ordered, 24, 2)
    check(run("ordered-spend", ordered, 25) == refused, "a successful sibling blocks a new approval")
    check(run("ordered-read", ordered, 25) == absent, "successful sibling refusal leaves no spend")
    check(run("admit", ordered, 0) == startup_ready, "the held and successful receipts remain reconciled")
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET outcome = 2 WHERE approval_id = ?", (bytes([winner]) + bytes(31),))
    check(run("admit", ordered, 0) == startup_held, "startup refuses two successful sibling dispositions")
    with closing(sqlite3.connect(ordered)) as db, db:
        db.execute("UPDATE approval_resolution SET outcome = 1 WHERE approval_id = ?", (bytes([winner]) + bytes(31),))
    check(run("ordered-marker", ordered, 30, "different-root") == committed, "second root has an independent marker")
    seed_resolution(ordered, 30, 2)
    check(run("ordered-spend", ordered, 31, "different-root") == committed, "another root can spend independently")

    marker_id, clearance_id = (bytes([approval]) + bytes(31) for approval in (30, 24))
    for name, change, params in (
        ("missing-link", "UPDATE approval_spend SET marker_approval_id = NULL, marker_evidence = NULL "
                         "WHERE marker_approval_id IS NOT NULL", ()),
        ("different-marker-bytes", "UPDATE approval_spend SET marker_evidence = X'00' "
                                   "WHERE marker_approval_id IS NOT NULL", ()),
        ("wrong-root-link", "UPDATE approval_spend SET marker_approval_id = ?, "
                            "marker_evidence = (SELECT evidence FROM approval_spend WHERE approval_id = ?) "
                            "WHERE approval_id = ?", (marker_id, marker_id, clearance_id)),
    ):
        restored = work / f"ordered-{name}.sqlite"
        with closing(sqlite3.connect(ordered)) as source, closing(sqlite3.connect(restored)) as copy:
            source.backup(copy)
            with copy:
                copy.execute(change, params)
        check(run("ordered-spend", restored, 26) == unconfirmed, f"{name} restore cannot authorize clearance")
        check(run("ordered-read", restored, 24) == unknown, f"{name} restore cannot claim exact status")
        check(run("disposition", restored, 0) == disposition_unknown, f"{name} restore cannot admit startup")

    signed = work / "signed-status.sqlite"
    initialize_approval_ledger(signed)
    denied, held, matched = range(3)
    check(status(signed, 10) == (denied, 1, 0, 0), "valid signatures without a spend cannot query custody")
    check(run("signed-spend", signed, 10) == committed, "signed status spend is durable")
    check(status(signed, 10) == (held, 1, 2, 1), "exact signed spend reads one snapshot with two terminal checks")
    check(status(signed, 10, "reuse") == (held, 1, 2, 1), "a source instance accepts one status request")
    for variant in ("unauthorized", "bad-signature", "fence-at-evidence", "different-signed-time", "wrong-timeline"):
        check(status(signed, 10, variant) == (denied, 1, 0, 0), f"{variant} bars all native observations")
    check(status(signed, 10, "wrong-purpose") == (denied, 0, 0, 0), "wrong purpose fails before evidence lookup")
    check(status(signed, 10, "live-execution") == (denied, 1, 1, 0), "a live worker bars snapshot admission")
    check(status(signed, 10, "terminal-lost") == (denied, 1, 2, 1), "termination cannot be lost after snapshot")
    check(status(signed, 10, "fence-at-snapshot") == (denied, 1, 1, 1), "lost snapshot fence bars handoff")
    check(status(signed, 10, "fence-after-snapshot") == (denied, 1, 2, 1), "lost terminal fence bars handoff")
    check(status(signed, 10, "legacy-applied") == (matched, 1, 2, 1), "exact legacy applied status is recognized")
    check(run("disposition", signed, 10) == pending, "read-only status leaves the spend pending")
    seed_resolution(signed, 10, 2)
    check(status(signed, 10, "legacy-applied") == (matched, 1, 2, 1), "an exact settled spend stays inspectable")
    check(run("signed-spend", signed, 11, "restart") == committed, "signed restart receipt is durable")
    check(status(signed, 11, "restart") == (matched, 1, 2, 1), "signed restart status selects the restart evidence")
    check(run("disposition", signed, 11) == pending, "signed restart inspection also leaves the spend pending")
    with closing(sqlite3.connect(signed)) as db, db:
        db.execute("DROP TABLE approval_resolution")
        db.execute("CREATE TABLE approval_resolution (approval_id BLOB NOT NULL, evidence BLOB, outcome INTEGER)")
        db.execute("INSERT INTO approval_resolution VALUES (?, NULL, 2)", (bytes([10]) + bytes(31),))
    check(status(signed, 10) == (denied, 1, 0, 0), "a malformed disposition cannot masquerade as a pending receipt")
    check(not (work / "missing-signed.sqlite").exists() and
          status(work / "missing-signed.sqlite", 10) == (denied, 1, 0, 0) and
          not (work / "missing-signed.sqlite").exists(), "signed status cannot open or create a missing receipt store")
    print(f"durable approval ledger: {count} checks, 0 failures")
