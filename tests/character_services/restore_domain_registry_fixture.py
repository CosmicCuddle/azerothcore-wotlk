# CosmicCuddle: disposable external domain-register rehearsal, NOT an operator tool.
# The simulated restored DB remembers 91; external history remembers 92.
import fcntl
import json
import os
from pathlib import Path
import sys
import tempfile

MAX_DOMAIN = (1 << 64) - 1

def read_records(stream):
    stream.seek(0)
    records = {}
    audits = set()
    last = 0
    for line in stream:
        if not line.endswith("\n"):
            raise ValueError("incomplete external record")
        row = json.loads(line)
        if (not isinstance(row, dict) or set(row) != {"domain", "audit"}
                or type(row["domain"]) is not int or not last < row["domain"] <= MAX_DOMAIN
                or not isinstance(row["audit"], str) or not row["audit"]
                or len(row["audit"].encode()) > 128 or row["audit"] in audits):
            raise ValueError("invalid external register")
        last = row["domain"]
        records[last] = row["audit"]
        audits.add(row["audit"])
    if not records:
        raise ValueError("missing history; cannot assume a new realm")
    return records

def reserve(path, restored_domain, candidate, audit):
    # Existing file only. Missing/corrupt registry fails closed.
    fd = os.open(path, os.O_RDWR | os.O_APPEND | os.O_NOFOLLOW)
    with os.fdopen(fd, "r+", encoding="utf-8") as stream:
        fcntl.flock(stream.fileno(), fcntl.LOCK_EX)
        rows = read_records(stream)
        if (restored_domain not in rows or type(candidate) is not int
                or not max(rows) < candidate <= MAX_DOMAIN
                or not audit or len(audit.encode()) > 128 or audit in rows.values()):
            raise ValueError("unknown restored domain or reused reservation")
        stream.seek(0, os.SEEK_END)
        stream.write(json.dumps({"domain": candidate, "audit": audit}, separators=(",", ":")) + "\n")
        stream.flush()
        os.fsync(stream.fileno())
        if read_records(stream).get(candidate) != audit:
            raise ValueError("reservation readback uncertain")
    return candidate

def refuse(fn):
    try:
        fn()
    except (ValueError, OSError):
        return
    raise AssertionError("expected refusal")

def main():
    if (os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted"
            or os.environ.get("GITHUB_REPOSITORY") != "CosmicCuddle/azerothcore-wotlk"
            or os.environ.get("GITHUB_REF") != "refs/heads/test/alt-progression-disposable-mysql-20261216"):
        return 2
    root = Path(tempfile.mkdtemp(prefix="synthetic-domain-register-", dir=os.environ["RUNNER_TEMP"]))
    registry = root / "domains.jsonl"
    # Explicit synthetic seed, never infer history from database max.
    with registry.open("x", encoding="utf-8") as stream:
        os.fchmod(stream.fileno(), 0o600)
        stream.write('{"domain":91,"audit":"fixture-original"}\n{"domain":92,"audit":"fixture-after-backup"}\n')
        stream.flush()
        os.fsync(stream.fileno())
    dirfd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(dirfd)
    finally:
        os.close(dirfd)
    refuse(lambda: reserve(registry, 91, 92, "reused-after-restore"))
    refuse(lambda: reserve(registry, 90, 93, "unknown-restore"))
    refuse(lambda: reserve(root / "missing.jsonl", 91, 93, "missing-registry"))
    bad = root / "corrupt.jsonl"
    bad.write_text('{"domain":91,"audit":"torn"}', encoding="utf-8")
    refuse(lambda: reserve(bad, 91, 93, "corrupt-registry"))
    assert reserve(registry, 91, 93, "fixture-domain-93") == 93
    # Reopen from disk; simulates retry with the same restored DB, or
    # uncertainty after external reservation but before DB acknowledgement.
    refuse(lambda: reserve(registry, 91, 93, "retry-after-uncertainty"))
    refuse(lambda: reserve(registry, 91, 94, "fixture-domain-93"))
    with registry.open(encoding="utf-8") as stream:
        assert read_records(stream) == {91: "fixture-original", 92: "fixture-after-backup", 93: "fixture-domain-93"}
    print("PASS independent durable synthetic domain register: restored old DB cannot reuse reserved domain", file=sys.stderr)
    print(93)
    return 0

if __name__ == "__main__":
    sys.exit(main())
