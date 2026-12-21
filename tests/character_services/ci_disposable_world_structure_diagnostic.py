#!/usr/bin/env python3
"""Core-only SQL structure reproduction; no binary build, game or owner data."""
import difflib
import hashlib
import os
import pathlib
import re
import secrets
import subprocess
import tempfile

def main():
    assert __debug__ and os.environ.get("GITHUB_ACTIONS")=="true"
    assert os.environ.get("RUNNER_ENVIRONMENT")=="github-hosted"
    assert os.environ.get("GITHUB_REPOSITORY")=="CosmicCuddle/azerothcore-wotlk"
    assert os.environ.get("GITHUB_REF")=="refs/heads/test/alt-progression-disposable-mysql-20261216"
    assert os.environ.get("CSA_WORLD_STRUCTURE_DIAGNOSTIC")=="1"
    workspace=pathlib.Path(os.environ["GITHUB_WORKSPACE"]).resolve()
    core=workspace/"core"
    assert pathlib.Path(__file__).resolve()==workspace/"control/tests/character_services/ci_disposable_world_structure_diagnostic.py"
    assert subprocess.check_output(["git","-C",str(core),"rev-parse","HEAD"],text=True).strip()=="25925f4e6945ff433e2cb6115a5c2a7577dd1e54"
    assert not subprocess.check_output(["git","-C",str(core),"status","--porcelain"],text=True)
    assert all(subprocess.run(["pgrep","-x",p],capture_output=True).returncode==1 for p in ("worldserver","dbimport"))
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("AC_","MYSQL_"))}
    subprocess.run(["sudo","systemctl","start","mysql"],check=True)
    root=["sudo","mysql","--no-defaults","--protocol=socket","--socket=/var/run/mysqld/mysqld.sock","-uroot"]
    if subprocess.run(root+["-N","-e","SELECT 1"],capture_output=True,env=env).returncode:
        root=["env","MYSQL_PWD=root","mysql","--no-defaults","--protocol=socket","--socket=/var/run/mysqld/mysqld.sock","-uroot"]
    src,dst="acore_world","csa_world_diag_clone"
    source_user,clone_user="csa_world_diag_source","csa_world_diag_clone"
    def query(q,schema=None):
        assert schema in (None,src,dst)
        args=root+["--batch","--skip-column-names","--default-character-set=utf8mb4"]
        return subprocess.run(args+([schema] if schema else []),input=q,text=True,check=True,capture_output=True,timeout=180,env=env).stdout
    assert query("SELECT SUBSTRING_INDEX(VERSION(),'.',2)").strip()=="8.0"
    assert query("SELECT @@bind_address").strip()=="127.0.0.1"
    assert query("SELECT @@port").strip()=="3306"
    assert not query("SELECT SCHEMA_NAME FROM information_schema.SCHEMATA WHERE LOWER(SCHEMA_NAME) IN ('acore_world','csa_world_diag_clone')").strip()
    assert not query("SELECT User FROM mysql.user WHERE User IN ('csa_world_diag_source','csa_world_diag_clone')").strip()
    query("CREATE DATABASE "+src+" CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci; CREATE DATABASE "+dst+" CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci")
    def credential(user,schema):
        pw=secrets.token_hex(24)
        print("::add-mask::"+pw,flush=True)
        query("CREATE USER '"+user+"'@'127.0.0.1' IDENTIFIED BY '"+pw+"'; GRANT ALL PRIVILEGES ON "+schema+".* TO '"+user+"'@'127.0.0.1'")
        cmd=["mysql","--no-defaults","--protocol=tcp","--host=127.0.0.1","--port=3306","--user="+user,"--default-character-set=utf8mb4"]
        local=dict(env,MYSQL_PWD=pw)
        other=dst if schema==src else src
        assert subprocess.run(cmd+[other,"-e","SELECT 1"],capture_output=True,env=local).returncode!=0
        return cmd,local
    source_cmd,source_env=credential(source_user,src)
    clone_cmd,clone_env=credential(clone_user,dst)
    def apply(file):
        with file.open("rb") as stream:
            result=subprocess.run(source_cmd+[src],stdin=stream,capture_output=True,timeout=1200,env=source_env)
        if result.returncode:
            # Only the exact pinned file name and error code, no row data.
            raise RuntimeError("Pinned SQL import failed: "+file.name+" exit "+str(result.returncode))
    base=sorted((core/"data/sql/base/db_world").glob("*.sql"))
    assert len(base)==308
    for file in base:
        apply(file)
    print("PASS 308 pinned Core world base files imported",flush=True)
    recorded=set(query("SELECT name FROM updates",src).splitlines())
    updates=sorted((core/"data/sql/updates/db_world").glob("*.sql"))
    pending=[file for file in updates if file.name not in recorded]
    assert len(updates)==1097 and len(pending)==618
    assert pending[0].name=="2026_06_01_02.sql" and pending[-1].name=="2026_11_12_00.sql"
    for n,file in enumerate(pending,1):
        assert re.fullmatch(r"\d{4}_\d{2}_\d{2}_\d{2}\.sql",file.name)
        apply(file)
        h=hashlib.sha1(file.read_bytes()).hexdigest().upper()
        subprocess.run(source_cmd+[src,"-e","INSERT INTO updates(name,hash,state,timestamp,speed) VALUES ('"+file.name+"','"+h+"','RELEASED','2026-12-21 00:00:00',0)"],capture_output=True,check=True,env=source_env,timeout=120)
        if n%100==0:
            print("Applied "+str(n)+" of 618 pending pinned updates",flush=True)
    print("PASS 618 pending Core updates imported; module SQL and worldserver runtime not reproduced",flush=True)
    query("ALTER USER '"+source_user+"'@'127.0.0.1' ACCOUNT LOCK")
    assert query("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER='"+source_user+"'").strip()=="0"
    assert query("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE DB='acore_world' AND ID<>CONNECTION_ID()").strip()=="0"
    def inventory(name):
        return query("SELECT TABLE_NAME,TABLE_TYPE,ENGINE,TABLE_COLLATION FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() ORDER BY BINARY TABLE_NAME",name)
    assert inventory(src) and not inventory(dst)
    for statement in (
        "SELECT TABLE_NAME FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND TABLE_TYPE<>'BASE TABLE'",
        "SELECT TRIGGER_NAME FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA=DATABASE()",
        "SELECT ROUTINE_NAME FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA=DATABASE()",
        "SELECT EVENT_NAME FROM information_schema.EVENTS WHERE EVENT_SCHEMA=DATABASE()",
        "SELECT TABLE_NAME FROM information_schema.KEY_COLUMN_USAGE WHERE TABLE_SCHEMA=DATABASE() AND REFERENCED_TABLE_SCHEMA IS NOT NULL AND REFERENCED_TABLE_SCHEMA<>TABLE_SCHEMA",
    ):
        assert not query(statement,src).strip(),"Unsupported executable object or cross-schema relation"
    dump=root[:]
    dump[dump.index("mysql")]="mysqldump"
    opts=["--no-data","--single-transaction","--skip-lock-tables","--skip-comments","--skip-dump-date","--hex-blob","--order-by-primary","--set-gtid-purged=OFF","--no-tablespaces","--skip-add-drop-table","--skip-add-locks","--skip-disable-keys","--default-character-set=utf8mb4"]
    def structure(name):
        assert name in (src,dst)
        return subprocess.run(dump+opts+[name],stdout=subprocess.PIPE,stderr=subprocess.PIPE,check=True,timeout=1200,env=env).stdout
    original=structure(src)
    assert len(original)>10000
    subprocess.run(clone_cmd+[dst],input=original,capture_output=True,check=True,timeout=1200,env=clone_env)
    assert inventory(src)==inventory(dst)
    restored=structure(dst)
    assert structure(src)==original,"Source structure changed"
    print("CORE-ONLY world structure bytes equal:",original==restored,flush=True)
    differing=[]
    tables=[row.split("\t")[0] for row in inventory(src).splitlines()]
    for table in tables:
        assert re.fullmatch(r"[A-Za-z0-9_]+",table)
        if query("SHOW CREATE TABLE "+table,src)!=query("SHOW CREATE TABLE "+table,dst):
            differing.append(table)
    print("Differing SHOW CREATE tables:",differing,flush=True)
    if original!=restored:
        # DDL-only; bounded exact diff, not a normalization or acceptance rule.
        delta=list(difflib.unified_diff(original.decode("utf-8","backslashreplace").splitlines(),restored.decode("utf-8","backslashreplace").splitlines(),fromfile="source-DDL",tofile="clone-DDL",n=2))
        for line in delta[:160]:
            print(line[:1000],flush=True)
        print("Total DDL delta lines:",len(delta),flush=True)
        for name in differing[:20]:
            statement=("SELECT COLUMN_NAME,ORDINAL_POSITION,COLUMN_TYPE,IS_NULLABLE,HEX(COLUMN_DEFAULT),CHARACTER_SET_NAME,COLLATION_NAME,EXTRA FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND BINARY TABLE_NAME='"+name+"' ORDER BY ORDINAL_POSITION")
            print("Effective column metadata equal for "+name+": "+str(query(statement,src)==query(statement,dst)),flush=True)
    assert original==restored and not differing,"Core-only world DDL mismatch; review exact differences"
    print("PASS Core-only schema roundtrip; not proof of module/worldserver or full data recovery",flush=True)

if __name__=="__main__":
    main()
