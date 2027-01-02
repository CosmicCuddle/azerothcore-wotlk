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
assert pathlib.Path(__file__).resolve() == control / "tests/character_services/ci_cthun_integrated_startup_20270102.py"
assert pathlib.Path.cwd().resolve() == workspace
pins = json.loads((control / "docs/cthun-integrated-startup-20270102-pins.json").read_text())
assert pins["scope"] == "hosted combined CThun recovery integrated link and startup; separate approval required"
for repo, key in ((core,"core"),(workspace/"ip","ip"),(workspace/"cs","cs"),(workspace/"pb","pb"),(naxx,"naxx_schema"),
                  (workspace/"challenge","challenge"),(workspace/"bridge","bridge"),
                  (workspace/"dxp","dxp"),(workspace/"ixp","ixp"),(workspace/"ab","ab")):
    assert subprocess.check_output(["git","-C",str(repo),"rev-parse","HEAD"],text=True).strip() == pins[key]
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
assert len(old_tables)==27 and len(new_tables)==10
assert {n for n,v in new_tables.items() if old_tables.get(n)!=v} == {"cosmic_character_full_save","cosmic_character_full_save_item","cosmic_character_full_save_refund_token","cosmic_character_full_save_mail_money"}
added_save_tables=("cosmic_character_full_save_item","cosmic_character_full_save_refund_token","cosmic_character_full_save_mail_money")
assert all(n not in old_tables for n in added_save_tables)
ddl = ddl_path.read_text()
original_definition = old_tables["cosmic_character_full_save"]
assert ddl.count(original_definition)==1
ddl = ddl.replace(original_definition,"\n\n".join(new_tables[n] for n in ("cosmic_character_full_save",*added_save_tables)),1)
assert len(table_definitions(ddl))==30
assert all(table_definitions(ddl)[n]==v for n,v in old_tables.items() if n!="cosmic_character_full_save")
def statements(text):
    return [s.strip() for s in re.sub(r"^\s*--[^\n]*$","",text,flags=re.M).split(";") if s.strip()]
names = re.findall(r"^CREATE TABLE (\w+) \(",ddl,re.M)
preflight = directory/"schema_preflight.sql"
assert subprocess.check_output(["git","-C",str(naxx),"hash-object",str(preflight)],text=True).strip() == pins["preflight_blob"]
preflight_sql = preflight.read_text()
assert preflight_sql.count("'cosmic_character_full_save',")==2
preflight_sql = preflight_sql.replace("'cosmic_character_full_save',","'cosmic_character_full_save', "+", ".join("'"+n+"'" for n in added_save_tables)+",")
queries = statements(preflight_sql)
assert len(names) == len(set(names)) == len(statements(ddl)) == 30 and len(queries) == 8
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

# Prior mixed-money native effects passed on their accepted baseline.
# This new gate uses the current exact schemas without rerunning old effects.
pair_tables=("cosmic_character_mixed_money","cosmic_character_mixed_money_active","cosmic_character_mixed_money_item")
pair=core/"tests/character_services/managed_mixed_money_candidate.sql"
assert subprocess.check_output(["git","-C",str(core),"hash-object",str(pair)],text=True).strip()==pins["mixed_money_schema"]
assert set(table_definitions(pair.read_text()))==set(pair_tables)
sql(pair.read_text(),chars)
recovery_tables=[]
for relative,digest in pins["recovery_schema"].items():
    path=core/"tests/character_services"/relative
    assert subprocess.check_output(["git","-C",str(core),"hash-object",str(path)],text=True).strip()==digest
    tables=table_definitions(path.read_text())
    assert len(tables)==1
    recovery_tables.extend(tables)
    sql(path.read_text(),chars)
assert set(recovery_tables)=={"ip_alt_cthun_credit_recovery","ip_alt_cthun_reward_save"}
protected=tuple(names)+challenge_tables+pair_tables+tuple(recovery_tables)
assert len(protected)==len(set(protected))==48
quoted_protected=",".join("'"+n+"'" for n in protected)
assert sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("+quoted_protected+")",chars)=="48"

def assert_empty():
    listed=sql(queries[1],chars).splitlines()
    assert len(listed)==30 and {r.split("\t")[0] for r in listed}==set(names)
    assert all(r.split("\t")[1:]==["BASE TABLE","InnoDB"] for r in listed)
    for name in (*protected,"characters","character_settings","character_queststatus","character_queststatus_rewarded"):
        assert sql("SELECT COUNT(*) FROM "+name,chars)=="0",name
    assert sql("SELECT COUNT(*) FROM account WHERE LOWER(username) LIKE 'rndbot%'",schemas[0])=="0","unexpected random/AddClass account"
assert_empty()
print("PASS exact 30+13+3+2 candidate tables and empty protected state",flush=True)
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
# Exercise actual Main.cpp startup veto with one synthetic pending
# recovery receipt. No owner or character is invented in the game.
pending = "INSERT INTO ip_alt_cthun_credit_recovery VALUES (1,1,1,10,20,7,220,'audit','reason','key','start','fresh','complete','credit',200,0)"
sql(pending,chars)
refusal=logs/"pending-recovery-refusal.stdout"
with refusal.open("w") as stream:
    result=subprocess.run([str(executable("worldserver")),"-c",str(world)],cwd=realm,stdout=stream,stderr=subprocess.STDOUT,env=env,timeout=120)
assert result.returncode!=0,result.returncode
assert "Alt progression recovery pending or recovery schema unavailable; refusing ordinary startup" in refusal.read_text(errors="replace")
assert sql("SELECT COUNT(*) FROM ip_alt_cthun_credit_recovery WHERE allocation_domain=1 AND attempt_id=1 AND state=0",chars)=="1"
assert sql("SELECT COUNT(*) FROM characters",chars)=="0"
with socket.socket() as probe:
    assert probe.connect_ex(("127.0.0.1",18085))!=0
# Only this exact synthetic fixture row, in the disposable schema.
sql("DELETE FROM ip_alt_cthun_credit_recovery WHERE allocation_domain=1 AND attempt_id=1 AND state=0",chars)
assert_empty()
print("PASS native startup veto preserves original pending recovery receipt",flush=True)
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

