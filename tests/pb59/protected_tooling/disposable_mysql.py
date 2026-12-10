"""TEST-ONLY: one disposable mysqld and persistent mysql CLI sessions for the PB59 protected-operation tooling.

Nothing here touches a configured server: the datadir is created fresh under the caller's --root, networking is off,
the socket lives under that root, and the daemon is shut down at the end. Passwords reach the mysql client through its
environment only, never a file or command line.
"""
import os
import signal
import subprocess
import sys
import time

MYSQLD = "/usr/sbin/mysqld"
EXPECTED_VERSION = "Ver 8.0.46"


def die(message):
    print(f"error: {message}", file=sys.stderr)
    sys.exit(2)


def preflight(approval, allow_root_daemon):
    if not approval.startswith("owner-approved:") or len(approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    version = subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True, text=True).stdout
    if EXPECTED_VERSION not in version:
        die(f"mysqld is not {EXPECTED_VERSION}: {version.strip()}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not allow_root_daemon:
        die("running as root needs --allow-root-daemon")
    return user, version.strip()


class Server:
    def __init__(self, root, user, extra=()):
        self.root, self.user, self.extra = root, user, list(extra)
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
                                      f"--secure-file-priv={self.root / 'nofiles'}"] + self.extra,
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(600):
            if self.proc.poll() is not None:
                die(f"mysqld exited early; see {self.log}")
            if self.sock.exists() and self.sql("SELECT 1") == "1":
                return
            time.sleep(0.1)
        die("mysqld did not come up")

    def sql(self, statement, db="mysql"):
        """Root oracle: returns stdout, or None when the statement failed."""
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={self.sock}", "--user=root", "--batch",
                            "--skip-column-names", "--raw", db, "-e", statement], capture_output=True, text=True)
        return None if r.returncode else r.stdout.rstrip("\n")

    def must(self, statement, db="mysql"):
        out = self.sql(statement, db)
        if out is None:
            die(f"root statement failed: {statement[:160]}")
        return out

    def stop(self):
        if self.proc and self.proc.poll() is None:
            subprocess.run(["mysqladmin", "--no-defaults", f"--socket={self.sock}", "--user=root", "shutdown"],
                           capture_output=True)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait()


class Session:
    """One persistent mysql CLI connection. Errors and rows arrive in order on one stream."""

    def __init__(self, sock, user, password=None, db=None):
        env = dict(os.environ)
        env.pop("MYSQL_PWD", None)
        if password is not None:
            env["MYSQL_PWD"] = password
        self.user, self.count = user, 0
        self.proc = subprocess.Popen(["mysql", "--no-defaults", f"--socket={sock}", f"--user={user}", "--batch",
                                      "--skip-column-names", "--raw", "--skip-reconnect", "--unbuffered", "--force"]
                                     + ([db] if db else []),
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, env=env)

    def q(self, statement, timeout=60):
        """Returns (ok, rows, error). error holds the client's 'ERROR <code> ...' lines. A statement that does not
        finish within timeout seconds kills this client and reports 'timeout'."""
        self.count += 1
        mark = f"__PB59_{self.count}__"
        try:
            self.proc.stdin.write(f"{statement};\nSELECT '{mark}';\n")
            self.proc.stdin.flush()
        except OSError:
            return False, [], "session closed"
        rows, errors = [], []

        def expire(_signum, _frame):
            raise TimeoutError

        previous = signal.signal(signal.SIGALRM, expire)
        signal.alarm(timeout)
        try:
            for line in self.proc.stdout:
                line = line.rstrip("\n")
                if line == mark:
                    break
                (errors if line.startswith("ERROR") else rows).append(line)
            else:
                return False, rows, "session closed " + " ".join(errors)
        except TimeoutError:
            self.proc.kill()
            return False, rows, "timeout"
        finally:
            signal.alarm(0)
            signal.signal(signal.SIGALRM, previous)
        return not errors, rows, " ".join(errors)

    def one(self, statement):
        ok, rows, error = self.q(statement)
        return rows[0] if ok and rows else f"error {error}"

    def alive(self):
        return self.proc.poll() is None

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()


def error_code(error):
    """'ERROR 1142 (42000) at line 1: ...' -> 1142, else None."""
    parts = error.split()
    if len(parts) >= 2 and parts[0] == "ERROR" and parts[1].isdigit():
        return int(parts[1])
    return None
