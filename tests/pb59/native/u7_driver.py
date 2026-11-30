#!/usr/bin/env python3
"""U7 H1-H4 session driver for the disposable instance (#80 7277122950). NOT RUN; owner approval required.

    PB59_NATIVE_APPROVAL=owner-approved:<id> python3 -I u7_driver.py --socket <ROOT>/run/mysqld.sock \
        --version 8.0.46-0ubuntu0.24.04.5 --out <private dir>/u7_transcript.json

It runs three persistent `mysql --no-defaults` clients (A reader, B competitor, C observer) as the instance's
root over the private socket, and records each step of ../mdl/mdl_experiments.sql in mdl_classify's strict
transcript format. It records only:
- status;
- errno, never the error text;
- bounded rows;
- monotonic start and end times;
- CONNECTION_ID().

Each statement is followed by a sentinel SELECT, and a step ends when its sentinel arrives. A step that has not
ended within its budget is recorded as "timeout". The run then stops, and the transcript is left incomplete (so
INCONCLUSIVE), never guessed. Nothing forces a confirmation; the classifier decides.
"""
import argparse
import json
import os
import queue
import re
import subprocess
import sys
import threading
import time

ERROR = re.compile(r"^ERROR (\d{1,5}) \([0-9A-Z]{5}\)")
MAX_ROWS, MAX_CELL = 16, 128
SESSION_SETUP = ["SET SESSION lock_wait_timeout = 10", "SET SESSION innodb_lock_wait_timeout = 10",
                 "SET SESSION autocommit = 1"]


def client_command(socket_path):
    return ["mysql", "--no-defaults", f"--socket={socket_path}", "--user=root", "--batch", "--skip-column-names",
            "--raw", "--unbuffered", "--force", "--protocol=SOCKET"]


class Session:
    """One persistent client. `command` is injectable so the parser can be tested without a server."""

    def __init__(self, name, command):
        self.name, self.counter, self.pending = name, 0, None
        # stderr shares stdout's pipe: one ordered stream, so an error line always precedes its sentinel.
        # (Two pipes read by two threads can deliver the sentinel first and turn an error into "ok".)
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1)
        self.lines = queue.Queue()
        threading.Thread(target=self._pump, args=(self.proc.stdout,), daemon=True).start()

    def _pump(self, stream):
        for line in stream:
            self.lines.put(line.rstrip("\n"))
        self.lines.put(None)

    def send(self, sql):
        """Start one statement; returns its monotonic start time."""
        if self.pending is not None:
            raise RuntimeError("statement already pending")
        self.counter += 1
        self.pending = f"PB59-END-{self.name}-{self.counter}"
        start = time.monotonic()
        self.proc.stdin.write(f"{sql};\nSELECT '{self.pending}';\n")
        self.proc.stdin.flush()
        return start

    def wait(self, budget):
        """(status, errno, rows, end) for the pending statement; status "timeout" if the sentinel is late."""
        deadline, rows, errno = time.monotonic() + budget, [], None
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return "timeout", None, None, time.monotonic()
            try:
                line = self.lines.get(timeout=remaining)
            except queue.Empty:
                continue
            if line is None:
                return "timeout", None, None, time.monotonic()   # client died: never a verdict
            match = ERROR.match(line)
            if match:
                errno = errno if errno is not None else int(match.group(1))
                continue
            if line == self.pending:
                self.pending = None
                end = time.monotonic()
                if errno is not None:
                    return "error", errno, None, end
                return "ok", None, rows[:MAX_ROWS], end
            rows.append([_cell(c) for c in line.split("\t")][:8])

    def run(self, sql, budget=30.0):
        start = self.send(sql)
        return (start,) + self.wait(budget)

    def close(self):
        try:
            self.proc.stdin.close()
            self.proc.wait(timeout=5)
        except Exception:  # noqa: BLE001
            self.proc.kill()


def _cell(text):
    if re.fullmatch(r"0|-?[1-9][0-9]{0,18}", text):
        return int(text)
    return text[:MAX_CELL]


class Run:
    def __init__(self, sessions):
        self.s, self.events, self.conn = sessions, [], {}

    def record(self, step, session, result, rows_step, extra=None):
        start, status, errno, rows, end = result
        event = {"step": step, "session": session, "conn": self.conn[session], "status": status,
                 "start": start, "end": end}
        if status == "error":
            event["errno"] = errno
        if rows_step and status == "ok":
            event["rows"] = rows
        event.update(extra or {})
        self.events.append(event)
        if status == "timeout":
            raise TimeoutError(step)
        return status

    def setup(self):
        for name, session in self.s.items():
            for sql in SESSION_SETUP:
                _, status, *_ = session.run(sql)
                if status != "ok":
                    raise RuntimeError(f"session {name} setup failed")
            _, status, _, rows, _ = session.run("SELECT CONNECTION_ID(), @@autocommit")
            if status != "ok" or len(rows) != 1 or rows[0][1] != 1 or type(rows[0][0]) is not int:
                raise RuntimeError(f"session {name} identity/autocommit not verified")
            self.conn[name] = rows[0][0]
        if len(set(self.conn.values())) != 3:
            raise RuntimeError("sessions share a connection")
        ids = ",".join(str(v) for v in sorted(self.conn.values()))
        _, status, _, rows, _ = self.s["C"].run(f"SELECT ID FROM information_schema.PROCESSLIST WHERE ID IN ({ids})")
        if status != "ok" or sorted(r[0] for r in rows) != sorted(self.conn.values()):
            raise RuntimeError("connection ids not visible to the observer")

    def step(self, step, session, sql, rows_step=False, budget=30.0, extra=None):
        return self.record(step, session, self.s[session].run(sql, budget), rows_step, extra)

    def pending_ddl(self, alter, ddl_step, observer_step, rollback_step, read_step=None):
        """A holds its snapshot; B's ALTER starts; C observes B by id; optional A read; A rolls back; B completes."""
        b = self.s["B"]
        b_start = b.send(alter)
        time.sleep(1.0)                                          # let the ALTER reach its wait
        observe = f"SELECT STATE FROM information_schema.PROCESSLIST WHERE ID = {self.conn['B']}"
        self.step(observer_step, "C", observe, rows_step=True, extra={"target_conn": self.conn["B"]})
        if read_step:
            self.step(read_step, "A", "SELECT id, v FROM mdl_probe.t ORDER BY id", rows_step=True)
        self.step(rollback_step, "A", "ROLLBACK")
        self.record(ddl_step, "B", (b_start,) + b.wait(30.0), False)

    def experiments(self):
        begin = [("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ", False),
                 ("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY", False)]
        select = "SELECT id, v FROM mdl_probe.t ORDER BY id"
        for h in ("H1", "H2", "H3", "H4"):
            for i, (sql, rows) in enumerate(begin, 1):
                self.step(f"{h}.{i}", "A", sql, rows)
            if h == "H1":
                self.step("H1.3", "A", "SELECT 1 FROM mdl_probe.t LIMIT 0", rows_step=True)
                self.pending_ddl("ALTER TABLE mdl_probe.t ADD COLUMN h1 INT NULL", "H1.4", "H1.5", "H1.6")
            elif h == "H2":
                self.step("H2.3", "B", "ALTER TABLE mdl_probe.t ADD COLUMN h2 INT NULL")
                self.step("H2.4", "A", select, rows_step=True)
                self.step("H2.5", "A", "ROLLBACK")
            elif h == "H3":
                self.step("H3.3", "A", select, rows_step=True)
                self.pending_ddl("ALTER TABLE mdl_probe.t ADD COLUMN h3 INT NULL", "H3.4", "H3.5", "H3.7",
                                 read_step="H3.6")
            else:
                self.step("H4.3", "A", select, rows_step=True)
                self.step("H4.4", "B", "UPDATE mdl_probe.t SET v = v + 1 WHERE id = 1")
                self.step("H4.5", "A", select, rows_step=True)
                self.step("H4.6", "A", "ROLLBACK")
                self.step("H4.7", "A", select, rows_step=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"owner-approved:[0-9]{6,20}", os.environ.get("PB59_NATIVE_APPROVAL", "")):
        sys.exit("refused: no owner approval token")
    if not re.fullmatch(r"/[^\0]*/pb59-mysql\.[A-Za-z0-9]{10}/run/mysqld\.sock", args.socket):
        sys.exit("refused: socket is not inside a generated pb59-mysql tree")
    sessions = {name: Session(name, client_command(args.socket)) for name in ("A", "B", "C")}
    run, note = Run(sessions), "complete"
    try:
        run.setup()
        _, status, _, rows, _ = sessions["C"].run("SELECT VERSION()")
        if status != "ok" or rows != [[args.version]]:
            raise RuntimeError("server version differs from --version")
        run.experiments()
    except TimeoutError as step:
        note = f"stopped: step {step} timed out"
    except RuntimeError as error:
        note = f"stopped: {error}"
    finally:
        for session in sessions.values():
            session.close()
    transcript = {"flavor": "mysql", "version": args.version, "events": run.events}
    fd = os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(transcript, handle, indent=1)
    print(note)


if __name__ == "__main__":
    main()
