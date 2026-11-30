"""Fake `mysql --batch` for offline driver tests only. It never touches a server.

Recognises: the sentinel SELECT; `SELECT CONNECTION_ID(), @@autocommit` (pid-based id); `FAIL <errno>` (an error
with secret-looking text on stderr); `HANG` (never answers); `ROWS` (two rows). Anything else: OK, no rows."""
import os
import sys
import time

for raw in sys.stdin:
    sql = raw.strip().rstrip(";")
    if not sql:
        continue
    if sql.startswith("SELECT 'PB59-END-"):
        print(sql[len("SELECT '"):-1], flush=True)
    elif sql == "SELECT CONNECTION_ID(), @@autocommit":
        print(f"{os.getpid()}\t1", flush=True)
    elif sql.startswith("FAIL "):
        print(f"ERROR {sql.split()[1]} (HY000) at line 1: password 'hunter2' table changed", file=sys.stderr, flush=True)
    elif sql == "HANG":
        time.sleep(3600)
    elif sql == "ROWS":
        print("1\t100\n2\tWaiting for table metadata lock", flush=True)
