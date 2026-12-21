#!/usr/bin/env python3
"""Bounded updated-auth diagnostic only; no server, owner data or release proof."""
import difflib
import hashlib
import os
import pathlib
import secrets
import subprocess
import tempfile
from csa_auth_restore_equivalence import canonical_lines, verified_metadata

def main():
    assert __debug__
    assert os.environ.get("GITHUB_ACTIONS") == "true"
    assert os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted"
    assert os.environ.get("GITHUB_REPOSITORY") == "CosmicCuddle/azerothcore-wotlk"
    assert os.environ.get("GITHUB_REF") == "refs/heads/test/alt-progression-disposable-mysql-20261216"
    assert os.environ.get("CSA_AUTH_DIAGNOSTIC") == "1"
    workspace = pathlib.Path(os.environ["GITHUB_WORKSPACE"]).resolve()
    assert pathlib.Path(__file__).resolve() == workspace / "control/tests/character_services/ci_disposable_auth_restore_diagnostic.py"
    core = workspace / "core"
    assert subprocess.check_output(["git", "-C", str(core), "rev-parse", "HEAD"], text=True).strip() == "05a321b17853b0f64bc18e7b818eacd6b4a7c372"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("AC_", "MYSQL_"))}
    subprocess.run(["sudo", "systemctl", "start", "mysql"], check=True)
    root = ["sudo", "mysql", "--no-defaults", "--protocol=socket", "--socket=/var/run/mysqld/mysqld.sock", "-uroot"]
    if subprocess.run(root + ["-N", "-e", "SELECT 1"], capture_output=True, env=env).returncode:
        root = ["env", "MYSQL_PWD=root", "mysql", "--no-defaults", "--protocol=socket", "--socket=/var/run/mysqld/mysqld.sock", "-uroot"]
    src, dst = "csa_auth_diag_source", "csa_auth_diag_clone"
    def query(q, schema=None):
        assert schema in (None, src, dst)
        args = root + ["--batch", "--skip-column-names", "--default-character-set=utf8mb4"]
        return subprocess.run(args + ([schema] if schema else []), input=q, text=True, check=True, capture_output=True, timeout=120, env=env).stdout
    assert query("SELECT SUBSTRING_INDEX(VERSION(),'.',2)").strip() == "8.0"
    assert query("SELECT @@bind_address").strip() == "127.0.0.1"
    assert query("SELECT @@port").strip() == "3306"
    assert not query("SELECT SCHEMA_NAME FROM information_schema.SCHEMATA WHERE LOWER(SCHEMA_NAME) IN ('csa_auth_diag_source','csa_auth_diag_clone')").strip()
    assert not query("SELECT User FROM mysql.user WHERE User='csa_auth_diag_clone'").strip()
    query("CREATE DATABASE "+src+" CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci; CREATE DATABASE "+dst+" CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci")
    files = sorted((core / "data/sql/base/db_auth").glob("*.sql"))
    assert len(files) == 22
    # Exact pinned base files before pending update reproduction; no live startup.
    for file in files:
        with file.open("rb") as f:
            subprocess.run(root + ["--default-character-set=utf8mb4", src], stdin=f, check=True, capture_output=True, timeout=120, env=env)
    # Reproduce the eight unapplied auth updates on the exact baseline.
    # Seven of the 15 files are already recorded in the baseline ledger.
    updates = sorted((core / "data/sql/updates/db_auth").glob("*.sql"))
    assert len(updates) == 15
    recorded = set(query("SELECT name FROM updates", src).splitlines())
    pending = [file for file in updates if file.name not in recorded]
    assert [file.name for file in pending] == [
        "2026_07_15_00.sql","2026_07_18_00.sql","2026_07_18_01.sql",
        "2026_07_19_00.sql","2026_07_22_00.sql","2026_08_16_00.sql",
        "2026_09_27_00.sql","2026_10_15_00.sql"]
    for file in pending:
        raw = file.read_bytes()
        with file.open("rb") as f:
            subprocess.run(root + ["--default-character-set=utf8mb4", src],
                stdin=f, check=True, capture_output=True, timeout=120, env=env)
        # Deterministic synthetic ledger values; not the real dbimport timing.
        query("INSERT INTO updates(name,hash,state,timestamp,speed) VALUES ('"+
            file.name+"','"+hashlib.sha1(raw).hexdigest().upper()+"','RELEASED','2026-12-21 00:00:00',0)", src)
    assert query("SELECT COUNT(*) FROM updates",src).strip()=="24"
    assert query("SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='uptime' AND COLUMN_NAME IN ('EndTime','ShutdownType','ExitCode','ShutdownReason')",src).strip()=="4"
    assert query("SELECT DATA_TYPE FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='account' AND COLUMN_NAME='locale'",src).strip()=="varchar"
    # Reproduce the additional startup/shutdown uptime row using the exact
    # pinned LoginDatabase prepared-statement column lists. No game process.
    query("INSERT INTO uptime (realmid,starttime,uptime,revision) VALUES (1,1797811200,0,'CSA synthetic imported auth'); UPDATE uptime SET uptime=60,maxplayers=0,EndTime=1797811260,ShutdownType=1,ExitCode=0,ShutdownReason='' WHERE realmid=1 AND starttime=1797811200",src)
    print("Applied eight pending pinned auth updates and synthetic clean-shutdown uptime row",flush=True)
    query("INSERT INTO account(id,username,salt,verifier,locked,online) VALUES (801,'CSA_BACKUP_FIXTURE',UNHEX(REPEAT('11',32)),UNHEX(REPEAT('22',32)),1,0); INSERT INTO realmcharacters(realmid,acctid,numchars) VALUES (1,801,2)", src)
    query("UPDATE realmlist SET name='CSA Disposable CI',address='127.0.0.1',localAddress='127.0.0.1',port=18085 WHERE id=1", src)
    def inventory(name):
        return query("SELECT TABLE_NAME,TABLE_TYPE,ENGINE,TABLE_COLLATION FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() ORDER BY BINARY TABLE_NAME", name)
    assert len(inventory(src).splitlines()) == 22
    assert not inventory(dst)
    assert not query("SELECT TRIGGER_NAME FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA=DATABASE()", src).strip()
    assert not query("SELECT ROUTINE_NAME FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA=DATABASE()", src).strip()
    assert not query("SELECT EVENT_NAME FROM information_schema.EVENTS WHERE EVENT_SCHEMA=DATABASE()", src).strip()
    assert not query("SELECT TABLE_NAME FROM information_schema.KEY_COLUMN_USAGE WHERE TABLE_SCHEMA=DATABASE() AND REFERENCED_TABLE_SCHEMA IS NOT NULL AND REFERENCED_TABLE_SCHEMA<>TABLE_SCHEMA", src).strip()
    dumpcmd = root[:]
    dumpcmd[dumpcmd.index("mysql")] = "mysqldump"
    opts = ["--single-transaction","--skip-lock-tables","--skip-comments","--skip-dump-date","--hex-blob","--order-by-primary","--set-gtid-purged=OFF","--no-tablespaces","--skip-add-drop-table","--skip-add-locks","--skip-disable-keys","--default-character-set=utf8mb4"]
    def dump(name, single=False):
        assert name in (src, dst)
        return subprocess.run(dumpcmd + opts + (["--skip-extended-insert"] if single else []) + [name], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True, timeout=120, env=env).stdout
    def split(data):
        ddl, rows = [], []
        for line in data.splitlines(keepends=True):
            if line.startswith(b"INSERT INTO "):
                assert line.endswith(b";\n")
                rows.append(line)
            else:
                ddl.append(line)
        return ddl, sorted(rows)
    original = dump(src)
    password = secrets.token_hex(24)
    print("::add-mask::"+password, flush=True)
    query("CREATE USER 'csa_auth_diag_clone'@'127.0.0.1' IDENTIFIED BY '"+password+"'; GRANT ALL PRIVILEGES ON "+dst+".* TO 'csa_auth_diag_clone'@'127.0.0.1'")
    cmd = ["mysql","--no-defaults","--protocol=tcp","--host=127.0.0.1","--port=3306","--user=csa_auth_diag_clone","--default-character-set=utf8mb4"]
    local = dict(env, MYSQL_PWD=password)
    assert subprocess.run(cmd+[src,"-e","SELECT 1"], capture_output=True, env=local).returncode != 0
    subprocess.run(cmd+[dst], input=original, capture_output=True, check=True, timeout=120, env=local)
    assert inventory(src) == inventory(dst)
    restored = dump(dst)
    old_ddl, old_rows = split(dump(src, True))
    new_ddl, new_rows = split(dump(dst, True))
    print("UPDATED AUTH ONLY: raw equality", original == restored, "non-INSERT equality", old_ddl == new_ddl, "row count", len(old_rows), len(new_rows), "row equality", old_rows == new_rows, flush=True)
    # Only synthetic pinned baseline structural dump lines (not row data,
    # passwords or actual owner schemas) are reported, with a fixed bound.
    if old_ddl != new_ddl:
        delta = list(difflib.unified_diff(
            [l.decode("utf-8", "backslashreplace").rstrip("\n") for l in old_ddl],
            [l.decode("utf-8", "backslashreplace").rstrip("\n") for l in new_ddl],
            fromfile="source-non-insert", tofile="clone-non-insert", n=2))
        print("Non-INSERT delta, first 80 lines:", flush=True)
        for line in delta[:80]:
            print(line[:500], flush=True)
        print("Total delta lines:", len(delta), flush=True)
    tables = [line.split("\t")[0] for line in inventory(src).splitlines()]
    differing = []
    for table in tables:
        assert table.replace("_", "").isalnum()
        a = query("SHOW CREATE TABLE "+table, src)
        b = query("SHOW CREATE TABLE "+table, dst)
        if a != b:
            differing.append(table)
            print("SHOW CREATE mismatch:", table, flush=True)
            for line in list(difflib.unified_diff(a.splitlines(), b.splitlines(), n=0))[:10]:
                print(line[:500], flush=True)
    print("Differing SHOW CREATE tables:", differing, flush=True)
    assert len(old_rows) == len(new_rows) == 1356 and old_rows == new_rows, "Updated-auth row mismatch"
    assert dump(src) == original, "Updated-auth source changed"
    # This is diagnostic completion, not recovery acceptance. A structural
    # mismatch remains explicitly failed regardless of matching row data.
    # Strict exception only for the two proven MySQL spelling differences.
    assert set(differing) == {"account", "uptime"}, "Unexpected structural differences"
    assert verified_metadata(query, src, dst), "Effective auth metadata differs"
    assert list(canonical_lines(old_ddl)) == list(canonical_lines(new_ddl)), "Other DDL differences"
    print("PASS 1356-row updated auth restore: exact data, independently verified effective charset/collation, only two reviewed DDL spelling differences", flush=True)
    # Real clone-only negative controls. Never alter the source.
    query("ALTER TABLE account MODIFY locale varchar(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT 'enGB'", dst)
    assert not verified_metadata(query, src, dst), "Changed default accepted"
    query("ALTER TABLE account MODIFY locale varchar(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL DEFAULT 'enUS'", dst)
    assert not verified_metadata(query, src, dst), "Changed collation accepted"
    query("ALTER TABLE account MODIFY locale varchar(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT 'enUS'", dst)
    assert verified_metadata(query, src, dst)
    query("ALTER TABLE uptime ADD COLUMN fixture_extra INT NULL", dst)
    changed_ddl, changed_rows = split(dump(dst, True))
    assert list(canonical_lines(old_ddl)) != list(canonical_lines(changed_ddl)), "Unrelated DDL change accepted"
    query("ALTER TABLE uptime DROP COLUMN fixture_extra", dst)
    query("UPDATE account SET locale='enGB' WHERE id=801", dst)
    changed_ddl, changed_rows = split(dump(dst, True))
    assert changed_rows != old_rows, "Changed data accepted"
    assert dump(src) == original, "Source changed during negative controls"
    print("PASS clone-only default, collation, unrelated schema and data changes refused; source unchanged; no full realm recovery claim", flush=True)

if __name__ == "__main__":
    main()
