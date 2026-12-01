"""Offline tests for the disposable-instance harness. No server, no SQL, no network; nothing is started."""
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import u7_driver

HERE = Path(__file__).resolve().parent
FAKE = [sys.executable, "-I", str(HERE / "fake_mysql_client.py")]


class SessionTest(unittest.TestCase):
    def setUp(self):
        self.session = u7_driver.Session("A", FAKE)

    def tearDown(self):
        self.session.close()

    def test_rows_are_typed_and_bounded(self):
        _, status, errno, rows, _ = self.session.run("ROWS")
        self.assertEqual((status, errno), ("ok", None))
        self.assertEqual(rows, [[1, 100], [2, "Waiting for table metadata lock"]])

    def test_error_keeps_errno_only(self):
        start, status, errno, rows, end = self.session.run("FAIL 1412")
        self.assertEqual((status, errno, rows), ("error", 1412, None))
        self.assertLessEqual(start, end)
        self.assertNotIn("hunter2", repr(self.session.__dict__))

    def test_error_never_overtaken_by_its_sentinel(self):
        for i in range(50):
            with self.subTest(i=i):
                self.assertEqual(self.session.run("FAIL 1412")[1:3], ("error", 1412))
                self.assertEqual(self.session.run("ROWS")[1], "ok")

    def test_late_sentinel_is_timeout_not_verdict(self):
        start = self.session.send("HANG")
        status, errno, rows, end = self.session.wait(0.5)
        self.assertEqual((status, errno, rows), ("timeout", None, None))
        self.assertGreaterEqual(end - start, 0.5)

    def test_one_pending_statement_at_a_time(self):
        self.session.send("HANG")
        with self.assertRaises(RuntimeError):
            self.session.send("ROWS")

    def test_cells(self):
        self.assertEqual([u7_driver._cell(c) for c in ("0", "17", "-3", "007", "1.5", "x" * 300)],
                         [0, 17, -3, "007", "1.5", "x" * 128])


class RunTest(unittest.TestCase):
    def test_setup_verifies_distinct_connections_and_autocommit(self):
        sessions = {n: u7_driver.Session(n, FAKE) for n in "ABC"}
        try:
            run = u7_driver.Run(sessions)
            # The fake observer returns no PROCESSLIST rows, so visibility is not verified: setup must refuse.
            with self.assertRaisesRegex(RuntimeError, "not visible"):
                run.setup()
            self.assertEqual(len(set(run.conn.values())), 3)
        finally:
            for s in sessions.values():
                s.close()

    def test_timeout_is_recorded_and_stops(self):
        sessions = {n: u7_driver.Session(n, FAKE) for n in "ABC"}
        try:
            run = u7_driver.Run(sessions)
            run.conn = {"A": 1, "B": 2, "C": 3}
            with self.assertRaises(TimeoutError):
                run.step("H2.3", "B", "HANG", budget=0.3)
            self.assertEqual(run.events[-1]["status"], "timeout")
            self.assertNotIn("errno", run.events[-1])
        finally:
            for s in sessions.values():
                s.close()


class RefusalTest(unittest.TestCase):
    """Without the owner approval token nothing starts; these invocations have no side effects."""

    def env(self, token=None):
        env = {k: v for k, v in os.environ.items() if k != "PB59_NATIVE_APPROVAL"}
        if token is not None:
            env["PB59_NATIVE_APPROVAL"] = token
        return env

    def test_driver_refuses_without_token(self):
        with tempfile.TemporaryDirectory() as d:
            for token in (None, "", "yes", "owner-approved:", "owner-approved:12x", "owner-approved:123"):
                with self.subTest(token=token):
                    r = subprocess.run([sys.executable, "-I", str(HERE / "u7_driver.py"), "--socket", "/x",
                                        "--version", "v", "--out", f"{d}/t.json"], env=self.env(token),
                                       capture_output=True, text=True)
                    self.assertNotEqual(r.returncode, 0)
                    self.assertIn("refused", r.stderr)
                    self.assertFalse(Path(f"{d}/t.json").exists())

    def test_driver_refuses_socket_outside_generated_tree(self):
        r = subprocess.run([sys.executable, "-I", str(HERE / "u7_driver.py"), "--socket", "/run/mysqld/mysqld.sock",
                            "--version", "v", "--out", "/nonexistent/t.json"],
                           env=self.env("owner-approved:7277122950"), capture_output=True, text=True)
        self.assertIn("refused: socket", r.stderr)

    def test_lifecycle_start_and_teardown_refuse_without_token(self):
        for cmd in (["start", "--daemon-user", "nobody", "--client-group", "nogroup", "--parent", "/nonexistent"],
                    ["teardown", "--daemon-user", "nobody", "--root", "/nonexistent"]):
            with self.subTest(cmd=cmd[0]):
                r = subprocess.run(["bash", str(HERE / "disposable_mysql.sh"), *cmd], env=self.env("yes"),
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 2)
                self.assertIn("no owner approval token", r.stderr)

    def test_lifecycle_never_uses_option_files_or_networking(self):
        text = (HERE / "disposable_mysql.sh").read_text()
        calls = re.findall(r'(?:"\$MYSQLD"|mysqladmin) --[^\n]*', text)
        self.assertTrue(calls)
        self.assertTrue(all("--no-defaults" in l for l in calls), calls)
        for flag in ("--skip-networking", "--mysqlx=OFF", "--local-infile=0", "--secure-file-priv="):
            self.assertIn(flag, text)
        self.assertIn("--no-defaults", " ".join(u7_driver.client_command("/s")))
        self.assertNotIn("--password", text + (HERE / "u7_driver.py").read_text())

    def test_peercred_refuses_without_token_or_generated_socket(self):
        for token, arg in ((None, "/x/pb59-mysql.abcdefghij/run/mysqld.sock"),
                           ("owner-approved:7277122950", "/run/mysqld/mysqld.sock")):
            r = subprocess.run([sys.executable, "-I", str(HERE / "peercred.py"), arg], env=self.env(token),
                               capture_output=True, text=True)
            self.assertIn("refused", r.stderr)

    def test_peercred_reads_credentials_before_sending(self):
        """Against a local socketpair-style listener (not a database): SO_PEERCRED names this test's process."""
        import peercred
        import socket as s
        with tempfile.TemporaryDirectory() as d:
            path = f"{d}/l.sock"
            with s.socket(s.AF_UNIX, s.SOCK_STREAM) as listener:
                listener.bind(path)
                listener.listen(1)
                with s.socket(s.AF_UNIX, s.SOCK_STREAM) as client:
                    client.connect(path)
                    import struct
                    pid, uid, _ = struct.unpack("3i", client.getsockopt(s.SOL_SOCKET, s.SO_PEERCRED, 12))
                    self.assertEqual((pid, uid), (os.getpid(), os.getuid()))
                    start, exe = peercred.proc_facts(pid)
                    self.assertIsInstance(start, int)
                    self.assertTrue(exe.startswith("/"))
        self.assertEqual(peercred.proc_facts(2**22 + 12345), (None, None))

    def test_start_stdout_is_only_the_root_and_no_self_named_group(self):
        """Native run 30 Nov: `check` output polluted start's stdout; `user:user` assumed a self-named group."""
        text = (HERE / "disposable_mysql.sh").read_text()
        self.assertIn('parent $PARENT)" >&2', text)
        self.assertNotIn('"$DAEMON_USER:$DAEMON_USER"', text)
        self.assertIn('chmod 0700 -- "$data"', text)

    def test_teardown_rejects_non_generated_roots_before_any_action(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run(["bash", str(HERE / "disposable_mysql.sh"), "teardown", "--daemon-user", "nobody",
                                "--root", d], env=self.env("owner-approved:7277122950"), capture_output=True,
                               text=True)
            self.assertEqual(r.returncode, 2)
            self.assertTrue(Path(d).exists())


if __name__ == "__main__":
    unittest.main()
