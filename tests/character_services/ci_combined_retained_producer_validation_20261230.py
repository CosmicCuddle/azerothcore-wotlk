#!/usr/bin/env python3
"""One-shot hosted fixture. Never run on the owner's server or use real data."""
import hashlib
import json
import os
import pathlib
import re
import secrets
import shutil
import signal
import socket
import stat
import subprocess
import sys
import time
import zipfile

if (not __debug__ or os.environ.get("GITHUB_ACTIONS") != "true"
    or os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted"
    or os.environ.get("GITHUB_REPOSITORY") != "CosmicCuddle/azerothcore-wotlk"
    or os.environ.get("GITHUB_REF") != "refs/heads/test/alt-progression-disposable-mysql-20261216"
    or os.environ.get("CSA_DISPOSABLE_STARTUP") != "1"):
    raise SystemExit("Refuse: outside approved hosted startup fixture")
workspace = pathlib.Path(os.environ["GITHUB_WORKSPACE"]).resolve()
temp = pathlib.Path(os.environ["RUNNER_TEMP"]).resolve()
core, control, naxx = (workspace / n for n in ("core", "control", "naxx"))
assert pathlib.Path(__file__).resolve() == control / "tests/character_services/ci_combined_retained_producer_validation_20261230.py"
assert pathlib.Path.cwd().resolve() == workspace
pins = json.loads((control / "docs/combined-retained-producer-validation-20261230-pins.json").read_text())
assert pins["scope"] == "hosted combined retained producer and recovery candidate validation; checkpoint 447; separate approval required"
for repo, key in ((core,"core"),(workspace/"ip","ip"),(workspace/"cs","cs"),(workspace/"pb","pb"),(naxx,"naxx_schema"),
                  (workspace/"challenge","challenge"),(workspace/"bridge","bridge"),
                  (workspace/"dxp","dxp"),(workspace/"ixp","ixp"),(workspace/"ab","ab")):
    assert subprocess.check_output(["git","-C",str(repo),"rev-parse","HEAD"],text=True).strip() == pins[key]
# Execute the same real hosted guard, exact script/workspace, approved
# scope and all ten repository revision assertions before the expensive
# build. This branch must exit before realm creation, SQL or subprocess
# operations other than the existing read-only git revision checks.
if sys.argv[1:] == ["--preflight-only"]:
    print("PASS actual whole-item fixture scope and ten repository revisions (read-only preflight)",flush=True)
    raise SystemExit(0)
assert not sys.argv[1:], "Unexpected fixture arguments"
realm = temp / "csa-disposable-realm"
etc, data, logs = (realm / n for n in ("etc","data","logs"))
build = temp / "csa-isolated-worldserver-link"
archive = temp / "csa-baseline-data.zip"
assert not realm.exists() and not realm.is_symlink()
assert not (temp/"csa-never-install").exists()
assert archive.is_file() and not archive.is_symlink()
with archive.open("rb") as f:
    assert hashlib.file_digest(f,"sha256").hexdigest() == pins["data"]["sha256"]
data.mkdir(parents=True)
with zipfile.ZipFile(archive) as z:
    for info in z.infolist():
        name = pathlib.PurePosixPath(info.filename)
        assert not name.is_absolute() and ".." not in name.parts and "\\" not in info.filename
        assert not stat.S_ISLNK(info.external_attr >> 16)
        assert (data / name).resolve().is_relative_to(data)
    z.extractall(data)
archive.unlink()
for name in ("dbc","maps","vmaps","mmaps"):
    assert (data/name).is_dir() and any((data/name).iterdir()),name
assert (data/"dbc/Map.dbc").is_file()
print("PASS pinned baseline data (not owner custom assets)",flush=True)

schemas = tuple(pins["startup"]["schemas"])
assert schemas == ("acore_auth","acore_world","acore_characters","acore_playerbots")
user = "csa_startup_ci"
password = secrets.token_hex(24)
print("::add-mask::"+password,flush=True)
env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("AC_","MYSQL_"))}
subprocess.run(["sudo","systemctl","start","mysql"],check=True)
root = ["sudo","mysql","--no-defaults","--protocol=socket","--socket=/var/run/mysqld/mysqld.sock","-uroot"]
if subprocess.run(root+["-N","-e","SELECT 1"],capture_output=True,env=env).returncode:
    root = ["env","MYSQL_PWD=root","mysql","--no-defaults","--protocol=socket","--socket=/var/run/mysqld/mysqld.sock","-uroot"]
def sql(query,schema=None,*,admin=False):
    if admin:
        args = root[:]
        localenv = env
    else:
        args = ["mysql","--no-defaults","--protocol=tcp","--host=127.0.0.1","--port=3306","--user="+user]
        localenv = dict(env,MYSQL_PWD=password)
    args += ["--batch","--skip-column-names","--default-character-set=utf8mb4"]
    if schema is not None:
        assert schema in schemas
        args.append(schema)
    res = subprocess.run(args,input=query,text=True,capture_output=True,timeout=180,env=localenv)
    if res.returncode:
        raise RuntimeError("SQL failed: "+res.stderr.replace(password,"[masked]")[-2000:])
    return res.stdout.strip()
assert sql("SELECT SUBSTRING_INDEX(VERSION(),'.',2)",admin=True) == "8.0"
assert sql("SELECT @@bind_address",admin=True) == "127.0.0.1"
assert sql("SELECT @@port",admin=True) == "3306"
assert sql("SELECT @@SESSION.foreign_key_checks",admin=True) == "1"
assert any(v in sql("SELECT @@SESSION.sql_mode",admin=True).split(",") for v in ("STRICT_TRANS_TABLES","STRICT_ALL_TABLES"))
quoted = ",".join("'"+s+"'" for s in schemas)
assert not sql("SELECT SCHEMA_NAME FROM information_schema.SCHEMATA WHERE LOWER(SCHEMA_NAME) IN ("+quoted+")",admin=True)
assert not sql("SELECT User FROM mysql.user WHERE User='"+user+"'",admin=True)
sql("CREATE USER '"+user+"'@'127.0.0.1' IDENTIFIED BY '"+password+"';\n" +
    "\n".join("CREATE DATABASE "+s+" CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci; GRANT ALL PRIVILEGES ON "+s+".* TO '"+user+"'@'127.0.0.1';" for s in schemas),admin=True)
# Schema-local privileges only; no access to owner databases or global grants.
# Broad schema grants are for disposable dbimport, NOT a production grant model.
assert sql("SELECT 1") == "1"
assert all(sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()",s) == "0" for s in schemas)
(etc/"modules").mkdir(parents=True)
logs.mkdir()
def executable(name):
    matches = [p for p in build.rglob(name) if p.is_file() and os.access(p,os.X_OK)]
    assert len(matches) == 1,matches
    return matches[0]
def config_value(value):
    return str(value) if isinstance(value,int) else '"'+str(value)+'"'
def configure(src,dest,values):
    raw = src.read_text(encoding="utf-8-sig")
    for key,value in values.items():
        pattern = r"(?m)^[ \t]*"+re.escape(key)+r"[ \t]*=.*$"
        raw,count = re.subn(pattern,lambda _:key+" = "+config_value(value),raw)
        assert count <= 1,key
        if not count:
            raw += "\n"+key+" = "+config_value(value)+"\n"
        assert re.findall(pattern,raw) == [key+" = "+config_value(value)],key
    dest.write_text(raw,encoding="utf-8")
    dest.chmod(0o600)
def diagnostic(path):
    # Only masked fixture logs; never print config/credentials.
    if path.exists():
        print(path.name+":\n"+path.read_text(errors="replace").replace(password,"[masked]")[-16000:],flush=True)
connections = {k+"DatabaseInfo":"127.0.0.1;3306;"+user+";"+password+";"+s for k,s in zip(("Login","World","Character","Playerbots"),schemas)}
common = {k:v for k,v in connections.items() if k!="PlayerbotsDatabaseInfo"}
common.update({"SourceDirectory":str(core),"LogsDir":str(logs)})
dbconf = etc/"dbimport.conf"
configure(core/"src/tools/dbimport/dbimport.conf.dist",dbconf,dict(common,**{"Updates.AutoSetup":1,"Updates.EnableDatabases":7,"Updates.AllowedModules":"all"}))
try:
    with (logs/"dbimport.stdout").open("w") as out:
        subprocess.run([str(executable("dbimport")),"-c",str(dbconf)],cwd=realm,stdout=out,stderr=subprocess.STDOUT,env=env,check=True,timeout=1800)
except BaseException:
    diagnostic(logs/"dbimport.stdout")
    raise
chars = schemas[2]
assert sql("SELECT COUNT(*) FROM characters",chars) == "0"
assert sql("SELECT COUNT(*) FROM creature_template WHERE entry=390011 AND BINARY name='Chronomancer Vezrath' AND BINARY ScriptName='character_services'",schemas[1]) == "1"
print("PASS fresh module import and exact Vezrath template",flush=True)
directory = naxx/"docs/alt-progression-schema-review"
ddl_path = directory/"character_schema_candidate.sql"
assert subprocess.check_output(["git","-C",str(naxx),"hash-object",str(ddl_path)],text=True).strip() == pins["schema_blob"]
# Exact current native save candidate supersedes only the old full-save table.
# Do not apply overlapping candidate files or create duplicate entitlement stores.
admission = core/"tests/character_services/managed_character_admission_candidate.sql"
assert subprocess.check_output(["git","-C",str(core),"hash-object",str(admission)],text=True).strip() == pins["admission_blob"]
def table_definitions(raw):
    matches = re.findall(r"^CREATE TABLE (\w+) \([\s\S]*?;\s*$",raw,re.M)
    definitions = re.finditer(r"^CREATE TABLE (\w+) \([\s\S]*?;\s*$",raw,re.M)
    result = {m.group(1):m.group(0).strip() for m in definitions}
    assert len(result)==len(matches)
    return result
old_tables = table_definitions(ddl_path.read_text())
new_tables = table_definitions(admission.read_text())
assert len(old_tables)==27 and len(new_tables)==8
assert {n for n,v in new_tables.items() if old_tables.get(n)!=v} == {"cosmic_character_full_save","cosmic_character_full_save_item"}
assert "cosmic_character_full_save_item" not in old_tables
ddl = ddl_path.read_text()
original_definition = old_tables["cosmic_character_full_save"]
assert ddl.count(original_definition)==1
ddl = ddl.replace(original_definition,new_tables["cosmic_character_full_save"]+"\n\n"+new_tables["cosmic_character_full_save_item"],1)
assert len(table_definitions(ddl))==28
assert all(table_definitions(ddl)[n]==v for n,v in old_tables.items() if n!="cosmic_character_full_save")
def statements(text):
    return [s.strip() for s in re.sub(r"^\s*--[^\n]*$","",text,flags=re.M).split(";") if s.strip()]
names = re.findall(r"^CREATE TABLE (\w+) \(",ddl,re.M)
preflight = directory/"schema_preflight.sql"
assert subprocess.check_output(["git","-C",str(naxx),"hash-object",str(preflight)],text=True).strip() == pins["preflight_blob"]
preflight_sql = preflight.read_text()
assert preflight_sql.count("'cosmic_character_full_save',")==2
preflight_sql = preflight_sql.replace("'cosmic_character_full_save',","'cosmic_character_full_save', 'cosmic_character_full_save_item',")
queries = statements(preflight_sql)
assert len(names) == len(set(names)) == len(statements(ddl)) == 28 and len(queries) == 8
assert all(s.startswith("CREATE TABLE ") and "IF NOT EXISTS" not in s for s in statements(ddl))
for i,query in enumerate(queries):
    result = sql(query,chars)
    if i in (1,2,3,4,6,7):
        assert not result,(i,result)
    elif i==0:
        assert result.split("\t")[0]==chars,result
    else:
        assert set(result.splitlines())=={"character_settings\tsource\tutf8mb4\tutf8mb4_unicode_ci","character_settings\tdata\tutf8mb4\tutf8mb4_unicode_ci"},result
sql(ddl,chars)
# Only the exact Stage 2–4 schema from the pinned Challenge module.
# No proposed production resolution5 migration, no enrolled characters.
challenge = workspace/"challenge"
challenge_tables = (
    "naxx_challenge_run", "naxx_challenge_rule", "naxx_challenge_milestone",
    "naxx_challenge_reward_claim", "naxx_challenge_hardcore_death",
    "naxx_challenge_semi_pending", "naxx_challenge_semi_pending_item",
    "naxx_challenge_cost_profile", "naxx_challenge_cost_override", "naxx_challenge_payment_attempt",
    "naxx_challenge_hardcore_recovery", "naxx_challenge_level_evidence", "naxx_challenge_raid_evidence",
)
quoted_challenge = ",".join("'"+n+"'" for n in challenge_tables)
assert not sql("SELECT TABLE_NAME FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND LOWER(TABLE_NAME) IN ("+quoted_challenge+")",chars)
for relative, digest in pins["challenge_schema"].items():
    path = challenge / relative
    assert path.resolve().is_relative_to(challenge)
    assert subprocess.check_output(["git","-C",str(challenge),"hash-object",str(path)],text=True).strip() == digest
    sql(path.read_text(),chars)
assert sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("+quoted_challenge+")",chars) == "13"
print("PASS exact 13-table Challenge schema loaded in fresh fixture only",flush=True)

# Actual native MySQL execution of the candidate's generated statements.
# Use the just-created, empty, disposable character schema only. Never
# create an account or start a realm with these synthetic rows present.
pair_tables=("cosmic_character_mixed_money","cosmic_character_mixed_money_active","cosmic_character_mixed_money_item")
pair=core/"tests/character_services/managed_mixed_money_candidate.sql"
assert subprocess.check_output(["git","-C",str(core),"hash-object",str(pair)],text=True).strip()==pins["mixed_money_schema"]
assert set(table_definitions(pair.read_text()))==set(pair_tables)
assert not sql("SELECT TABLE_NAME FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND BINARY TABLE_NAME IN ('cosmic_character_mixed_money','cosmic_character_mixed_money_active','cosmic_character_mixed_money_item')",chars)
sql(pair.read_text(),chars)
assert sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ('cosmic_character_mixed_money','cosmic_character_mixed_money_active','cosmic_character_mixed_money_item')",chars)=="3"
def generated(mode):
    result={}
    for row in subprocess.check_output([str(temp/"csa-pair-emit"),mode],text=True,timeout=10).splitlines():
        name,value=row.split("\t",1)
        result.setdefault(name,[]).append(value)
    assert set(result)=={"prepare_pre","prepare","pending","live_pending","effect","noeffect","effect_proof","noeffect_proof","live_pre","live_release","live_proof","stop_effect_pre","stop_effect","stop_effect_proof","stop_noeffect_pre","stop_noeffect","stop_noeffect_proof","startup"}
    return result
def proof(g,name,want=True):
    assert len(g[name])==1
    assert sql("SELECT IF(("+g[name][0]+"),1,0)",chars)==("1" if want else "0"),name
def tx(g,name):
    sql("START TRANSACTION;\n"+";\n".join(g[name])+";\nCOMMIT;",chars)
def rejected(g,name):
    try:
        tx(g,name)
    except RuntimeError as e:
        assert re.search(r"ERROR (1048|3819|1062) ",str(e)),str(e)
    else:
        raise AssertionError("expected strict rejection: "+name)
def state(money,phase,holds,revisions):
    assert sql("SELECT money FROM characters ORDER BY guid",chars).splitlines()==[str(x) for x in money]
    assert sql("SELECT phase FROM cosmic_character_mixed_money WHERE operation_id=101",chars)==str(phase)
    assert sql("SELECT COUNT(*) FROM cosmic_character_mixed_money_active",chars)==str(holds)
    assert sql("SELECT revision FROM cosmic_character_owner_active ORDER BY guid",chars).splitlines()==[str(x) for x in revisions]
def reset(two):
    # Only the synthetic original pair and journal IDs are deleted; all
    # tables must be empty afterwards. No updater migration.
    sql("DELETE FROM cosmic_character_mixed_money_item WHERE operation_id=101; DELETE FROM character_gifts WHERE item_guid IN (600,601,602); DELETE FROM character_inventory WHERE item IN (600,601,602); DELETE FROM item_instance WHERE guid IN (600,601,602); DELETE FROM cosmic_character_mixed_money_active WHERE operation_id=101; DELETE FROM cosmic_character_mixed_money WHERE operation_id=101; DELETE FROM cosmic_character_owner_active WHERE guid IN (42,43); DELETE FROM cosmic_character_owner_epoch WHERE epoch IN (5,6); DELETE FROM characters WHERE guid IN (42,43);",chars)
    for name in (*pair_tables,"characters","cosmic_character_owner_active","cosmic_character_owner_epoch","character_inventory","item_instance","character_gifts"):
        assert sql("SELECT COUNT(*) FROM "+name,chars)=="0",name
    sql("INSERT INTO characters(guid,account,name,taximask,innTriggerId,money,online) VALUES(42,1,'Fixturealpha','',0,1000,1),(43,2,'Fixturebeta','',0,400,1); INSERT INTO cosmic_character_owner_epoch(epoch,guid,account_id,claim_token) VALUES(5,42,1,UNHEX('0123456789ABCDEF0123456789ABCDEF')); INSERT INTO cosmic_character_owner_active(guid,account_id,epoch,revision) VALUES(42,1,5,3);",chars)
    if two:
        sql("INSERT INTO cosmic_character_owner_epoch(epoch,guid,account_id,claim_token) VALUES(6,43,2,UNHEX('FEDCBA9876543210FEDCBA9876543210')); INSERT INTO cosmic_character_owner_active(guid,account_id,epoch,revision) VALUES(43,2,6,4);",chars)
assert sql("SELECT COUNT(*) FROM characters",chars)=="0"
for mode in ("mixed","two"):
    two=mode=="two"; g=generated(mode)
    before=[3,4] if two else [3]; after=[4,5] if two else [4]
    reset(two)
    proof(g,"startup")
    proof(g,"prepare_pre")
    tx(g,"prepare"); proof(g,"live_pending"); proof(g,"startup",False)
    state([1000,400],0,2,before)
    proof(g,"prepare_pre",False)
    rejected(g,"prepare")
    # Wrong preimage and offline live effect both fail before a debit.
    sql("UPDATE characters SET money=1001 WHERE guid=42",chars)
    proof(g,"live_pending",False); rejected(g,"effect")
    state([1001,400],0,2,before)
    sql("UPDATE characters SET money=1000,online=0 WHERE guid=42",chars)
    proof(g,"live_pending",False); rejected(g,"effect")
    state([1000,400],0,2,before)
    sql("UPDATE characters SET online=1 WHERE guid=42",chars)
    rejected(g,"noeffect"); state([1000,400],0,2,before)
    tx(g,"effect"); proof(g,"effect_proof"); proof(g,"live_pending",False)
    state([850,550],1,2,after)
    proof(g,"live_pre"); tx(g,"live_release"); proof(g,"live_proof")
    state([850,550],4,0,after); proof(g,"startup"); proof(g,"live_pre",False)
    print("PASS native "+mode+" exact effect, rejection rollback and live release",flush=True)
    reset(two); tx(g,"prepare")
    sql("UPDATE characters SET online=0 WHERE guid IN (42,43)",chars)
    tx(g,"noeffect"); proof(g,"noeffect_proof"); proof(g,"startup",False)
    state([1000,400],2,2,after)
    proof(g,"stop_noeffect_pre"); tx(g,"stop_noeffect"); proof(g,"stop_noeffect_proof")
    state([1000,400],5,0,after); proof(g,"startup")
    reset(two); tx(g,"prepare"); tx(g,"effect")
    sql("UPDATE characters SET online=0 WHERE guid IN (42,43)",chars)
    proof(g,"stop_effect_pre"); tx(g,"stop_effect"); proof(g,"stop_effect_proof")
    state([850,550],4,0,after); proof(g,"startup")
    print("PASS native "+mode+" stopped effect/no-effect release and recovery clearance",flush=True)
# The unchanged gold-only cases above continue to run. The added item
# cases use the same imported native schema and exact generated SQL.
def seed_items():
    sql("INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,durability,playedTime,text) VALUES (600,1234,42,9,12,3,0,'-1 0 0 0 0 ',0,'0 0 0 ',-7,15,0,UNHEX('782779')),(601,1235,43,9,13,2,0,'-1 0 0 0 0 ',0,'0 0 0 ',-7,15,0,'reverse'); INSERT INTO character_inventory(guid,bag,slot,item) VALUES (42,0,23,600),(43,0,25,601);",chars)
def item_state(effect):
    expected= ["600\t43\t42", "601\t42\t43"] if effect else ["600\t42\t12", "601\t43\t13"]
    assert sql("SELECT guid,owner_guid,giftCreatorGuid FROM item_instance ORDER BY guid",chars).splitlines()==expected
    locs=["600\t43\t0\t24","601\t42\t0\t26"] if effect else ["600\t42\t0\t23","601\t43\t0\t25"]
    assert sql("SELECT item,guid,bag,slot FROM character_inventory ORDER BY item",chars).splitlines()==locs
    assert sql("SELECT COUNT(*) FROM item_instance WHERE creatorGuid=9 AND duration=0 AND BINARY charges=UNHEX('2D31203020302030203020') AND flags=0 AND BINARY enchantments=UNHEX('302030203020') AND randomPropertyId=-7 AND durability=15 AND playedTime=0 AND ((guid=600 AND itemEntry=1234 AND count=3 AND BINARY text=UNHEX('782779')) OR (guid=601 AND itemEntry=1235 AND count=2 AND BINARY text=UNHEX('72657665727365')))",chars)=="2"
def item_evidence():
    assert sql("SELECT item_count FROM cosmic_character_mixed_money WHERE operation_id=101",chars)=="2"
    assert sql("SELECT COUNT(*) FROM cosmic_character_mixed_money_item WHERE operation_id=101",chars)=="2"
for mode in ("mixed-items","two-items"):
    two=mode=="two-items"; g=generated(mode)
    before=[3,4] if two else [3]; after=[4,5] if two else [4]
    balances=[1000,400] if two else [850,550]
    reset(two); seed_items()
    proof(g,"startup"); proof(g,"prepare_pre")
    tx(g,"prepare"); item_evidence(); item_state(False); proof(g,"live_pending"); proof(g,"startup",False)
    state([1000,400],0,2,before)
    rejected(g,"prepare")
    # Stale item metadata, occupied destination, special storage and
    # tampered original evidence must refuse without changing the pair.
    sql("UPDATE item_instance SET durability=14 WHERE guid=600",chars)
    proof(g,"live_pending",False); rejected(g,"effect")
    state([1000,400],0,2,before)
    sql("UPDATE item_instance SET durability=15 WHERE guid=600",chars)
    item_state(False)
    sql("INSERT INTO character_inventory(guid,bag,slot,item) VALUES(43,0,24,602)",chars)
    proof(g,"live_pending",False); rejected(g,"effect"); state([1000,400],0,2,before)
    sql("DELETE FROM character_inventory WHERE item=602",chars)
    sql("INSERT INTO character_gifts(guid,item_guid,entry,flags) VALUES(42,600,1234,0)",chars)
    proof(g,"live_pending",False); rejected(g,"effect"); state([1000,400],0,2,before)
    sql("DELETE FROM character_gifts WHERE item_guid=600",chars)
    sql("UPDATE cosmic_character_mixed_money_item SET item_count=4 WHERE operation_id=101 AND item=600",chars)
    proof(g,"live_pending",False); rejected(g,"effect"); state([1000,400],0,2,before)
    sql("UPDATE cosmic_character_mixed_money_item SET item_count=3 WHERE operation_id=101 AND item=600",chars)
    sql("UPDATE characters SET online=0 WHERE guid=42",chars)
    rejected(g,"effect"); state([1000,400],0,2,before)
    sql("UPDATE characters SET online=1 WHERE guid=42",chars)
    rejected(g,"noeffect"); item_state(False); state([1000,400],0,2,before)
    proof(g,"live_pending")
    # Fault injection only in the disposable fixture: abort after the
    # first actual item instance update and its affected-row guard. The
    # original builder SQL is otherwise unchanged. Connection failure
    # must roll back every earlier revision, gold and inventory change.
    first_item=next(i for i,q in enumerate(g["effect"]) if q.startswith("UPDATE item_instance i SET"))
    assert "ROW_COUNT()=1" in g["effect"][first_item+1]
    interrupted=dict(g)
    interrupted["fault_after_item"]=g["effect"][:first_item+2]+[
        "UPDATE cosmic_character_mixed_money SET phase=NULL WHERE operation_id=101"]
    rejected(interrupted,"fault_after_item")
    state([1000,400],0,2,before); item_state(False); item_evidence(); proof(g,"live_pending")
    print("PASS native "+mode+" injected mid-effect rollback",flush=True)
    tx(g,"effect"); proof(g,"effect_proof")
    state(balances,1,2,after); item_state(True); item_evidence()
    # A lost or changed postimage cannot release either participant.
    sql("UPDATE item_instance SET durability=14 WHERE guid=600",chars)
    proof(g,"live_pre",False); rejected(g,"live_release"); state(balances,1,2,after)
    sql("UPDATE item_instance SET durability=15 WHERE guid=600",chars)
    proof(g,"live_pre"); tx(g,"live_release"); proof(g,"live_proof")
    state(balances,4,0,after); item_state(True); item_evidence(); proof(g,"startup")
    # Released history is not compared to mutable item state, but
    # missing retained evidence must still block startup.
    sql("DELETE FROM cosmic_character_mixed_money_item WHERE operation_id=101 AND item=601",chars)
    proof(g,"startup",False)
    print("PASS native "+mode+" exact item metadata, rollback, live release and retained history",flush=True)
    reset(two); seed_items(); tx(g,"prepare")
    sql("UPDATE characters SET online=0 WHERE guid IN (42,43)",chars)
    tx(g,"noeffect"); proof(g,"noeffect_proof")
    state([1000,400],2,2,after); item_state(False); item_evidence()
    proof(g,"stop_noeffect_pre"); tx(g,"stop_noeffect"); proof(g,"stop_noeffect_proof")
    state([1000,400],5,0,after); item_state(False); proof(g,"startup")
    reset(two); seed_items(); tx(g,"prepare"); tx(g,"effect")
    sql("UPDATE characters SET online=0 WHERE guid IN (42,43)",chars)
    proof(g,"stop_effect_pre"); tx(g,"stop_effect"); proof(g,"stop_effect_proof")
    state(balances,4,0,after); item_state(True); item_evidence(); proof(g,"startup")
    print("PASS native "+mode+" stopped effect/no-effect release and original item images",flush=True)

# Exercise the actual stopped recovery review tool against journal rows
# from the disposable imported schema. Its generated statements are
# executed ONLY here, after the same stopped-realm synthetic assertions.
recovery_tool=temp/"csa-pair-recovery-clang++-18"
assert recovery_tool.is_file()
def recovery_command(command,evidence=None,accepted=True):
    result=subprocess.run([str(recovery_tool),command,"101"],input=evidence,text=True,capture_output=True,timeout=30)
    if accepted:
        assert result.returncode==0,result.stderr
        assert result.stdout
        return result.stdout
    assert result.returncode==2 and not result.stdout and "REFUSED:" in result.stderr
def recovery_review():
    export=recovery_command("export-sql")
    assert "WITH CONSISTENT SNAPSHOT, READ ONLY" in export
    evidence=sql(export,chars)+"\n"
    review=recovery_command("review",evidence)
    assert "UPDATE characters SET money" not in review and "UPDATE item_instance i SET" not in review
    assert "UPDATE character_inventory n SET" not in review
    assert "START TRANSACTION;" in review and "exact_release_receipt" in review
    return evidence,review
def refused_recovery(review):
    try:
        sql(review,chars)
    except RuntimeError as e:
        assert re.search(r"ERROR (1048|3819|1062) ",str(e)),str(e)
    else:
        raise AssertionError("unsafe stopped recovery accepted")
for mode in ("mixed","two","mixed-items","two-items"):
    two=mode in ("two","two-items")
    items=mode in ("mixed-items","two-items")
    g=generated(mode)
    before=[3,4] if two else [3]; after=[4,5] if two else [4]
    balances=[1000,400] if mode=="two-items" else [850,550]
    for phase in (0,1,2):
        reset(two)
        if items: seed_items()
        tx(g,"prepare")
        if phase==1: tx(g,"effect")
        sql("UPDATE characters SET online=0 WHERE guid IN (42,43)",chars)
        if phase==2: tx(g,"noeffect")
        money=balances if phase==1 else [1000,400]
        revisions=before if phase==0 else after
        state(money,phase,2,revisions)
        if items: item_state(phase==1); item_evidence()
        evidence,review=recovery_review()
        # A plan exported from a genuinely stopped fixture is not
        # permission to release when either character is now online.
        sql("UPDATE characters SET online=1 WHERE guid=42",chars)
        refused_recovery(review); state(money,phase,2,revisions)
        sql("UPDATE characters SET online=0 WHERE guid=42",chars)
        if items:
            # Both source/settled item content and retained evidence must
            # be exact. A stale review cannot release altered data.
            sql("UPDATE item_instance SET durability=14 WHERE guid=600",chars)
            refused_recovery(review); state(money,phase,2,revisions)
            sql("UPDATE item_instance SET durability=15 WHERE guid=600",chars)
            item_state(phase==1); item_evidence()
            recovery_command("review",evidence.splitlines()[0]+"\n",accepted=False)
        else:
            sql("UPDATE characters SET money=money+1 WHERE guid=42",chars)
            refused_recovery(review); state([money[0]+1,money[1]],phase,2,revisions)
            sql("UPDATE characters SET money=money-1 WHERE guid=42",chars)
        # The original reviewed SQL must succeed once and only once.
        assert sql(review,chars)=="1\n1"
        state(money,4 if phase==1 else 5,0,after)
        if items: item_state(phase==1); item_evidence()
        proof(g,"startup")
        refused_recovery(review); state(money,4 if phase==1 else 5,0,after)
        released=sql(recovery_command("export-sql"),chars)+"\n"
        recovery_command("review",released,accepted=False)
        print(f"PASS stopped recovery tool round trip {mode} phase {phase}; stale/online/replay refused",flush=True)
print("PASS all twelve stopped recovery tool native journal round trips",flush=True)

# Remove only exact fixture rows before disabled startup. No synthetic
# character, active claim, retained hold or journal survives this test.
sql("DELETE FROM cosmic_character_mixed_money_item WHERE operation_id=101; DELETE FROM character_gifts WHERE item_guid IN (600,601,602); DELETE FROM character_inventory WHERE item IN (600,601,602); DELETE FROM item_instance WHERE guid IN (600,601,602); DELETE FROM cosmic_character_mixed_money_active WHERE operation_id=101; DELETE FROM cosmic_character_mixed_money WHERE operation_id=101; DELETE FROM cosmic_character_owner_active WHERE guid IN (42,43); DELETE FROM cosmic_character_owner_epoch WHERE epoch IN (5,6); DELETE FROM characters WHERE guid IN (42,43);",chars)
print("PASS exact native gold and whole-item SQL fixture; no live Player, hook or commissioning proof",flush=True)

def assert_empty():
    listed=sql(queries[1],chars).splitlines()
    assert len(listed)==28 and {r.split("\t")[0] for r in listed}==set(names)
    assert all(r.split("\t")[1:]==["BASE TABLE","InnoDB"] for r in listed)
    for name in (*names,*challenge_tables,*pair_tables,"item_instance","character_inventory","character_gifts","characters","character_settings","character_queststatus","character_queststatus_rewarded"):
        assert sql("SELECT COUNT(*) FROM "+name,chars)=="0",name
    assert sql("SELECT COUNT(*) FROM account WHERE LOWER(username) LIKE 'rndbot%'",schemas[0])=="0","unexpected random/AddClass account"
assert_empty()
print("PASS exact 28+13+3 candidate tables and empty protected state",flush=True)
assert sql("SELECT COUNT(*) FROM realmlist WHERE id=1",schemas[0])=="1"
sql("UPDATE realmlist SET name='CSA Disposable CI',address='127.0.0.1',localAddress='127.0.0.1',port=18085 WHERE id=1",schemas[0])
world = etc/"worldserver.conf"
values = dict(common,**pins["startup"]["world"],DataDir=str(data))
configure(core/"src/server/apps/worldserver/worldserver.conf.dist",world,values)
# Copy only exact module configurations; no ambient installed settings.
module_specs = {
    "mod-individual-progression":("individualProgression.conf",pins["startup"]["ip"]),
    "mod-character-services":("character_services.conf",pins["startup"]["cs"]),
    "mod-playerbots":("playerbots.conf",dict(pins["startup"]["pb"],PlayerbotsDatabaseInfo=connections["PlayerbotsDatabaseInfo"])),
    "mod-challenge-modes":("challenge_modes.conf",pins["startup"]["challenge"]),
    "mod-multibot-bridge":("MultiBotBridge.conf",{"MultiBotBridge.EnableConsoleLogs":0,"MultiBotBridge.EnableFileLogs":0}),
    "mod-dynamic-xp":("dynamicxp.conf",{}),
    "mod-individual-xp":("individual_xp.conf",{}),
    "mod-autobalance":("AutoBalance.conf",{}),
}
for mod,(name,opts) in module_specs.items():
    src=core/"modules"/mod/"conf"/(name+".dist")
    dest=etc/"modules"/name
    configure(src,dest,opts)
    shutil.copyfile(dest,etc/"modules"/(name+".dist"))
    (etc/"modules"/(name+".dist")).chmod(0o600)
assert set(pins["startup"]["world"][k] for k in ("CosmicAltProgression.ExperimentalLoginSnapshot","CosmicAltProgression.ExperimentalWriteOwnership","CosmicAltProgression.ExperimentalControlledRelogPayments","CosmicAltProgression.ExperimentalVezrathPurchases"))=={0}
assert pins["startup"]["world"]["BindIP"]=="127.0.0.1" and pins["startup"]["world"]["WorldServerPort"]==18085
assert pins["startup"]["ip"]["IndividualProgression.PaidExpansion.Enable"]==0
assert pins["startup"]["cs"]["CharacterServices.AltProgression.Enable"]==0
assert pins["startup"]["challenge"]["ChallengeModes.Enable"]==1
assert all(v==0 for k,v in pins["startup"]["challenge"].items() if k.startswith("ChallengeModes.Development") and isinstance(v,int))
# RandomBotAccountCount=0 is automatic sizing, not zero generated accounts.
# The AddClass pool must ALSO be zero in this deliberately empty fixture.
for key in ("RandomBotAutologin","MinRandomBots","MaxRandomBots","RandomBotAccountCount","AddClassAccountPoolSize","AddClassCommand","DeleteRandomBotAccounts","DeleteRandomBotGuilds"):
    assert pins["startup"]["pb"]["Playerbots."+key]==0,key
assert sql("SELECT COUNT(*) FROM account WHERE LOWER(username) LIKE 'rndbot%'",schemas[0])=="0"
assert not (temp/"csa-never-install").exists()
# No authserver, client or login; only a local TCP readiness probe.
with socket.socket() as s:
    assert s.connect_ex(("127.0.0.1",18085)) != 0,"Listener already present"
out = logs/"worldserver.stdout"
expected = "Alt Progression forward startup: inventory unavailable"
disabled = "forward runtime remains disabled, no rows changed"
ready = "(worldserver-daemon) ready..."
with out.open("w") as stream:
    proc=subprocess.Popen(["stdbuf","-oL","-eL",str(executable("worldserver")),"-c",str(world)],cwd=realm,stdout=stream,stderr=subprocess.STDOUT,env=env)
    try:
        deadline=time.monotonic()+1800
        while time.monotonic()<deadline:
            if proc.poll() is not None:
                raise RuntimeError("Early worldserver exit: "+str(proc.returncode))
            # Main.cpp logs ready before invoking OnStartup; Challenge schema
            # readiness is emitted by that hook. Require all evidence in one log.
            for logpath in (out,logs/"Server.log"):
                if not logpath.is_file():
                    continue
                content=logpath.read_text(errors="replace")
                i=content.find(expected)
                j=content.find(ready)
                k=content.find("Naxxramas Challenge Modes persistent schema ready")
                if 0<=i<j<k and disabled in content[i:j]:
                    break
            else:
                time.sleep(5)
                continue
            time.sleep(5)
            assert proc.poll() is None
            with socket.create_connection(("127.0.0.1",18085),timeout=5):
                pass
            # Confirm actual bound address, not just successful connection.
            listeners=subprocess.check_output(["ss","-H","-ltn","sport","="," :18085".strip()],text=True)
            assert listeners and all(row.split()[3]=="127.0.0.1:18085" for row in listeners.splitlines()),listeners
            assert_empty()
            print("PASS combined CSA disabled inventory, Challenge schema ready, loopback listener and unchanged empty protected state",flush=True)
            break
        else:
            raise RuntimeError("Startup timeout or missing ordered disabled-inventory proof")
    except BaseException:
        diagnostic(out)
        diagnostic(logs/"Server.log")
        raise
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=90)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise RuntimeError("Graceful shutdown failed")
assert proc.returncode==0,proc.returncode
assert_empty()
assert not (temp/"csa-never-install").exists()
print("PASS disposable CSA realm stopped cleanly; no real characters, gameplay, activation, install or deployment",flush=True)
# The original separate four-schema restore harness remains unchanged.
# This run includes the candidate SQL fixture, not a restore rerun.
print("PASS combined startup and clean shutdown; no authserver, client login, gameplay, installation or activation",flush=True)

