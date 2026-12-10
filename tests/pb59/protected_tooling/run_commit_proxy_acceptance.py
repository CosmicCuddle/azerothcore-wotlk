#!/usr/bin/env python3
"""TEST-ONLY: acceptance of the protocol-aware COMMIT relay (matrix group H, CS01 #80 7590080485).

Two parts:
- HARNESS parser checks, no server: statement classification, query-attribute parsing, packet framing, statement
  lifecycle bookkeeping, and the pre-hardening matcher's misses on the same inputs;
- REAL_MYSQL relay checks on a fresh disposable mysqld 8.0.46: for each COMMIT form the relay is armed in "applied"
  (the server commits, the client never sees the OK) and "not_applied" (the COMMIT never reaches the server) mode,
  and the outcome is read back independently by the root oracle on the server's own socket, never through the relay.
  Clients are both a raw-protocol client (exact packets) and the stock libmysqlclient (commit_client.cpp).

Every armed case also checks the relay's own outcome: exactly one fault of the expected kind, a server OK in applied
mode, and no ambiguous, unsupported or opaque traffic. Cases built to be uncertain (executable comments, malformed
packets, TLS, compression) must make that outcome fail; that is how a missed fault is kept from passing.

The report sets release_acceptance false. MySQL 8.4 is not run here.
"""
import argparse
import hashlib
import json
import os
import secrets
import subprocess
import sys
import time
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
if "--proxy-dir" in sys.argv:  # mutant runs only: a directory holding an edited commit_proxy.py
    sys.path.insert(0, sys.argv[sys.argv.index("--proxy-dir") + 1])
import commit_proxy as cp  # noqa: E402
import raw_mysql as rm  # noqa: E402
from disposable_mysql import Server, die, preflight  # noqa: E402

DB, LOGIN, LOGIN2 = "pb59_commit", "pb59_commit_login", "pb59_commit_login2"
LOST = {2013, 2006}


class Run:
    def __init__(self, server, root):
        self.server, self.root, self.checks, self.cases, self.n = server, root, [], [], 0
        self.passwords = {}
        self.client_bin = None

    def check(self, case, name, ok, detail=""):
        self.checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:600]})
        return bool(ok)

    def proxy(self, mode=None, kinds=cp.COMMIT_KINDS, skip=0):
        self.n += 1
        return cp.Proxy(self.root / f"relay-{self.n}.sock", self.server.sock, mode, kinds, skip)

    def raw(self, proxy, user=LOGIN, attributes=True):
        return rm.Raw(proxy.path, user, self.passwords[user], attributes=attributes)

    def tags(self):
        out = self.server.must(f"SELECT GROUP_CONCAT(tag ORDER BY tag) FROM {DB}.t")
        return set() if out in ("", "NULL") else set(out.split(","))

    def settle(self, user=LOGIN):
        """Wait until the server has no session left for the worker, so a rollback on disconnect has finished."""
        for _ in range(200):
            if self.server.must(f"SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER = '{user}'") == "0":
                return True
            time.sleep(0.05)
        return False

    def readback(self, case, present=(), absent=(), user=LOGIN):
        self.check(case, "REAL_MYSQL_worker_sessions_gone", self.settle(user))
        tags = self.tags()
        for t in present:
            self.check(case, f"REAL_MYSQL_readback_{t}_committed", t in tags, sorted(tags))
        for t in absent:
            self.check(case, f"REAL_MYSQL_readback_{t}_absent", t not in tags, sorted(tags))

    def record(self, case, proxy, extra=None):
        self.cases.append({"case": case, "mode": proxy.mode, "events": [{k: v for k, v in e.items() if k != "t"}
                                                                         for e in proxy.events],
                           "fired": proxy.fired, **(extra or {})})
        proxy.close()


def lost(fn, *args, **kw):
    """Runs a client step that must end with the connection lost. Returns (lost, result)."""
    try:
        return False, fn(*args, **kw)
    except rm.Lost as e:
        return True, str(e)


# ---- HARNESS parser checks ---------------------------------------------------------------------------------------
CLASSIFY = [
    ("COMMIT", "commit"), ("commit", "commit"), ("  Commit ;", "commit"), ("COMMIT WORK", "commit"),
    ("/* c */ COMMIT -- trailing\n", "commit"), ("#lead\nCOMMIT", "commit"), ("COMMIT AND NO CHAIN", "commit"),
    ("COMMIT NO RELEASE", "commit"), ("COMMIT WORK AND NO CHAIN NO RELEASE", "commit"),
    ("COMMIT AND CHAIN", "commit_chain"), ("commit work and chain;", "commit_chain"),
    ("COMMIT RELEASE", "commit_release"),
    ("ROLLBACK", "not_commit"), ("ROLLBACK /* commit */", "not_commit"), ("SELECT 'commit'", "not_commit"),
    ("SELECT 1 -- commit", "not_commit"), ("/* commit */ SELECT 1", "not_commit"), ("#commit", "not_commit"),
    ("COMMITTED", "not_commit"), ("SELECT 'a;COMMIT'", "not_commit"),
    ("INSERT INTO t VALUES ('COMMIT')", "not_commit"),
    ("SELECT `commit` FROM t", "not_commit"), ("SET @commit = 1", "implicit_commit"),
    ("START TRANSACTION", "implicit_commit"), ("XA COMMIT 'x'", "unsupported"), ("EXECUTE s", "unsupported"),
    ("PREPARE s FROM 'COMMIT'", "unsupported"), ("/*!80000 COMMIT */", "ambiguous"), ("/*+ x */ COMMIT", "ambiguous"),
    ("COMMIT; SELECT 1", "ambiguous"), ("SELECT 1; COMMIT", "ambiguous"), ("/* open COMMIT", "ambiguous"),
    ("COMMIT AND", "ambiguous"), ("COMMIT CHAIN", "ambiguous"), ("COMMIT AND CHAIN RELEASE", "ambiguous"),
    ("COMMIT 1", "ambiguous"), ("SELECT 'open", "ambiguous"),
]


def parser_checks(run):
    c = "parser_classify"
    for text, want in CLASSIFY:
        got = cp.classify_sql(text.encode())[0]
        run.check(c, f"HARNESS_{want}_{text!r}", got == want, got)
    run.check(c, "HARNESS_non_utf8_ambiguous", cp.classify_sql(b"COMMIT \xff")[0] == "ambiguous")

    c = "parser_attributes"
    cases = [
        ("no attributes", rm.query_payload("COMMIT", (), True), b"COMMIT"),
        ("string attribute named commit", rm.query_payload("SELECT 1", [("commit", "COMMIT")], True), b"SELECT 1"),
        ("int and null attributes", rm.query_payload("COMMIT", [("a", 7), ("b", None), ("c", "x")], True), b"COMMIT"),
        ("nine attributes", rm.query_payload("COMMIT", [(f"n{k}", str(k)) for k in range(9)], True), b"COMMIT"),
    ]
    for name, payload, text in cases:
        try:
            got = cp.query_text(payload, True)[0]
        except cp.Malformed as e:
            got = f"malformed {e}"
        run.check(c, f"HARNESS_parse_{name.replace(' ', '_')}", got == text, got)
    run.check(c, "HARNESS_parse_without_negotiation", cp.query_text(b"\x03COMMIT", False)[0] == b"COMMIT")
    good = rm.query_payload("COMMIT", [("name", "value")], True)
    malformed = {
        "truncated_value": good[:-len("COMMIT") - 3],
        "set_count_2": b"\x03\x01\x02" + good[3:],
        "bind_flag_0": good[:4] + b"\x00" + good[5:],
        "unknown_type": good[:5] + b"\x63" + good[6:],
        "bad_lenenc": b"\x03\xff",
        "empty": b"\x03",
    }
    for name, payload in malformed.items():
        try:
            cp.query_text(payload, True)
            ok = False
        except cp.Malformed:
            ok = True
        run.check(c, f"HARNESS_malformed_{name}", ok)

    c = "parser_framing"
    stream = b"".join(len(p).to_bytes(3, "little") + bytes([k]) + p for k, p in
                      enumerate([b"\x03COMMIT", b"\x16COMMIT", b"", b"\x17\x01\x00\x00\x00\x00\x01\x00\x00\x00"]))
    whole = [(s, p) for s, p, _ in cp.Framer().feed(stream)]
    f, bytewise = cp.Framer(), []
    for b in stream:
        bytewise += [(s, p) for s, p, _ in f.feed(bytes([b]))]
    run.check(c, "HARNESS_byte_at_a_time_matches_whole", whole == bytewise and len(whole) == 4, bytewise)

    c = "parser_statement_lifecycle"
    conn, other = cp.Conn(1), cp.Conn(2)
    for k in (conn, other):
        k.phase, k.caps = "command", rm.QUERY_ATTRIBUTES
    conn.classify_command(0, b"\x16COMMIT")
    conn.server_packet(1, b"\x00" + (1).to_bytes(4, "little") + bytes(7))
    run.check(c, "HARNESS_prepared_commit_tracked", conn.classify_command(0, b"\x17\x01\x00\x00\x00")[0] == "commit")
    other.classify_command(0, b"\x16SELECT 1")
    other.server_packet(1, b"\x00" + (1).to_bytes(4, "little") + bytes(7))
    run.check(c, "HARNESS_same_id_other_connection_not_commit",
              other.classify_command(0, b"\x17\x01\x00\x00\x00")[0] == "not_commit")
    conn.classify_command(0, b"\x1a\x01\x00\x00\x00")
    conn.server_packet(1, b"\x00\x00\x00")
    run.check(c, "HARNESS_stmt_reset_keeps", conn.classify_command(0, b"\x17\x01\x00\x00\x00")[0] == "commit")
    conn.classify_command(0, b"\x19\x01\x00\x00\x00")
    run.check(c, "HARNESS_stmt_close_drops",
              conn.classify_command(0, b"\x17\x01\x00\x00\x00")[0] == "execute_unknown")
    conn.classify_command(0, b"\x16COMMIT AND CHAIN")
    conn.server_packet(1, b"\x00" + (2).to_bytes(4, "little") + bytes(7))
    conn.classify_command(0, b"\x1f")
    run.check(c, "HARNESS_reset_connection_drops",
              conn.classify_command(0, b"\x17\x02\x00\x00\x00")[0] == "execute_unknown")
    failed = cp.Conn(3)
    failed.phase = "command"
    failed.classify_command(0, b"\x16COMMIT")
    failed.server_packet(1, b"\xff\x28\x04#42000bad")
    run.check(c, "HARNESS_failed_prepare_not_tracked",
              failed.classify_command(0, b"\x17\x01\x00\x00\x00")[0] == "execute_unknown")
    run.check(c, "HARNESS_unknown_command_ambiguous", _unknown_command())

    c = "legacy_matcher_comparison"
    legacy = {
        "plain COMMIT with empty attribute block": (rm.query_payload("commit", (), True), True),
        "COMMIT with one attribute": (rm.query_payload("COMMIT", [("pb59_trace", "x")], True), False),
        "COMMIT AND CHAIN": (rm.query_payload("COMMIT AND CHAIN", (), True), False),
        "prepared COMMIT executed by id": (b"\x17\x01\x00\x00\x00\x00\x01\x00\x00\x00", False),
        "comment '#commit' (not a COMMIT)": (b"\x03#commit", True),
    }
    for name, (payload, legacy_hit) in legacy.items():
        run.check(c, f"HARNESS_legacy_{'hits' if legacy_hit else 'misses'}_{name.replace(' ', '_')}",
                  cp.legacy_matcher(payload) == legacy_hit)


def _unknown_command():
    k = cp.Conn(4)
    k.phase = "command"
    return k.classify_command(0, b"\x63")[0] == "ambiguous"


# ---- REAL_MYSQL relay cases ----------------------------------------------------------------------------------------
def raw_commit_case(run, case, mode, form, tag, expect_kind, attributes=True, attrs=()):
    p = run.proxy(mode)
    r = run.raw(p, attributes=attributes)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('{tag}')")
    if form == "prepared":
        sid, err = r.prepare("COMMIT")
        run.check(case, "REAL_MYSQL_prepare_commit_ok", sid is not None, err)
        was_lost, res = lost(r.execute, sid)
    else:
        was_lost, res = lost(r.query, form, attrs)
    run.check(case, "REAL_MYSQL_client_lost_connection_no_ack", was_lost, res)
    ok, why = p.outcome(expect_kind)
    run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
    if mode == "applied":
        run.readback(case, present=[tag])
    else:
        run.readback(case, absent=[tag])
    run.record(case, p)


def chain_cases(run):
    for mode in ("applied", "not_applied"):
        raw_commit_case(run, f"raw_chain_first_{mode}", mode, "COMMIT AND CHAIN", f"ch1_{mode}", "commit_chain")
    # The chained transaction is a new one: its COMMIT is faulted, the first one already committed.
    for mode in ("applied", "not_applied"):
        case = f"raw_chain_boundary_{mode}"
        p = run.proxy(mode, skip=1)
        r = run.raw(p)
        thread = r.query("SELECT PS_CURRENT_THREAD_ID()")[1][0][0]
        r.query("START TRANSACTION")
        r.query(f"INSERT INTO {DB}.t (tag) VALUES ('cb_a_{mode}')")
        res = r.query("COMMIT AND CHAIN")
        run.check(case, "REAL_MYSQL_chain_commit_acknowledged", res == ("ok", None), res)
        run.check(case, "REAL_MYSQL_first_row_visible_to_oracle", f"cb_a_{mode}" in run.tags())
        state = run.server.must("SELECT GROUP_CONCAT(STATE) FROM performance_schema.events_transactions_current "
                                f"WHERE THREAD_ID = {thread}")
        run.check(case, "REAL_MYSQL_chain_opened_new_active_transaction", state == "ACTIVE", state)
        r.query(f"INSERT INTO {DB}.t (tag) VALUES ('cb_b_{mode}')")
        was_lost, res = lost(r.query, "COMMIT")
        run.check(case, "REAL_MYSQL_client_lost_connection_no_ack", was_lost, res)
        ok, why = p.outcome("commit")
        run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
        run.check(case, "RELAY_chain_commit_passed_first", any(e["kind"] == "commit_passed" for e in p.events))
        if mode == "applied":
            run.readback(case, present=[f"cb_a_{mode}", f"cb_b_{mode}"])
        else:
            run.readback(case, present=[f"cb_a_{mode}"], absent=[f"cb_b_{mode}"])
        run.record(case, p)


def lifecycle_cases(run):
    def armed_tail(case, r, p, tag):
        r.query("ROLLBACK")
        r.query("START TRANSACTION")
        r.query(f"INSERT INTO {DB}.t (tag) VALUES ('{tag}')")
        was_lost, _ = lost(r.query, "COMMIT")
        run.check(case, "REAL_MYSQL_relay_still_armed_then_faults_text_commit", was_lost)
        ok, why = p.outcome("commit")
        run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
        run.check(case, "RELAY_fault_was_the_text_commit", p.fired and "COM_QUERY" in p.fired[0]["detail"],
                  p.fired)
        run.readback(case, absent=[tag])

    # COM_STMT_RESET keeps the statement: executing it is still a COMMIT.
    case = "raw_prepared_reset_keeps"
    p = run.proxy("not_applied")
    r = run.raw(p)
    sid, _ = r.prepare("COMMIT")
    run.check(case, "REAL_MYSQL_stmt_reset_ok", r.reset_statement(sid) == ("ok", None))
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('reset_keeps')")
    was_lost, _ = lost(r.execute, sid)
    run.check(case, "REAL_MYSQL_client_lost_connection_no_ack", was_lost)
    ok, why = p.outcome("commit")
    run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
    run.readback(case, absent=["reset_keeps"])
    run.record(case, p)

    # COM_STMT_CLOSE, COM_RESET_CONNECTION and COM_CHANGE_USER drop it: a stale ID is not a COMMIT.
    for how in ("close", "reset_connection", "change_user"):
        case = f"raw_prepared_{how}_drops"
        p = run.proxy("not_applied")
        r = run.raw(p)
        sid, _ = r.prepare("COMMIT")
        if how == "close":
            r.close_statement(sid)
        elif how == "reset_connection":
            run.check(case, "REAL_MYSQL_reset_connection_ok", r.reset_connection() == ("ok", None))
        else:
            r.change_user(LOGIN, run.passwords[LOGIN])
        r.query("START TRANSACTION")
        r.query(f"INSERT INTO {DB}.t (tag) VALUES ('stale_{how}')")
        res = r.execute(sid)
        run.check(case, "REAL_MYSQL_server_refuses_stale_id", res == ("error", 1243), res)
        run.check(case, "RELAY_stale_id_not_faulted", not p.fired and
                  any(e["kind"] == "execute_unknown" for e in p.events), p.events[-3:])
        armed_tail(case, r, p, f"stale_tail_{how}")
        run.check(case, "REAL_MYSQL_stale_row_rolled_back", f"stale_{how}" not in run.tags())
        run.record(case, p)

    # Statement IDs are per connection: the same number on another connection is another statement.
    case = "raw_prepared_id_reuse_across_connections"
    p = run.proxy("applied")
    r1, r2 = run.raw(p), run.raw(p)
    sid1, _ = r1.prepare("COMMIT")
    sid2, _ = r2.prepare("SELECT 1")
    run.check(case, "REAL_MYSQL_same_statement_id_on_both_connections", sid1 == sid2, (sid1, sid2))
    r2.query("START TRANSACTION")
    r2.query(f"INSERT INTO {DB}.t (tag) VALUES ('reuse')")
    res = r2.execute(sid2)
    run.check(case, "REAL_MYSQL_select_by_reused_id_answers", res[0] == "rows", res)
    run.check(case, "RELAY_not_faulted_on_other_connections_id", not p.fired, p.fired)
    was_lost, _ = lost(r2.query, "COMMIT")
    run.check(case, "REAL_MYSQL_client_lost_connection_no_ack", was_lost)
    ok, why = p.outcome("commit")
    run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
    r1.close()
    run.readback(case, present=["reuse"])
    run.record(case, p)


def negative_cases(run):
    # Armed relay: none of these is a COMMIT. The final real COMMIT proves the relay was armed all along.
    case = "raw_not_commit_controls"
    p = run.proxy("applied")
    r = run.raw(p)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('neg_rolled_back')")
    controls = [("SELECT 'commit'", ()), ("SELECT 1 -- commit", ()), ("/* commit */ SELECT 1", ()),
                ("SELECT 1", [("commit", "COMMIT")]), ("SELECT `commit` FROM (SELECT 1 AS `commit`) d", ()),
                ("#commit", ()), ("SET @commit = 1", ()), ("COMMITTED", ())]
    for sql, attrs in controls:
        res = r.query(sql, attrs)
        run.check(case, f"REAL_MYSQL_control_{sql[:24]!r}_answered", res[0] in ("ok", "rows", "error"), res)
    run.check(case, "RELAY_no_fault_on_controls", not p.fired, p.fired)
    res = r.query("ROLLBACK /* commit */")
    run.check(case, "REAL_MYSQL_rollback_with_commit_comment_ok", res == ("ok", None), res)
    run.check(case, "RELAY_no_fault_on_rollback", not p.fired)
    run.check(case, "REAL_MYSQL_rolled_back_row_absent", "neg_rolled_back" not in run.tags())
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('neg_final')")
    was_lost, _ = lost(r.query, "COMMIT")
    run.check(case, "REAL_MYSQL_client_lost_connection_no_ack", was_lost)
    ok, why = p.outcome("commit")
    run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
    run.readback(case, present=["neg_final"], absent=["neg_rolled_back"])
    run.record(case, p)

    # An executable comment that the server runs as COMMIT: the relay cannot be sure, does not fault, and its
    # outcome fails. The server did commit; a harness reading only "no fault, row present" would be fooled.
    case = "raw_executable_comment_commit"
    p = run.proxy("not_applied")
    r = run.raw(p)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('exec_comment')")
    res = r.query("/*!80000 COMMIT */")
    run.check(case, "REAL_MYSQL_server_ran_it_as_commit", res == ("ok", None), res)
    ok, why = p.outcome("commit")
    run.check(case, "NO_FALLBACK_outcome_fails_on_ambiguous", not ok and "ambiguous" in why, why)
    r.close()
    run.readback(case, present=["exec_comment"])
    run.record(case, p)

    # Several statements in one COM_QUERY (multi-statements not negotiated: the server refuses it).
    case = "raw_multi_statement"
    p = run.proxy("not_applied")
    r = run.raw(p)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('multi')")
    res = r.query("COMMIT; SELECT 1")
    run.check(case, "REAL_MYSQL_server_refuses_multi_statement", res[0] == "error", res)
    ok, why = p.outcome("commit")
    run.check(case, "NO_FALLBACK_outcome_fails_on_ambiguous", not ok and "ambiguous" in why, why)
    r.close()
    run.readback(case, absent=["multi"])
    run.record(case, p)

    # A malformed query-attribute block.
    case = "raw_malformed_attributes"
    p = run.proxy("not_applied")
    r = run.raw(p)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('malformed')")
    bad = rm.query_payload("COMMIT", [("name", "value")], True)
    bad = bad[:5] + b"\x63" + bad[6:]
    was_lost, res = lost(r.raw_command, bad)
    # Characterization: whatever the server does with the block, the relay must not fault it or call it clean.
    applied = not was_lost and res == ("ok", None)
    run.check(case, "REAL_MYSQL_server_answer_recorded", True, f"lost={was_lost} reply={res}")
    run.check(case, "RELAY_no_fault_on_malformed", not p.fired, p.fired)
    ok, why = p.outcome("commit")
    run.check(case, "NO_FALLBACK_outcome_fails_on_ambiguous", not ok and "ambiguous" in why, why)
    try:
        r.close()
    except OSError:
        pass
    run.readback(case, present=["malformed"] if applied else [], absent=[] if applied else ["malformed"])
    run.record(case, p, {"server_reply": str(res), "server_committed": applied})


def opaque_cases(run):
    # TLS: the raw client asks for TLS (SSLRequest) and finishes the handshake inside it. The stock mysql client does
    # not use TLS on a Unix socket even with --ssl-mode=REQUIRED, so it cannot produce this case.
    case = "raw_opaque_tls"
    p = run.proxy("not_applied")
    r = rm.Raw(p.path, LOGIN, run.passwords[LOGIN], tls=True)
    cipher = r.query("SELECT VARIABLE_VALUE FROM performance_schema.session_status WHERE VARIABLE_NAME = "
                     "'Ssl_cipher'")
    run.check(case, "REAL_MYSQL_session_used_tls", cipher[0] == "rows" and cipher[1] and cipher[1][0][0], cipher)
    r.query("START TRANSACTION")
    r.query(f"INSERT INTO {DB}.t (tag) VALUES ('opaque_tls')")
    res = r.query("COMMIT")
    run.check(case, "REAL_MYSQL_commit_acknowledged_through_relay", res == ("ok", None), res)
    r.close()
    ok, why = p.outcome("commit")
    run.check(case, "NO_FALLBACK_outcome_fails_on_opaque", not ok and "opaque" in why, why)
    run.check(case, "RELAY_never_faulted_opaque_traffic", not p.fired, p.fired)
    run.readback(case, present=["opaque_tls"])
    run.record(case, p, {"cipher": str(cipher)})

    case = "cli_opaque_compression"
    p = run.proxy("not_applied")
    env = dict(os.environ, MYSQL_PWD=run.passwords[LOGIN])
    r = subprocess.run(["mysql", "--no-defaults", f"--socket={p.path}", f"--user={LOGIN}", "--batch",
                        "--skip-column-names", "--compression-algorithms=zlib", "-e",
                        "SELECT VARIABLE_VALUE FROM performance_schema.session_status WHERE VARIABLE_NAME = "
                        f"'Compression'; START TRANSACTION; INSERT INTO {DB}.t (tag) VALUES ('opaque_compression'); "
                        "COMMIT"], capture_output=True, text=True, env=env, timeout=60)
    run.check(case, "REAL_MYSQL_client_session_ran", r.returncode == 0, r.stdout + r.stderr)
    run.check(case, "REAL_MYSQL_session_used_compression", r.stdout.strip() == "ON", r.stdout.strip())
    ok, why = p.outcome("commit")
    run.check(case, "NO_FALLBACK_outcome_fails_on_opaque", not ok and "opaque" in why, why)
    run.check(case, "RELAY_never_faulted_opaque_traffic", not p.fired, p.fired)
    run.readback(case, present=["opaque_compression"])
    run.record(case, p, {"client": r.stdout.strip()})


def libmysqlclient_cases(run):
    for scenario, kind in (("plain", "commit"), ("attributes", "commit"), ("prepared", "commit")):
        for mode in ("applied", "not_applied"):
            case = f"libmysqlclient_{scenario}_{mode}"
            tag = f"lib_{scenario}_{mode}"
            p = run.proxy(mode)
            out = client(run, p, scenario, tag)
            last = out.splitlines()[-1] if out else ""
            run.check(case, "REAL_MYSQL_client_commit_lost", last.startswith("commit error") and
                      int(last.split()[-1]) in LOST, out)
            ok, why = p.outcome(kind)
            run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
            if scenario == "attributes":
                run.check(case, "RELAY_saw_attribute_names", any("attributes=['pb59_trace', 'commit']" in
                                                                 e["detail"] for e in p.events), p.events)
            run.readback(case, present=[tag] if mode == "applied" else [], absent=[] if mode == "applied" else [tag])
            run.record(case, p, {"client": out})
    for mode in ("applied", "not_applied"):
        case = f"libmysqlclient_chain_first_{mode}"
        p = run.proxy(mode)
        out = client(run, p, "chain", f"lch1_{mode}", f"lch2_{mode}")
        run.check(case, "REAL_MYSQL_client_chain_commit_lost", "commit_chain error" in out, out)
        ok, why = p.outcome("commit_chain")
        run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
        run.readback(case, present=[f"lch1_{mode}"] if mode == "applied" else [],
                     absent=([] if mode == "applied" else [f"lch1_{mode}"]) + [f"lch2_{mode}"])
        run.record(case, p, {"client": out})
        case = f"libmysqlclient_chain_second_{mode}"
        p = run.proxy(mode, skip=1)
        out = client(run, p, "chain", f"lcb1_{mode}", f"lcb2_{mode}")
        run.check(case, "REAL_MYSQL_client_chain_ok_then_commit_lost", "commit_chain ok" in out and
                  out.splitlines()[-1].startswith("commit error"), out)
        ok, why = p.outcome("commit")
        run.check(case, "RELAY_outcome_exactly_one_fault", ok, why)
        run.readback(case, present=[f"lcb1_{mode}"] + ([f"lcb2_{mode}"] if mode == "applied" else []),
                     absent=[] if mode == "applied" else [f"lcb2_{mode}"])
        run.record(case, p, {"client": out})


def client(run, proxy, scenario, a, b=""):
    env = dict(os.environ, PB59_COMMIT_PASSWORD=run.passwords[LOGIN])
    r = subprocess.run([str(run.client_bin), proxy.path, LOGIN, scenario, a] + ([b] if b else []),
                       capture_output=True, text=True, env=env, timeout=120)
    return r.stdout.strip()


def unarmed_case(run):
    # Baseline: an unarmed relay passes every form through and the server commits all of them.
    case = "unarmed_relay_passes_everything"
    p = run.proxy(None)
    r = run.raw(p)
    sid, _ = r.prepare("COMMIT")
    for k, form in enumerate(["COMMIT", "COMMIT AND CHAIN", "prepared"]):
        r.query("START TRANSACTION")
        r.query(f"INSERT INTO {DB}.t (tag) VALUES ('unarmed_{k}')")
        res = r.execute(sid) if form == "prepared" else r.query(form, [("pb59_trace", "x")])
        run.check(case, f"REAL_MYSQL_{form.replace(' ', '_')}_acknowledged", res == ("ok", None), res)
    r.query("COMMIT")
    r.close()
    ok, why = p.outcome("commit")
    run.check(case, "RELAY_outcome_reports_no_fault", not ok and "0 faults" in why, why)
    run.readback(case, present=["unarmed_0", "unarmed_1", "unarmed_2"])
    run.record(case, p)


def guarded(run, name, fn, *args, **kw):
    """A case group that raises is a failed check, not a crashed run; later groups still run."""
    try:
        fn(run, *args, **kw)
    except Exception as e:  # noqa: BLE001 - every failure must become a recorded check
        run.check(name, "HARNESS_case_group_completed", False, f"{type(e).__name__}: {e} "
                  f"{traceback.format_exc()[-300:]}")
        run.settle()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    p.add_argument("--proxy-dir", help="mutant runs only")
    args = p.parse_args()
    user, version = preflight(args.approval, args.allow_root_daemon)
    if args.root.exists():
        die(f"{args.root} exists; use a fresh directory")
    args.root.mkdir(parents=True, mode=0o700)
    binary = args.root / "commit_client"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1",
                    *subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True,
                                    check=True).stdout.split(), str(HERE / "commit_client.cpp"), "-o", str(binary),
                    *subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True,
                                    check=True).stdout.split()], check=True)
    server = Server(args.root, user)
    run = Run(server, args.root)
    run.client_bin = binary
    parser_checks(run)
    server.start()
    try:
        server.must(f"CREATE DATABASE {DB}")
        server.must(f"CREATE TABLE {DB}.t (id INT AUTO_INCREMENT PRIMARY KEY, tag VARCHAR(64) NOT NULL UNIQUE)")
        for login in (LOGIN, LOGIN2):
            run.passwords[login] = secrets.token_hex(16)
            server.must(f"CREATE USER '{login}'@'localhost' IDENTIFIED BY '{run.passwords[login]}'")
            server.must(f"GRANT SELECT, INSERT ON {DB}.t TO '{login}'@'localhost'")
        guarded(run, "unarmed", unarmed_case)
        for mode in ("applied", "not_applied"):
            guarded(run, f"raw_attr_commit_{mode}", raw_commit_case, f"raw_attr_commit_{mode}", mode, "COMMIT",
                    f"attr_{mode}", "commit", attrs=[("pb59_trace", "COMMIT"), ("n", 5)])
            guarded(run, f"raw_commit_no_attribute_capability_{mode}", raw_commit_case,
                    f"raw_commit_no_attribute_capability_{mode}", mode, "commit", f"noattr_{mode}", "commit",
                    attributes=False)
            guarded(run, f"raw_prepared_commit_{mode}", raw_commit_case, f"raw_prepared_commit_{mode}", mode,
                    "prepared", f"prep_{mode}", "commit")
            guarded(run, f"raw_commit_release_{mode}", raw_commit_case, f"raw_commit_release_{mode}", mode,
                    "COMMIT RELEASE", f"rel_{mode}", "commit_release")
        for fn in (chain_cases, lifecycle_cases, negative_cases, libmysqlclient_cases, opaque_cases):
            guarded(run, fn.__name__, fn)
    finally:
        server.stop()
    failed = [c for c in run.checks if not c["ok"]]
    source = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in sorted(HERE.iterdir())
              if f.suffix in (".py", ".cpp")}
    report = {"release_acceptance": False, "approval": args.approval, "mysqld": version, "source_sha256": source,
              "relay_module": str(Path(cp.__file__).resolve()), "checks": run.checks, "cases": run.cases,
              "summary": {"checks": len(run.checks), "failed": len(failed), "relay_cases": len(run.cases)}}
    out = args.root / "commit_proxy_report.json"
    out.write_text(json.dumps(report, indent=1, default=str) + "\n")
    for c in failed:
        print(f"FAIL {c['case']} {c['check']}: {c['detail']}")
    print(json.dumps(report["summary"], indent=1))
    print(f"report: {out} sha256 {hashlib.sha256(out.read_bytes()).hexdigest()}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
