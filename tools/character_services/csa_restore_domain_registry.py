#!/usr/bin/env python3
"""Candidate external allocation-domain register, independent of the realm DB.

No DB access, initialization, repair, rotation or resume. A trusted operator
must supply the last independently retained digest; never derive it from a
restored copy. Deployment and real operator use require separate approval.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys

MAX_DOMAIN = (1 << 64) - 1
MAX_BYTES = 1024 * 1024

def audit_valid(value):
    return (isinstance(value, str) and 0 < len(value.encode("utf-8")) <= 128
            and all(ord(c) >= 32 and ord(c) != 127 for c in value))

def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate record field")
        result[key] = value
    return result

def parse(raw):
    if not raw or len(raw) > MAX_BYTES or not raw.endswith(b"\n"):
        raise ValueError("missing, oversized or incomplete external register")
    rows = {}
    audits = set()
    last = 0
    for line in raw[:-1].split(b"\n"):
        record = json.loads(line.decode("utf-8"), object_pairs_hook=unique_object)
        if (not isinstance(record, dict) or set(record) != {"domain", "audit"}
                or type(record["domain"]) is not int
                or not last < record["domain"] <= MAX_DOMAIN
                or not audit_valid(record["audit"]) or record["audit"] in audits):
            raise ValueError("invalid external register")
        last = record["domain"]
        rows[last] = record["audit"]
        audits.add(record["audit"])
    return rows

def digest(raw):
    return hashlib.sha256(raw).hexdigest()

def read_raw(fd):
    os.lseek(fd, 0, os.SEEK_SET)
    chunks = []
    remaining = MAX_BYTES + 1
    while remaining:
        part = os.read(fd, min(65536, remaining))
        if not part:
            break
        chunks.append(part)
        remaining -= len(part)
    raw = b"".join(chunks)
    if len(raw) > MAX_BYTES:
        raise ValueError("registry size limit")
    return raw

def validate_file(info):
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
            or stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1):
        raise ValueError("registry must be an operator-owned private regular file")

def transaction(path, expected, *, restored=None, candidate=None, audit=None):
    """Return verified head digest and latest domain; optionally reserve once.

    No retries on failure. An attempted append with unknown result requires
    independent inspection and a new reviewed decision, not a second append.
    The caller must separately preserve the returned digest outside restored DBs.
    """
    if not isinstance(expected, str) or not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise ValueError("independent expected SHA-256 required")
    path = Path(path)
    if not path.is_absolute() or path.resolve(strict=True) != path:
        raise ValueError("absolute canonical existing registry path required")
    writing = any(value is not None for value in (restored, candidate, audit))
    directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        di = os.fstat(directory)
        if di.st_uid != os.geteuid() or stat.S_IMODE(di.st_mode) & 0o077:
            raise ValueError("registry directory must be private and operator-owned")
        flags = (os.O_RDWR | os.O_APPEND if writing else os.O_RDONLY)
        fd = os.open(path.name, flags | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
        try:
            validate_file(os.fstat(fd))
            fcntl.flock(fd, (fcntl.LOCK_EX if writing else fcntl.LOCK_SH) | fcntl.LOCK_NB)
            def same_file():
                current = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
                opened = os.fstat(fd)
                validate_file(current)
                validate_file(opened)
                if (current.st_dev, current.st_ino) != (opened.st_dev, opened.st_ino):
                    raise ValueError("registry replaced during operation")
                named_parent = os.stat(path.parent, follow_symlinks=False)
                if (named_parent.st_dev, named_parent.st_ino) != (di.st_dev, di.st_ino):
                    raise ValueError("registry directory replaced")
            same_file()
            raw = read_raw(fd)
            rows = parse(raw)
            if digest(raw) != expected:
                raise ValueError("independent registry digest mismatch; stop")
            latest = max(rows)
            if not writing:
                same_file()
                return {"latest": latest, "sha256": expected}
            if (type(restored) is not int or restored not in rows
                    or type(candidate) is not int or not latest < candidate <= MAX_DOMAIN
                    or not audit_valid(audit) or audit in rows.values()):
                raise ValueError("unknown restored domain or reused reservation")
            addition = (json.dumps({"domain": candidate, "audit": audit},
                                   separators=(",", ":"), ensure_ascii=True) + "\n").encode("utf-8")
            desired = raw + addition
            if len(desired) > MAX_BYTES:
                raise ValueError("registry size limit; no append")
            same_file()
            # Single append; partial write is an uncertain reservation, never retry.
            if os.write(fd, addition) != len(addition):
                raise OSError("partial registry append; stop")
            os.fsync(fd)
            os.fsync(directory)
            same_file()
            if read_raw(fd) != desired or parse(desired).get(candidate) != audit:
                raise ValueError("registry readback uncertain; stop")
            return {"latest": candidate, "sha256": digest(desired)}
        finally:
            os.close(fd)
    finally:
        os.close(directory)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("registry")
    parser.add_argument("--expected-sha256", required=True)
    sub = parser.add_subparsers(dest="action", required=True)
    sub.add_parser("inspect")
    reserve = sub.add_parser("reserve")
    reserve.add_argument("--restored", type=int, required=True)
    reserve.add_argument("--candidate", type=int, required=True)
    reserve.add_argument("--audit", required=True)
    args = parser.parse_args()
    try:
        options = (dict(restored=args.restored, candidate=args.candidate, audit=args.audit)
                   if args.action == "reserve" else {})
        result = transaction(args.registry, args.expected_sha256, **options)
    except (OSError, ValueError) as exc:
        print("REFUSED OR UNCERTAIN: " + str(exc), file=sys.stderr)
        return 2
    print(json.dumps(result, sort_keys=True))
    return 0

if __name__ == "__main__":
    sys.exit(main())
