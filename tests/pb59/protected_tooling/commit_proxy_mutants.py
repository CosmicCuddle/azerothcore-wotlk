#!/usr/bin/env python3
"""TEST-ONLY: each mutant removes one safeguard from a copy of commit_proxy.py; the acceptance run must fail.

A mutant that survives (exit 0) means the acceptance cases do not pin that safeguard. Every run uses its own fresh
disposable mysqld under --root/<mutant>; runs are sequential (one mysqld at a time).
"""
import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MUTANTS = {
    "attributes_not_parsed": [("text, names = query_text(payload, bool(self.caps & CLIENT_QUERY_ATTRIBUTES))",
                               "text, names = payload[1:], []")],
    "close_keeps_statement": [("            self.statements.pop(sid, None)", "            pass")],
    "reset_connection_keeps_statements": [
        ("            self.statements.clear()\n            return \"lifecycle\", \"reset connection drops statements\"",
         "            return \"lifecycle\", \"reset connection drops statements\"")],
    "change_user_keeps_statements": [
        ("            self.statements.clear()\n            self.pending.clear()", "            self.pending.clear()")],
    "statements_shared_across_connections": [
        ("class Conn:", "SHARED = {}\n\n\nclass Conn:"),
        ("self.statements, self.pending, self.opaque, self.continuing = {}, [], None, False",
         "self.statements, self.pending, self.opaque, self.continuing = SHARED, [], None, False")],
    "outcome_ignores_uncertain_traffic": [("        if bad:\n", "        if False:\n")],
    "line_comments_not_skipped": [
        ('elif c == "#" or (text.startswith("--", i)', 'elif False and (c == "#" or text.startswith("--", i)')],
    "executable_comment_treated_as_comment": [
        ('            if text.startswith("/*!", i) or text.startswith("/*+", i):', "            if False:")],
    "several_statements_allowed": [('    if ";" in body:\n', "    if False:\n")],
    "chain_reported_as_plain_commit": [('kind, i = "commit_chain", i + 2', 'kind, i = "commit", i + 2')],
    "not_applied_still_forwards": [
        ('            self.log(conn, "commit_dropped_before_server", detail)\n            return',
         '            self.log(conn, "commit_dropped_before_server", detail)\n            server.sendall(raw)\n'
         '            time.sleep(0.5)\n            return')],
    "applied_never_forwards": [("        server.sendall(raw)\n        reply = None", "        reply = None")],
    "skip_ignored": [("            if self.skip > 0:", "            if False:")],
    "tls_not_detected": [('        elif caps & CLIENT_SSL and len(payload) == 32:', "        elif False:")],
}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    source = (HERE / "commit_proxy.py").read_text()
    args.root.mkdir(parents=True, mode=0o700)
    results = {}
    for name, edits in MUTANTS.items():
        text = source
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit(f"mutant {name}: pattern found {text.count(old)} times: {old!r}")
            text = text.replace(old, new)
        mdir = args.root / f"relay-{name}"
        mdir.mkdir()
        (mdir / "commit_proxy.py").write_text(text)
        cmd = [sys.executable, str(HERE / "run_commit_proxy_acceptance.py"), "--root", str(args.root / name),
               "--approval", args.approval, "--proxy-dir", str(mdir)]
        if args.allow_root_daemon:
            cmd.append("--allow-root-daemon")
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=1200)
            code, out = r.returncode, r.stdout
        except subprocess.TimeoutExpired as e:
            code, out = "timeout", (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
            subprocess.run(["pkill", "-f", str(args.root / name)], capture_output=True)
        fails = [line for line in out.splitlines() if line.startswith("FAIL ")]
        killed = (code == 1 and bool(fails)) or code == "timeout"
        results[name] = {"exit": code, "killed": killed, "failed_checks": fails}
        print(f"{name}: exit {code}, {len(fails)} failed checks", flush=True)
        for line in fails[:4]:
            print("   ", line[:200])
    out = args.root / "commit_proxy_mutants.json"
    out.write_text(json.dumps(results, indent=1) + "\n")
    survived = [n for n, v in results.items() if not v["killed"]]
    print(f"killed {len(results) - len(survived)}/{len(results)}; survived: {survived}")
    sys.exit(1 if survived else 0)


if __name__ == "__main__":
    main()
