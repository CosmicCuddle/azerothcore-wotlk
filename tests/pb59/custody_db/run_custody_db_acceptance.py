#!/usr/bin/env python3
"""TEST-ONLY custody store acceptance run on a disposable, socket-only MySQL instance.

Compiles custody_db_cases.cpp against the exact PB59CustodyWriter.h / PB59CustodyBoot.h of this checkout, initializes
a NEW MySQL datadir under --root (which must not exist), starts mysqld with --no-defaults and --skip-networking, runs
every case (each in its own new database), SIGKILLs and restarts mysqld for the crash cases, writes report.json under
--root and shuts the server down. It never reads an option file, never opens a TCP port, never connects to any other
server and never touches an existing database. Synthetic rows only.

Requires an explicit approval reference, for example:
    run_custody_db_acceptance.py --root /tmp/pb59cdb --approval "owner-approved:#80 7348921518"
"""
import argparse
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

EXPECTED_VERSION = "8.0.46-0ubuntu0.24.04.5"
MYSQLD = "/usr/sbin/mysqld"
CRASH_CASES = {"crash_before_commit", "crash_after_commit", "crash_during_recovery", "clear_crash_before_commit",
               "clear_crash_after_commit"}
HEADERS = ["src/server/database/Database/Implementation/PB59CustodyWriter.h",
           "src/server/database/Database/Implementation/PB59CustodyBoot.h",
           "src/server/database/Database/Implementation/PB59CustodyClearance.h",
           "data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in",
           "tests/pb59/custody_db/mysql_marker_session.h",
           "tests/pb59/custody_db/custody_db_cases.cpp",
           "tests/pb59/custody_db/run_custody_db_acceptance.py"]


def die(message):
    sys.exit(f"refused: {message}")


def git_blob(path):
    data = Path(path).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


class Server:
    def __init__(self, root, daemon_user):
        self.root = root
        self.data = root / "data"
        self.sock = root / "run" / "mysqld.sock"
        self.pidf = root / "run" / "mysqld.pid"
        self.log = root / "error.log"
        self.user = daemon_user
        self.proc = None

    def initialize(self):
        (self.root / "run").mkdir(mode=0o700)
        (self.root / "nofiles").mkdir(mode=0o700)
        subprocess.run([MYSQLD, "--no-defaults", "--initialize-insecure", f"--user={self.user}",
                        f"--datadir={self.data}", f"--log-error={self.log}"], check=True)
        os.chmod(self.data, 0o700)

    def start(self):
        self.proc = subprocess.Popen([MYSQLD, "--no-defaults", f"--user={self.user}", f"--datadir={self.data}",
                                      f"--socket={self.sock}", f"--pid-file={self.pidf}", f"--log-error={self.log}",
                                      "--skip-networking", "--mysqlx=OFF",
                                      f"--secure-file-priv={self.root / 'nofiles'}",
                                      "--innodb-flush-log-at-trx-commit=1"],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(600):
            if self.proc.poll() is not None:
                die(f"mysqld exited early; see {self.log}")
            if self.sock.exists() and self.ping():
                return
            time.sleep(0.1)
        die("mysqld did not come up")

    def ping(self):
        return subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "ping"],
                              capture_output=True).returncode == 0

    def sql(self, statement):
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.sock}", "--user=root", "--batch",
                            "--skip-column-names", "-e", statement], capture_output=True, text=True)
        return r.stdout.strip() if r.returncode == 0 else None

    def crash(self):
        self.proc.send_signal(signal.SIGKILL)
        self.proc.wait(timeout=30)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def parse(output, case, phase):
    checks = []
    for line in output.splitlines():
        if line.startswith("{"):
            entry = json.loads(line)
            entry["phase"] = phase
            checks.append(entry)
    if not checks:
        checks.append({"case": case, "check": "produced_checks", "ok": False, "detail": "", "phase": phase})
    return checks


def run_case(binary, server, schema, case):
    base = [str(binary), "--socket", str(server.sock), "--schema", str(schema), "--version", EXPECTED_VERSION,
            "--case", case]
    if case not in CRASH_CASES:
        r = subprocess.run(base, capture_output=True, text=True, timeout=300)
        checks = parse(r.stdout, case, "run")
        checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0,
                       "detail": str(r.returncode), "phase": "run"})
        return checks
    proc = subprocess.Popen(base + ["--phase", "write"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    lines = []
    held = None
    for line in proc.stdout:
        lines.append(line)
        if line.startswith("HOLD "):
            held = line.split()[1]
            break
    crashed = False
    if held:
        server.crash()
        crashed = True
        proc.stdin.write("\n")
        proc.stdin.flush()
    rest, _ = proc.communicate(timeout=120)
    lines.append(rest)
    checks = parse("".join(lines), case, "write")
    checks.append({"case": case, "check": "held_at_exact_point", "ok": held is not None, "detail": held or "",
                   "phase": "write"})
    checks.append({"case": case, "check": "mysqld_sigkilled", "ok": crashed, "detail": "", "phase": "write"})
    if crashed:
        server.start()
    r = subprocess.run(base + ["--phase", "verify"], capture_output=True, text=True, timeout=300)
    checks += parse(r.stdout, case, "verify")
    checks.append({"case": case, "check": "verify_exit_status_0", "ok": r.returncode == 0, "detail": str(r.returncode),
                   "phase": "verify"})
    return checks


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path, help="new directory for the disposable instance")
    p.add_argument("--approval", required=True, help="owner-approved:<reference>")
    p.add_argument("--daemon-user", default=None, help="OS user for mysqld (default: the invoking user)")
    p.add_argument("--allow-root-daemon", action="store_true",
                   help="permit mysqld --user=root in a throwaway container")
    p.add_argument("--keep", action="store_true", help="keep the datadir after shutdown")
    p.add_argument("--case", action="append", help="run only these cases")
    args = p.parse_args()

    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    source = Path(__file__).resolve().parents[3]
    for header in HEADERS:
        if not (source / header).is_file():
            die(f"missing {header}")
    version = subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True, text=True).stdout
    if EXPECTED_VERSION not in version:
        die(f"mysqld is not {EXPECTED_VERSION}: {version.strip()}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = args.daemon_user or os.environ.get("USER") or subprocess.run(["id", "-un"], capture_output=True,
                                                                        text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --daemon-user or --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists; every run needs a new root")
    if len(str(root / "run" / "mysqld.sock").encode()) > 107:
        die(f"socket path under {root} exceeds sun_path (107 bytes); use a shorter --root")
    root.mkdir(mode=0o700, parents=False)

    build = root / "build"
    build.mkdir(mode=0o700)
    binary = build / "custody_db_cases"
    cflags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-I", str(source / "src/server/database/Database/Implementation"),
                    "-I", str(source / "tests/pb59/custody_db"), *cflags,
                    str(source / "tests/pb59/custody_db/custody_db_cases.cpp"), "-o", str(binary), *libs], check=True)
    cases = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.split()
    if args.case:
        unknown = set(args.case) - set(cases)
        if unknown:
            die(f"unknown case {sorted(unknown)}")
        cases = [c for c in cases if c in args.case]

    server = Server(root, user)
    server.initialize()
    report = {"approval": args.approval, "started": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
              "release_acceptance": False,
              "scope": "test-only custody store contract on a disposable socket-only MySQL; synthetic rows",
              "sources": {h: git_blob(source / h) for h in HEADERS}}
    checks = []
    try:
        server.start()
        report["server"] = {"version": server.sql("SELECT VERSION()"),
                            "flush_log_at_trx_commit": server.sql("SELECT @@innodb_flush_log_at_trx_commit"),
                            "skip_networking": server.sql("SELECT @@skip_networking"),
                            "transaction_isolation": server.sql("SELECT @@transaction_isolation")}
        for case in cases:
            checks += run_case(binary, server, source / "data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in",
                               case)
    finally:
        server.stop()
    log = server.log.read_text(errors="replace")
    crashes = len([c for c in cases if c in CRASH_CASES])
    evidence = {"ready_for_connections": log.count("ready for connections"),
                "xa_crash_recovery": log.count("Starting XA crash recovery"),
                "shutdown_complete": log.count("Shutdown complete")}
    report["restart_evidence"] = evidence
    checks.append({"case": "server", "check": "one_crash_restart_per_crash_case", "phase": "log",
                   "ok": evidence == {"ready_for_connections": 1 + crashes, "xa_crash_recovery": crashes,
                                      "shutdown_complete": 1}, "detail": json.dumps(evidence)})
    report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    report["checks"] = checks
    failed = [c for c in checks if not c["ok"]]
    report["cases"] = len(cases)
    report["total_checks"] = len(checks)
    report["failed_checks"] = len(failed)
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    if not args.keep:
        shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}/{c['phase']}: {c['check']} {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
