#!/usr/bin/env python3
"""Full four-schema synthetic restore after verified disposable realm shutdown.
Never use this harness for owner data or as a production backup utility.
"""
import hashlib
import json
import os
import pathlib
import re
import secrets
import socket
import subprocess
import tempfile
from csa_auth_restore_equivalence import canonical_lines, verified_metadata

def rehearse(pins, workspace, realm, schemas, source_user, root, env, sql):
    assert __debug__ and os.environ.get("GITHUB_ACTIONS")=="true"
    assert os.environ.get("RUNNER_ENVIRONMENT")=="github-hosted"
    assert os.environ.get("GITHUB_REPOSITORY")=="CosmicCuddle/azerothcore-wotlk"
    assert os.environ.get("GITHUB_REF")=="refs/heads/test/alt-progression-disposable-mysql-20261216"
    assert os.environ.get("CSA_DISPOSABLE_STARTUP")=="1"
    assert pathlib.Path(__file__).resolve()==workspace/"control/tests/character_services/ci_disposable_database_set_restore.py"
    assert realm==pathlib.Path(os.environ["RUNNER_TEMP"]).resolve()/"csa-disposable-realm"
    assert tuple(schemas)==("acore_auth","acore_world","acore_characters","acore_playerbots")
    assert source_user=="csa_startup_ci"
    assert pins["restore"]["mode"]=="after clean hosted shutdown only"
    assert pins["restore"]["source_schemas"]==list(schemas)
    clones=tuple(pins["restore"]["clone_schemas"])
    assert clones==("csa_restore_auth","csa_restore_world","csa_restore_characters","csa_restore_playerbots")
    assert not subprocess.check_output(["ss","-H","-ltn","sport","=",":18085"],text=True)
    for binary in ("worldserver","dbimport"):
        assert subprocess.run(["pgrep","-x",binary],capture_output=True).returncode==1,binary
    auth,world,chars,pb=schemas
    source_list=",".join("'"+n+"'" for n in schemas)
    clone_list=",".join("'"+n+"'" for n in clones)
    def admin(query,schema=None):
        if schema is None or schema in schemas:
            return sql(query,schema,admin=True)
        assert schema in clones
        args=root+["--batch","--skip-column-names","--default-character-set=utf8mb4",schema]
        return subprocess.run(args,input=query,text=True,capture_output=True,check=True,timeout=180,env=env).stdout.strip()
    # Prevent reconnect of the only fixture runtime credential. Existing
    # connections must be gone; do not kill unknown sessions to force a pass.
    admin("ALTER USER '"+source_user+"'@'127.0.0.1' ACCOUNT LOCK")
    assert admin("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER='"+source_user+"'")=="0"
    assert admin("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE DB IN ("+source_list+") AND ID<>CONNECTION_ID()")=="0"
    assert admin("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE LOWER(SCHEMA_NAME) IN ("+clone_list+")")=="0"
    assert admin("SELECT COUNT(*) FROM mysql.user WHERE User='csa_restore_ci'")=="0"
    # The clone namespace mapping is intentionally bounded to base tables
    # with no external schema dependencies or executable DB objects.
    # Never silently omit views, triggers, routines, events or cross-FKs.
    for query in (
        "SELECT TABLE_SCHEMA,TABLE_NAME,TABLE_TYPE FROM information_schema.TABLES WHERE TABLE_SCHEMA IN ("+source_list+") AND TABLE_TYPE<>'BASE TABLE'",
        "SELECT TRIGGER_SCHEMA,TRIGGER_NAME FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA IN ("+source_list+")",
        "SELECT ROUTINE_SCHEMA,ROUTINE_NAME FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA IN ("+source_list+")",
        "SELECT EVENT_SCHEMA,EVENT_NAME FROM information_schema.EVENTS WHERE EVENT_SCHEMA IN ("+source_list+")",
        "SELECT TABLE_SCHEMA,TABLE_NAME,REFERENCED_TABLE_SCHEMA FROM information_schema.KEY_COLUMN_USAGE WHERE TABLE_SCHEMA IN ("+source_list+") AND REFERENCED_TABLE_SCHEMA IS NOT NULL AND REFERENCED_TABLE_SCHEMA<>TABLE_SCHEMA",
    ):
        assert not admin(query),"Unsupported executable DB object or cross-schema FK; stop and review"
    # Reuse the exact reviewed 31-table fixture rows (not its setup, DROP,
    # grants or executable script). Verify blob and extract one static block.
    core=workspace/"core"
    fixture=core/"tests/character_services/validate_disposable_recovery_backup.py"
    assert subprocess.check_output(["git","-C",str(core),"hash-object",str(fixture)],text=True).strip()==pins["restore"]["fixture_blob"]
    raw=fixture.read_text()
    blocks=re.findall(r'sql\("""\n(START TRANSACTION;.*?\nCOMMIT;)\n""", source\)',raw,re.S)
    assert len(blocks)==1
    seed=blocks[0]
    # This is the previously reviewed synthetic history, including invalid
    # example payloads. It is deliberately NOT evidence of real earnings.
    assert admin("SELECT COUNT(*) FROM characters",chars)=="0"
    assert admin("SELECT COUNT(*) FROM account WHERE id=801 OR username='CSA_BACKUP_FIXTURE'",auth)=="0"
    admin("INSERT INTO account(id,username,salt,verifier,locked,online) VALUES (801,'CSA_BACKUP_FIXTURE',UNHEX(REPEAT('11',32)),UNHEX(REPEAT('22',32)),1,0); INSERT INTO realmcharacters(realmid,acctid,numchars) VALUES (1,801,2)",auth)
    admin(seed,chars)
    admin("INSERT INTO playerbots_db_store(guid,\x60key\x60,value) VALUES (24002,'csa_backup_fixture','synthetic only')",pb)
    def proof(names):
        a,w,ch,b=names
        assert admin("SELECT COUNT(*) FROM account WHERE id=801 AND username='CSA_BACKUP_FIXTURE' AND online=0 AND locked=1",a)=="1"
        assert admin("SELECT COUNT(*) FROM realmcharacters WHERE realmid=1 AND acctid=801 AND numchars=2",a)=="1"
        assert admin("SELECT COUNT(*) FROM creature_template WHERE entry=390011 AND BINARY name='Chronomancer Vezrath' AND BINARY ScriptName='character_services'",w)=="1"
        assert admin("SELECT COUNT(*) FROM characters WHERE (guid=24001 AND account=801 AND money=40000000 AND online=0) OR (guid=24002 AND account=801 AND money=8500000 AND online=0)",ch)=="2"
        assert admin("SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid=24001 AND operation_id=9901",ch)=="1"
        assert admin("SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id=9902 AND outcome=1",ch)=="1"
        assert admin("SELECT COUNT(*) FROM ip_alt_allocation_intent WHERE state IN (0,1,2)",ch)=="3"
        assert admin("SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state IN (0,1,2)",ch)=="3"
        assert admin("SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE allocation_domain=90 AND account_id=800 AND character_guid=24002 AND state=0 AND HEX(intent_payload)='495053493100FE'",ch)=="1"
        assert admin("SELECT COUNT(*) FROM playerbots_db_store WHERE guid=24002 AND \x60key\x60='csa_backup_fixture' AND value='synthetic only'",b)=="1"
    proof(schemas)
    # No runtime writers remain after fixture seeding. Root only reads
    # sources from here onward; the restore credential has CLONE grants only.
    def inventory(name):
        assert name in schemas or name in clones
        return admin("SELECT TABLE_NAME,TABLE_TYPE,ENGINE,TABLE_COLLATION FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() ORDER BY BINARY TABLE_NAME",name)
    rootdump=root[:]
    assert rootdump.count("mysql")==1
    rootdump[rootdump.index("mysql")]="mysqldump"
    opts=["--single-transaction","--skip-lock-tables","--skip-comments","--skip-dump-date","--hex-blob",
          "--order-by-primary","--set-gtid-purged=OFF","--no-tablespaces","--skip-add-drop-table",
          "--skip-add-locks","--skip-disable-keys","--default-character-set=utf8mb4"]
    def digest(file):
        with file.open("rb") as f:
            return hashlib.file_digest(f,"sha256").hexdigest()
    def dump(name,path):
        assert name in schemas or name in clones
        assert not path.exists()
        with path.open("xb") as f:
            subprocess.run(rootdump+opts+[name],stdout=f,stderr=subprocess.PIPE,check=True,timeout=1200,env=env)
        path.chmod(0o600)
        assert path.stat().st_size>1000
        return digest(path)
    def logical_equal(source, clone, tmp):
        # Exact structure and complete sorted row multiset. Only the auth
        # pair permits the two observed DDL spellings, after independently
        # verifying effective metadata on both sides. Other schemas remain
        # byte-exact for every non-INSERT line. No data normalization.
        assert source in schemas and clone in clones
        fingerprints=[]
        auth_pair = source==auth and clone==clones[0]
        allow_auth = auth_pair and verified_metadata(admin, source, clone)
        for label,name in (("source",source),("clone",clone)):
            single=tmp/(label+"-single.sql")
            structure=tmp/(label+"-structure.sql")
            rows=tmp/(label+"-rows.sql")
            ordered=tmp/(label+"-ordered.sql")
            with single.open("xb") as f:
                subprocess.run(rootdump+opts+["--skip-extended-insert",name],stdout=f,stderr=subprocess.PIPE,check=True,timeout=1200,env=env)
            count=0
            with single.open("rb") as f, structure.open("xb") as ddl, rows.open("xb") as data:
                for line in f:
                    if line.startswith(b"INSERT INTO `"):
                        assert line.endswith(b";\n"), "Unsupported multi-line INSERT; stop"
                        data.write(line)
                        count+=1
                    else:
                        ddl.write(line)
            with ordered.open("xb") as f:
                subprocess.run(["sort","--temporary-directory="+str(tmp),str(rows)],stdout=f,stderr=subprocess.PIPE,check=True,timeout=1200,env=dict(env,LC_ALL="C"))
            canonical = None
            if allow_auth:
                # Stream exact DDL, preserving all unrelated bytes.
                try:
                    h=hashlib.sha256()
                    with structure.open("rb") as ddl:
                        for line in canonical_lines(ddl):
                            h.update(line)
                    canonical=h.hexdigest()
                except ValueError:
                    canonical=None
            fingerprints.append((digest(structure),count,digest(ordered),canonical))
            for path in (single,structure,rows,ordered):
                path.unlink()
        left,right=fingerprints
        print("Restore comparison "+source+": exact non-INSERT bytes="+str(left[0]==right[0])+
              ", row counts="+str(left[1])+"/"+str(right[1])+
              ", complete sorted INSERT multiset="+str(left[2]==right[2]),flush=True)
        exact = left[:3]==right[:3]
        equivalent = (allow_auth and left[3] is not None and left[3]==right[3] and left[1:3]==right[1:3])
        if not exact and equivalent:
            print("PASS two reviewed auth charset declaration spellings; exact effective metadata and all other DDL/data",flush=True)
        return exact or equivalent
    pw=secrets.token_hex(24)
    print("::add-mask::"+pw,flush=True)
    cloneuser="csa_restore_ci"
    admin("CREATE USER '"+cloneuser+"'@'127.0.0.1' IDENTIFIED BY '"+pw+"'")
    for source,clone in zip(schemas,clones):
        charset,collation=admin("SELECT DEFAULT_CHARACTER_SET_NAME,DEFAULT_COLLATION_NAME FROM information_schema.SCHEMATA WHERE SCHEMA_NAME='"+source+"'").split("\t")
        assert re.fullmatch(r"\w+",charset) and re.fullmatch(r"\w+",collation)
        admin("CREATE DATABASE "+clone+" CHARACTER SET "+charset+" COLLATE "+collation+"; GRANT ALL PRIVILEGES ON "+clone+".* TO '"+cloneuser+"'@'127.0.0.1'")
    cmd=["mysql","--no-defaults","--protocol=tcp","--host=127.0.0.1","--port=3306","--user="+cloneuser,"--default-character-set=utf8mb4"]
    local=dict(env,MYSQL_PWD=pw)
    for source in schemas:
        denied=subprocess.run(cmd+[source,"-N","-e","SELECT 1"],capture_output=True,env=local)
        assert denied.returncode!=0,"Clone user can access source"
    manifest={}
    with tempfile.TemporaryDirectory(prefix="csa-full-restore-",dir=realm) as tmp:
        tmp=pathlib.Path(tmp)
        # Save all four source dumps before importing any clone. Sequential
        # dumps are consistent ONLY because the synthetic fixture is stopped,
        # runtime user locked and no competing writers are permitted here.
        for source,clone in zip(schemas,clones):
            original=tmp/(source+".sql")
            source_hash=dump(source,original)
            listing=inventory(source)
            assert listing
            manifest[source]={"sha256":source_hash,"tables":len(listing.splitlines()),"bytes":original.stat().st_size}
        for source,clone in zip(schemas,clones):
            original=tmp/(source+".sql")
            assert digest(original)==manifest[source]["sha256"] and not inventory(clone)
            with original.open("rb") as f:
                subprocess.run(cmd+[clone],stdin=f,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,check=True,timeout=1200,env=local)
            assert inventory(clone)==inventory(source)
            roundtrip=tmp/"roundtrip.sql"
            restored_hash=dump(clone,roundtrip)
            if restored_hash==manifest[source]["sha256"]:
                manifest[source]["clone_comparison"]="exact dump bytes"
            else:
                print("Raw dump digest differs: "+source+"; checking exact structure and row multiset",flush=True)
                assert logical_equal(source,clone,tmp),"Logical restore differs: "+source
                manifest[source]["clone_comparison"]="verified structure (auth-only reviewed spelling exception if needed) and full INSERT multiset"
            roundtrip.unlink()
        proof(clones)
        print("PASS all four synthetic schemas restored to empty restricted clones; exact table inventory, raw or verified structural/content equality and cross-schema fixture relations",flush=True)
        # Negative control, clone only. No production or source mutation.
        subprocess.run(cmd+[clones[2],"-e","UPDATE characters SET money=39999999 WHERE guid=24001"],check=True,env=local)
        changed=tmp/"changed.sql"
        assert dump(clones[2],changed)!=manifest[chars]["sha256"]
        changed.unlink()
        assert not logical_equal(chars,clones[2],tmp),"Logical comparison missed clone mutation"
        for source in schemas:
            check=tmp/"source-check.sql"
            assert dump(source,check)==manifest[source]["sha256"],"Source changed: "+source
            check.unlink()
        proof(schemas)
        assert admin("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER='"+source_user+"'")=="0"
        print("PASS changed clone detected; all four original schema dumps unchanged; source runtime account locked",flush=True)
        print("Synthetic backup manifest: "+json.dumps(manifest,sort_keys=True),flush=True)
    print("PASS full matched disposable auth/world/character/playerbots database-set restoration; no owner data, no restore onto source, no populated realm launched",flush=True)
