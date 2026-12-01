#!/usr/bin/env python3
"""A4/A5 peer-credential record for the disposable instance (#80 7277122950). NOT RUN; owner approval required.

    PB59_NATIVE_APPROVAL=owner-approved:<id> python3 -I peercred.py <ROOT>/run/mysqld.sock > <private>/peer.json

It connects an AF_UNIX stream socket and reads SO_PEERCRED immediately, before reading the server greeting and
before sending any byte. It then records the peer's /proc start time and executable, and closes. No credential is
offered, so this is the pre-credential half of A5. The record matches EvaluatePeer's PeerRecord fields
(uid, pid, startTime, executable); a fact that can't be read is null, which is Unknown, never a pass.

The record proves who listened at that moment, nothing more: a later connection can reach a different peer. It is
evidence for one run, not continuous trust.
"""
import json
import os
import re
import socket
import struct
import sys
import time


def proc_facts(pid):
    try:
        with open(f"/proc/{pid}/stat", encoding="ascii") as handle:
            stat = handle.read()
        start = int(stat[stat.rindex(")") + 2:].split()[19])   # field 22 overall
    except (OSError, ValueError, IndexError):
        start = None
    try:
        exe = os.readlink(f"/proc/{pid}/exe")
    except OSError:
        exe = None
    return start, exe


def main():
    if not re.fullmatch(r"owner-approved:[0-9]{6,20}", os.environ.get("PB59_NATIVE_APPROVAL", "")):
        sys.exit("refused: no owner approval token")
    path = sys.argv[1] if len(sys.argv) == 2 else ""
    if not re.fullmatch(r"/[^\0]*/pb59-mysql\.[A-Za-z0-9]{10}/run/mysqld\.sock", path):
        sys.exit("refused: socket is not inside a generated pb59-mysql tree")
    record = {"socket": path, "collected_monotonic": time.monotonic(), "uid": None, "pid": None, "gid": None,
              "startTime": None, "executable": None, "bytes_sent": 0}
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(5)
        sock.connect(path)
        pid, uid, gid = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED,
                                                            struct.calcsize("3i")))
        record.update(pid=pid, uid=uid, gid=gid)
        record["startTime"], record["executable"] = proc_facts(pid)
    json.dump(record, sys.stdout, indent=1)
    print()


if __name__ == "__main__":
    main()
