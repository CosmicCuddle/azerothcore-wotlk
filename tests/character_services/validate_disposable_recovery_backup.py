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
assert subprocess.check_output(["git", "-C", str(naxx), "rev-parse", "HEAD"], text=True).strip() == "3ce4f4c8392c351fd796892527e28bd6f12187bd"
ddl = (naxx / "docs/alt-progression-schema-review/character_schema_candidate.sql").read_text()
names = re.findall(r"^CREATE TABLE (\w+) \(", ddl, re.M)
assert len(names) == len(set(names)) == 27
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
-- Suspended trust realm; three independent synthetic occurrence histories.
-- These are schema/backup fixtures, not a native producer or valid
-- IPSI1/IPAI1 recovery request. Never treat these bytes as provenance.
INSERT INTO ip_alt_trust_scope(scope_kind,scope_id,account_id,state,revision,natural_revision,allocation_domain,audit_id,reason,changed_at)
VALUES (0,1,0,0,5,0,91,0x0041FF,'backup-fixture',1800000010),
       (1,801,801,1,1,0,NULL,'backup-account','backup-fixture',1800000000),
       (2,24001,801,0,2,5,NULL,'backup-held','backup-fixture',1800000010),
       (2,24002,801,0,2,1,NULL,'backup-paid','backup-fixture',1800000010);
INSERT INTO ip_alt_trust_generation(generation,character_guid,account_id,policy_version,baseline_version,baseline,commission_audit,commissioned_at,state,revision)
VALUES (501,24001,801,1,1,0x0042FF,'backup-generation-a',1800000000,1,1),
       (502,24002,801,1,1,0x0043FF,'backup-generation-b',1800000000,1,1);
INSERT INTO ip_alt_trusted_occurrence(sequence_id,allocation_domain,request_key,policy_version,stage,event_kind,event_id,canonical_route,canonical_start,realm_revision,started_at,state,revision,terminal_at,completion_proof,invalidate_audit)
VALUES (601,91,'backup-settled',1,7,0,351019,1,0x0044FF,4,1800000001,1,2,1800000002,0x0045FF,NULL),
       (602,91,'backup-aborted',1,5,1,108744,108744,0x0046FF,4,1800000001,2,2,1800000011,NULL,0x0047FF),
       (603,91,'backup-unresolved',1,5,1,108744,108744,0x0048FF,4,1800000003,0,1,NULL,NULL,NULL);
INSERT INTO ip_alt_trusted_attempt(attempt_id,character_guid,account_id,generation,policy_version,allocation_domain,occurrence_sequence,stage,event_kind,event_id,preparation_epoch,generation_revision,realm_revision,account_revision,character_revision,fresh_start,started_at,state,revision,credit_proof,credited_at,terminal_at,invalidate_audit)
VALUES (701,24001,801,501,1,91,601,7,0,351019,9999,1,4,1,1,0x0049FF,1800000001,2,3,0x004AFF,1800000002,1800000003,NULL),
       (702,24002,801,502,1,91,602,5,1,108744,9999,1,4,1,1,0x004BFF,1800000001,3,2,NULL,NULL,1800000011,0x0047FF),
       (703,24002,801,502,1,91,603,5,1,108744,9999,1,4,1,1,0x004CFF,1800000003,0,1,NULL,NULL,NULL,NULL);
INSERT INTO ip_alt_natural_authority(character_guid,account_id,generation,revision,revoked,revoked_at,revoke_audit)
VALUES (24001,801,501,5,1,1800000010,0x004DFF);
INSERT INTO ip_alt_natural_event(character_guid,account_id,generation,ordinal,stage,event_kind,event_id,origin_version,origin_key,observed_at,attempt_id,allocation_domain,occurrence_sequence)
VALUES (24001,801,501,1,7,0,351019,1,UNHEX(CONCAT('49504E31',LPAD(HEX(91),16,'0'),LPAD(HEX(601),16,'0'),'0007',LPAD(HEX(351019),8,'0'))),1800000002,701,91,601);
INSERT INTO ip_alt_allocation_intent(allocation_domain,request_key,canonical_start,character_guid,account_id,preparation_epoch,intent_payload,state,occurrence_sequence,attempt_id,recovery_at,recovery_audit)
VALUES (91,'backup-aborted',0x0046FF,24002,801,9999,0x495041493100FF,2,602,702,1800000011,0x0047FF),
       (91,'backup-unresolved',0x0048FF,24002,801,9999,0x495041493100FE,0,NULL,NULL,NULL,NULL),
       (90,'backup-original-ack',0x004EFF,24001,801,9998,0x495041493100FD,1,999,999,NULL,NULL);
INSERT INTO ip_alt_settlement_intent(allocation_domain,attempt_id,occurrence_sequence,character_guid,account_id,preparation_epoch,request_key,canonical_start,intent_payload,state,recovery_at,recovery_audit)
VALUES (91,701,601,24001,801,9999,'backup-settled',0x0044FF,0x495053493100FF,2,1800000009,0x004FFF),
       (90,998,998,24002,800,9998,'backup-old-domain',0x0050FF,0x495053493100FE,0,NULL,NULL),
       (90,997,997,24001,801,9998,'backup-original-ack',0x0051FF,0x495053493100FD,1,NULL,NULL);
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
               " AND EXISTS(SELECT 1 FROM ip_alt_natural_event WHERE character_guid=24001 AND generation=501 AND ordinal=1 AND attempt_id=701 AND HEX(origin_key)=CONCAT('49504E31',LPAD(HEX(91),16,'0'),LPAD(HEX(601),16,'0'),'0007',LPAD(HEX(351019),8,'0')))"
               " AND EXISTS(SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=0 AND state=0 AND allocation_domain=91 AND revision=5)"
               " AND EXISTS(SELECT 1 FROM ip_alt_trusted_occurrence WHERE sequence_id=602 AND state=2 AND HEX(invalidate_audit)='0047FF')"
               " AND EXISTS(SELECT 1 FROM ip_alt_trusted_attempt WHERE attempt_id=702 AND state=3 AND HEX(invalidate_audit)='0047FF')"
               " AND EXISTS(SELECT 1 FROM ip_alt_allocation_intent WHERE state=2 AND attempt_id=702 AND recovery_at=1800000011 AND HEX(recovery_audit)='0047FF' AND HEX(intent_payload)='495041493100FF')"
               " AND EXISTS(SELECT 1 FROM ip_alt_allocation_intent WHERE state=0 AND occurrence_sequence IS NULL AND attempt_id IS NULL AND HEX(intent_payload)='495041493100FE')"
               " AND EXISTS(SELECT 1 FROM ip_alt_allocation_intent WHERE state=1 AND allocation_domain=90 AND recovery_audit IS NULL)"
               " AND EXISTS(SELECT 1 FROM ip_alt_settlement_intent WHERE state=2 AND attempt_id=701 AND recovery_at=1800000009 AND HEX(recovery_audit)='004FFF' AND HEX(intent_payload)='495053493100FF')"
               " AND EXISTS(SELECT 1 FROM ip_alt_settlement_intent WHERE state=0 AND allocation_domain=90 AND account_id=800 AND character_guid=24002 AND HEX(intent_payload)='495053493100FE')"
               " AND EXISTS(SELECT 1 FROM ip_alt_settlement_intent WHERE state=1 AND allocation_domain=90 AND recovery_audit IS NULL)"
               " AND (SELECT COUNT(*) FROM ip_alt_allocation_intent)=3"
               " AND (SELECT COUNT(*) FROM ip_alt_settlement_intent)=3,1,0)", schema) == "1"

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
    assert dump(restored) == original
    # Loss or mutation of retained binary evidence must also be detected.
    sql("UPDATE ip_alt_allocation_intent SET intent_payload=0x49504149310000 WHERE state=0", restored)
    assert dump(restored) != original and dump(source) == original
    sql("UPDATE ip_alt_allocation_intent SET intent_payload=0x495041493100FE WHERE state=0", restored)
    sql("UPDATE ip_alt_settlement_intent SET recovery_audit=0x0052FF WHERE state=2", restored)
    assert dump(restored) != original and dump(source) == original
    sql("UPDATE ip_alt_settlement_intent SET recovery_audit=0x004FFF WHERE state=2", restored)
    verify(restored)
    assert dump(restored) == original
print("PASS synthetic 31-table backup/restore: exact schema and bytes, held unpaid and paid history, retained intents and audited dispositions preserved; changed clone detected; source unchanged", flush=True)
print("No real character/account/module backups, cross-database restore or operational access proven", flush=True)
