#!/usr/bin/env python3
"""CosmicCuddle: synthetic character database backup/restore rehearsal only.
Not a production backup tool, recovery executor or cross-database guarantee.
"""
import hashlib
import os
import pathlib
import re
import subprocess
import tempfile

assert os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted"
assert os.environ.get("GITHUB_REPOSITORY") == "CosmicCuddle/azerothcore-wotlk"
assert os.environ.get("GITHUB_REF") == "refs/heads/test/alt-progression-disposable-mysql-20261216"
workspace = pathlib.Path(os.environ["GITHUB_WORKSPACE"]).resolve()
core = workspace / "core"
naxx = workspace / "naxx"
assert pathlib.Path(__file__).resolve() == core / "tests/character_services/validate_disposable_recovery_backup.py"
assert subprocess.check_output(["git", "-C", str(naxx), "rev-parse", "HEAD"], text=True).strip() == "78105b65a8e615141b7a1ac739b6cb514162a72d"
ddl = (naxx / "docs/alt-progression-schema-review/character_schema_candidate.sql").read_text()
names = re.findall(r"^CREATE TABLE (\w+) \(", ddl, re.M)
assert len(names) == len(set(names)) == 21
base = ("characters", "character_settings", "character_queststatus", "character_queststatus_rewarded")
source, restored = "ip_recovery_backup_source", "ip_recovery_backup_restored"
subprocess.run(["sudo", "systemctl", "start", "mysql"], check=True)
socket = ["--no-defaults", "--protocol=socket", "--socket=/var/run/mysqld/mysqld.sock", "-uroot"]
prefix = ["sudo"]
if subprocess.run(prefix + ["mysql"] + socket + ["-N", "-e", "SELECT 1"], capture_output=True).returncode:
    prefix = ["env", "MYSQL_PWD=root"]

def sql(query, schema=None):
    cmd = prefix + ["mysql"] + socket + ["--batch", "--skip-column-names", "--default-character-set=utf8mb4"]
    if schema:
        assert schema in (source, restored)
        cmd.append(schema)
    return subprocess.run(cmd, input=query, text=True, capture_output=True, check=True, timeout=90).stdout.strip()

assert sql("SELECT SUBSTRING_INDEX(VERSION(),'.',2)") == "8.0"
assert sql("SELECT @@bind_address") == "127.0.0.1"
assert sql("SELECT @@SESSION.foreign_key_checks") == "1"
for schema in (source, restored):
    assert sql("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME='" + schema + "'") == "0"
    sql("CREATE DATABASE " + schema + " CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci")
    assert sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()", schema) == "0"
for name in base:
    sql((core / "data/sql/base/db_characters" / (name + ".sql")).read_text(), source)
sql(ddl, source)
# Fixed synthetic rows only. A retained unpaid reservation and an unrelated
# paid Vanilla step history coexist with independent/revoked authority.
sql("""
START TRANSACTION;
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId,online)
VALUES (24001,801,'BackupHeld',1,1,0,60,40000000,'',0,0),
       (24002,801,'BackupPaid',1,1,0,60,8500000,'',0,0);
INSERT INTO character_settings(guid,source,data) VALUES
(24001,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(24002,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(24002,'backup_unrelated','keep exact unrelated bytes ');
INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES (24001,66007,1),(24002,66001,1);
INSERT INTO ip_alt_reference VALUES (24002,1,24001,2);
INSERT INTO ip_alt_operation(operation_id,buyer_guid,buyer_account,session_epoch,service,start_stage,target_stage,ceiling_stage,
reference_guid,reference_revision,state_revision,policy_revision,charge_copper,before_money,before_rewarded_mask,
before_purchased_mask,before_travel_operation,before_expansion_raw,purchase_epoch) VALUES
(9901,24001,801,9999,3,7,7,0,0,0,1,1,25000000,40000000,64,0,0,0x30203020302031203020302030203020,1800000000),
(9902,24002,801,9999,1,0,1,7,24001,2,1,1,1500000,10000000,0,0,0,0x30203020302031203020302030203020,1800000001);
INSERT INTO ip_alt_active_operation VALUES (24001,9901);
INSERT INTO ip_alt_managed_assertion VALUES (9901,59,1);
INSERT INTO ip_alt_resolution VALUES (9902,24002,1,1,9999,0x000000000000270F00000000000026AE);
INSERT INTO ip_alt_purchased_milestone VALUES (24002,1,9902);
INSERT INTO ip_alt_legacy_authorization VALUES (24001,801,7,1,0x0041FF,3,1800000000,0);
INSERT INTO ip_alt_natural_authority VALUES (24001,801,5,1);
INSERT INTO ip_alt_natural_event VALUES (24001,801,1,7,0,351019,1,0x0042FF,1800000000);
INSERT INTO ip_alt_event_observation VALUES (24002,801,1,0,11502,1800000001);
COMMIT;
""", source)

def verify(schema):
    listed = sql("SELECT TABLE_NAME,ENGINE FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()", schema)
    assert {tuple(r.split("\t")) for r in listed.splitlines()} == {(n,"InnoDB") for n in (*base,*names)}
    assert sql("SELECT IF(EXISTS(SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=24001 AND operation_id=9901)"
               " AND EXISTS(SELECT 1 FROM characters WHERE guid=24001 AND account=801 AND money=40000000)"
               " AND NOT EXISTS(SELECT 1 FROM ip_alt_resolution WHERE operation_id=9901)"
               " AND EXISTS(SELECT 1 FROM ip_alt_managed_assertion WHERE operation_id=9901 AND phase=59 AND ok=1)"
               " AND EXISTS(SELECT 1 FROM characters WHERE guid=24002 AND money=8500000)"
               " AND EXISTS(SELECT 1 FROM ip_alt_purchased_milestone WHERE buyer_guid=24002 AND stage=1 AND operation_id=9902)"
               " AND EXISTS(SELECT 1 FROM ip_alt_resolution WHERE operation_id=9902 AND outcome=1)"
               " AND EXISTS(SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid=24001 AND revision=3 AND revoked=0 AND HEX(audit_reference)='0041FF')"
               " AND EXISTS(SELECT 1 FROM ip_alt_natural_authority WHERE character_guid=24001 AND revision=5 AND revoked=1)"
               " AND EXISTS(SELECT 1 FROM ip_alt_natural_event WHERE character_guid=24001 AND ordinal=1 AND HEX(origin_key)='0042FF'),1,0)", schema) == "1"

def dump(schema):
    assert schema in (source, restored)
    return subprocess.check_output(prefix + ["mysqldump"] + socket + [
        "--single-transaction","--skip-lock-tables","--skip-comments","--skip-dump-date",
        "--hex-blob","--order-by-primary","--set-gtid-purged=OFF","--no-tablespaces",
        "--skip-add-drop-table","--skip-add-locks","--skip-disable-keys","--skip-extended-insert",
        "--default-character-set=utf8mb4",schema], timeout=90)

verify(source)
original = dump(source)
assert len(original) > 1000 and b"9901" in original
# Restore exclusively into the empty synthetic target, not source.
with tempfile.TemporaryDirectory(prefix="csa-backup-", dir=os.environ["RUNNER_TEMP"]) as tmp:
    backup = pathlib.Path(tmp) / "synthetic.sql"
    backup.write_bytes(original)
    backup.chmod(0o600)
    digest = hashlib.sha256(original).hexdigest()
    assert hashlib.sha256(backup.read_bytes()).hexdigest() == digest
    assert sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()", restored) == "0"
    sql(backup.read_text(encoding="utf-8"), restored)
    verify(restored)
    assert dump(restored) == original, "schema/data dump differs after restore"
    # Negative control: a change only in the restored clone must be detected.
    sql("UPDATE characters SET money=39999999 WHERE guid=24001", restored)
    assert dump(restored) != original
    assert dump(source) == original
    sql("UPDATE characters SET money=40000000 WHERE guid=24001", restored)
    verify(restored)
    assert dump(restored) == original
print("PASS synthetic 25-table backup/restore: exact schema and bytes, held unpaid and paid history preserved; changed clone detected; source unchanged", flush=True)
print("No real character/account/module backups, cross-database restore or operational access proven", flush=True)
