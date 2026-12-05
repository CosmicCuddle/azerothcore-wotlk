#!/usr/bin/env python3
"""TEST-ONLY: Core #184 grant sealing and Core #185 ordinary writer admission on a disposable, socket-only MySQL.

Compiles writer_db_case.cpp with this checkout's exact PB59CustodyWriter.h, PB59CustodyClearance.h,
PB59DurableInventoryWriter.h and the custody_db test session. Each case gets a new database with:
- the exact custody template;
- the exact grant ledger template (except the missing-ledger cases);
- the base character_inventory and item_instance schemas.

The runner never reads an option file, opens a TCP port or touches an existing database. The report sets
release_acceptance false.
"""
import argparse
import hashlib
import json
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

EXPECTED_VERSION = "8.0.46-0ubuntu0.24.04.5"
MYSQLD = "/usr/sbin/mysqld"
SOURCE = Path(__file__).resolve().parents[3]
IMPL = SOURCE / "src/server/database/Database/Implementation"
TEMPLATES = ["data/sql/updates/pending_db_characters/pb59_custody_v1.sql.in",
             "data/sql/updates/pending_db_characters/pb59_custody_grants_v1.sql.in"]
TABLES = ["data/sql/base/db_characters/character_inventory.sql", "data/sql/base/db_characters/item_instance.sql"]
INPUTS = [str(IMPL.relative_to(SOURCE) / h) for h in ("PB59CustodyWriter.h", "PB59CustodyBoot.h",
                                                       "PB59CustodyClearance.h", "PB59DurableInventoryWriter.h")]
INPUTS += TEMPLATES + TABLES + ["tests/pb59/custody_db/mysql_marker_session.h",
                                "tests/pb59/writer_db/writer_db_case.cpp",
                                "tests/pb59/writer_db/run_writer_db_acceptance.py"]


def die(message):
    sys.exit(f"refused: {message}")


def blob(path):
    data = (SOURCE / path).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


class Server:
    def __init__(self, root, user):
        self.root, self.user = root, user
        self.data, self.sock = root / "data", root / "run" / "mysqld.sock"
        self.log, self.proc = root / "error.log", None

    def start(self):
        (self.root / "run").mkdir(mode=0o700)
        (self.root / "nofiles").mkdir(mode=0o700)
        subprocess.run([MYSQLD, "--no-defaults", "--initialize-insecure", f"--user={self.user}",
                        f"--datadir={self.data}", f"--log-error={self.log}"], check=True)
        self.data.chmod(0o700)
        self.proc = subprocess.Popen([MYSQLD, "--no-defaults", f"--user={self.user}", f"--datadir={self.data}",
                                      f"--socket={self.sock}", f"--pid-file={self.root / 'run/mysqld.pid'}",
                                      f"--log-error={self.log}", "--skip-networking", "--mysqlx=OFF",
                                      f"--secure-file-priv={self.root / 'nofiles'}"],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(600):
            if self.proc.poll() is not None:
                die(f"mysqld exited early; see {self.log}")
            if self.sock.exists() and self.sql("SELECT 1", "mysql") == "1":
                return
            time.sleep(0.1)
        die("mysqld did not come up")

    def sql(self, statement, db, stdin=None):
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.sock}", "--user=root", "--batch",
                            "--skip-column-names", db] + ([] if stdin is not None else ["-e", statement]),
                           input=stdin, capture_output=True, text=True)
        return r.stdout.strip() if r.returncode == 0 else None

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait()


def provision(server, db, ledger):
    if server.sql(f"CREATE DATABASE {db}", "mysql") is None:
        die(f"create {db}")
    for path in TEMPLATES[: 2 if ledger else 1]:
        text = "\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
        if server.sql("", db, stdin=text) is None:
            die(f"{path} for {db}")
    for path in TABLES:
        if server.sql("", db, stdin=(SOURCE / path).read_text()) is None:
            die(f"{path} for {db}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    if EXPECTED_VERSION not in subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True,
                                              text=True).stdout:
        die(f"mysqld is not {EXPECTED_VERSION}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists")
    if len(str(root / "run/mysqld.sock").encode()) > 107:
        die("socket path too long")
    root.mkdir(mode=0o700)
    (root / "build").mkdir(mode=0o700)
    binary = root / "build" / "writer_db_case"
    cflags = subprocess.run(["mysql_config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    libs = subprocess.run(["mysql_config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(IMPL),
                    "-I", str(SOURCE / "tests/pb59/custody_db"), *cflags,
                    str(Path(__file__).with_name("writer_db_case.cpp")), "-o", str(binary), *libs], check=True)
    cases = subprocess.run([str(binary), "--list"], capture_output=True, text=True, check=True).stdout.split()
    server = Server(root, user)
    checks = []
    try:
        server.start()
        for index, case in enumerate(cases):
            db = f"pb59w_{index}"
            provision(server, db, ledger="missing_ledger" not in case)
            r = subprocess.run([str(binary), str(server.sock), db, EXPECTED_VERSION, case], capture_output=True,
                               text=True, timeout=120)
            produced = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
            checks += produced
            checks.append({"case": case, "check": "exit_status_0", "ok": r.returncode == 0 and bool(produced),
                           "detail": f"{r.returncode} {r.stderr.strip()[-200:]}"})
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only: #184 grant sealing and #185 ordinary writer admission on a real disposable MySQL",
              "sources": {path: blob(path) for path in INPUTS}, "checks": checks, "cases": len(cases),
              "total_checks": len(checks), "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail']}")
    print(f"{len(cases)} cases, {len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
