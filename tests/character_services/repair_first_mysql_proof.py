"""CosmicCuddle: disposable first repair SQL proof, NOT a production writer.
Run only on a fresh GitHub-hosted MySQL fixture. No live database access.
Uses the actual existing owner fence and Challenge attempt; no new owner registry.
"""
import os
import re
import secrets
import subprocess
import sys
from pathlib import Path

SCHEMA = "cosmic_repair_first_proof"
USER = "cosmic_repair_fixture"
CAP = 2147483646

def require(condition, message):
    if not condition:
        raise RuntimeError(message)

def run(cmd, sql, expected=True):
    result = subprocess.run(cmd, input=sql, text=True, capture_output=True, timeout=30)
    require((result.returncode == 0) == expected,
            "unexpected MySQL outcome: " + result.stderr[:1000])
    return result.stdout.strip()

def effect(p, fail_after_debit=False):
    # All values are server-owned synthetic integers except exact claim token.
    keys = ("guid","account","epoch","revision","attempt","npc","item","entry",
            "slot","before","cost","durability","maximum","prepared")
    require(set(p) == set(keys) | {"token"}, "invalid request keys")
    require(all(type(p[k]) is int and 0 <= p[k] <= 4294967295 for k in keys),
            "invalid integer")
    require(all(p[k] > 0 for k in keys if k not in ("slot","durability")),
            "missing identity")
    require(p["revision"] < 4294967295 and p["slot"] < 19
            and p["cost"] <= p["before"] <= CAP
            and p["durability"] < p["maximum"] <= 65535,
            "invalid repair")
    require(re.fullmatch("[0-9A-F]{32}", p["token"]) and int(p["token"],16),
            "invalid claim token")
    g,a,e,r,t,n,i,it,s,b,c,d,m,when = (p[k] for k in keys)
    token=p["token"]
    after=b-c
    attempt=f"""EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt
        WHERE attempt_id={t} AND guid={g} AND service_kind=4 AND npc_guid={n}
        AND offer_id={i} AND quantity=1 AND copper={c} AND balance_before={b}
        AND prepared_at={when} AND resolution=0 AND open_guid={g})"""
    clear=f"NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={g})"
    def image(money, durability):
        return f"""EXISTS (SELECT 1 FROM characters WHERE guid={g} AND account={a}
        AND deleteDate IS NULL AND online=1 AND money={money})
        AND EXISTS (SELECT 1 FROM item_instance i JOIN character_inventory v ON v.item=i.guid
        WHERE i.guid={i} AND i.itemEntry={it} AND i.owner_guid={g} AND i.durability={durability}
        AND v.guid={g} AND v.bag=0 AND v.slot={s})
        AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid={i})
        AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid={i})
        AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid={i})"""
    def fence(rev):
        return f"""EXISTS (SELECT 1 FROM cosmic_character_owner_active o
        JOIN cosmic_character_owner_epoch e ON e.epoch=o.epoch AND e.guid=o.guid
        AND e.account_id=o.account_id WHERE o.guid={g} AND o.account_id={a}
        AND o.epoch={e} AND o.revision={rev} AND e.claim_token=UNHEX('{token}'))"""
    receipt=f"""EXISTS (SELECT 1 FROM repair_fixture_receipt
        WHERE attempt_id={t} AND guid={g} AND account_id={a} AND epoch={e}
        AND prior_revision={r} AND settled_revision={r+1} AND claim_token=UNHEX('{token}')
        AND npc_guid={n} AND item_guid={i} AND item_entry={it} AND slot={s}
        AND before_money={b} AND cost={c} AND before_durability={d}
        AND after_durability={m} AND prepared_at={when})"""
    guard="INSERT INTO repair_fixture_assert VALUES (IF(ROW_COUNT()=1,1,NULL));"
    injected="INSERT INTO repair_fixture_assert VALUES (NULL);" if fail_after_debit else ""
    tx=f"""SET SESSION sql_mode='STRICT_ALL_TABLES,NO_ENGINE_SUBSTITUTION';
    CREATE TEMPORARY TABLE repair_fixture_assert (ok TINYINT NOT NULL CHECK (ok=1)) ENGINE=InnoDB;
    START TRANSACTION;
    UPDATE cosmic_character_owner_active o SET o.revision=o.revision+1
        WHERE o.guid={g} AND o.account_id={a} AND o.epoch={e} AND o.revision={r}
        AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={e}
        AND e.guid={g} AND e.account_id={a} AND e.claim_token=UNHEX('{token}'))
        AND {attempt} AND {clear} AND {image(b,d)}
        AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={t});
    {guard}
    UPDATE characters SET money={after} WHERE guid={g} AND account={a} AND money={b};
    {guard}
    {injected}
    UPDATE item_instance SET durability={m} WHERE guid={i} AND owner_guid={g}
        AND itemEntry={it} AND durability={d};
    {guard}
    INSERT INTO repair_fixture_receipt
        (attempt_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,npc_guid,
        item_guid,item_entry,slot,before_money,cost,before_durability,after_durability,prepared_at)
        VALUES ({t},{g},{a},{e},{r},{r+1},UNHEX('{token}'),{n},{i},{it},{s},{b},{c},{d},{m},{when});
    INSERT INTO repair_fixture_assert VALUES (IF(({fence(r+1)} AND {attempt} AND {clear}
        AND {image(after,m)} AND {receipt}),1,NULL));
    COMMIT;"""
    proof=f"SELECT IF(({fence(r+1)} AND {attempt} AND {clear} AND {image(after,m)} AND {receipt}),1,0);"
    return tx, proof

def main():
    require(os.environ.get("GITHUB_ACTIONS") == "true" and
            os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted" and
            os.environ.get("GITHUB_REPOSITORY") == "CosmicCuddle/azerothcore-wotlk" and
            os.environ.get("GITHUB_REF") == "refs/heads/test/alt-progression-disposable-mysql-20261216",
            "hosted fixture only")
    core,ip,challenge=map(Path,sys.argv[1:4])
    pins=("527175e6a95668fe18000e3592c0c0606a7aec53",
          "0fc398c3a349230bde5e261f1e9ae79cdb77d7d1",
          "7b4b4b2f5ca5a5742637ef161236bdcfd445e490")
    for path,sha in zip((core,ip,challenge),pins):
        require(subprocess.check_output(["git","-C",str(path),"rev-parse","HEAD"],text=True).strip()==sha,
                "wrong source revision")
    root=["sudo","mysql","--no-defaults","--protocol=socket",
          "--socket=/var/run/mysqld/mysqld.sock","-uroot","-N","-B"]
    try:
        version=run(root,"SELECT VERSION();")
    except RuntimeError:
        root=["env","MYSQL_PWD=root","mysql","--no-defaults","--protocol=socket",
              "--socket=/var/run/mysqld/mysqld.sock","-uroot","-N","-B"]
        version=run(root,"SELECT VERSION();")
    require(version.startswith("8.0."),"MySQL 8.0 required")
    require(run(root,"SELECT @@bind_address;")=="127.0.0.1","loopback only")
    require(run(root,f"SELECT COUNT(*) FROM information_schema.schemata WHERE schema_name='{SCHEMA}';")=="0","schema exists")
    require(run(root,f"SELECT COUNT(*) FROM mysql.user WHERE User='{USER}';")=="0","user exists")
    pw=secrets.token_hex(24)
    run(root,f"CREATE DATABASE {SCHEMA}; CREATE USER '{USER}'@'localhost' IDENTIFIED BY '{pw}';")
    admin=root+[SCHEMA]
    for name in ("characters","item_instance","character_inventory","mail_items","auctionhouse","guild_bank_item"):
        run(admin,(core/"data/sql/base/db_characters"/(name+".sql")).read_text())
    for path in (core/"tests/character_services/managed_character_admission_candidate.sql",
                 ip/"tests/db_harness/alt_purchase_schema_candidate.sql",
                 challenge/"development/stage-02/character_schema.sql",
                 challenge/"development/stage-03/character_pricing_schema.sql"):
        run(admin,path.read_text())
    run(admin,"""CREATE TABLE repair_fixture_receipt (
        attempt_id BIGINT UNSIGNED PRIMARY KEY, guid INT UNSIGNED NOT NULL, account_id INT UNSIGNED NOT NULL,
        epoch BIGINT UNSIGNED NOT NULL, prior_revision BIGINT UNSIGNED NOT NULL, settled_revision BIGINT UNSIGNED NOT NULL,
        claim_token BINARY(16) NOT NULL, npc_guid BIGINT UNSIGNED NOT NULL, item_guid INT UNSIGNED NOT NULL,
        item_entry INT UNSIGNED NOT NULL, slot TINYINT UNSIGNED NOT NULL, before_money INT UNSIGNED NOT NULL,
        cost INT UNSIGNED NOT NULL, before_durability SMALLINT UNSIGNED NOT NULL,
        after_durability SMALLINT UNSIGNED NOT NULL, prepared_at BIGINT UNSIGNED NOT NULL,
        UNIQUE KEY repair_revision(epoch,prior_revision),
        FOREIGN KEY (attempt_id) REFERENCES naxx_challenge_payment_attempt(attempt_id),
        FOREIGN KEY (guid,account_id,epoch) REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
        CHECK (cost>0 AND cost<=before_money AND before_durability<after_durability
            AND slot<19 AND settled_revision=prior_revision+1)
        ) ENGINE=InnoDB;
        INSERT INTO characters (guid,account,name,money,taximask,innTriggerId,online)
            VALUES (42,7,'RepairProof',1000,'',0,1),(43,8,'OtherProof',555,'',0,1);
        INSERT INTO item_instance (guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
            VALUES (900,1234,42,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'preserve'),
                   (901,1235,42,18,1,'0 0 0 0 0',9,'4 5 6',30,100,'unrelated');
        INSERT INTO character_inventory VALUES (42,0,15,900),(42,0,16,901);
        INSERT INTO cosmic_character_owner_epoch(epoch,guid,account_id,claim_token) VALUES (11,42,7,UNHEX('11111111111111111111111111111111'));
        INSERT INTO cosmic_character_owner_active VALUES (42,7,11,1);
        INSERT INTO naxx_challenge_run VALUES (42,3,1);
        INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
            VALUES (42,'cost-of-living',1,0,0,0);
        INSERT INTO naxx_challenge_cost_profile VALUES (42,'cost-of-living',4,4,4,4,4,4,4);
        INSERT INTO naxx_challenge_payment_attempt(attempt_id,guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)
            VALUES (100,42,4,999,900,1,250,1000,20);""")
    # Least privilege for this fixture. No production connection or broader schema grants.
    run(root,f"GRANT SELECT,CREATE TEMPORARY TABLES ON {SCHEMA}.* TO '{USER}'@'localhost';"
             f"GRANT UPDATE(revision) ON {SCHEMA}.cosmic_character_owner_active TO '{USER}'@'localhost';"
             f"GRANT UPDATE(money) ON {SCHEMA}.characters TO '{USER}'@'localhost';"
             f"GRANT UPDATE(durability) ON {SCHEMA}.item_instance TO '{USER}'@'localhost';"
             f"GRANT INSERT ON {SCHEMA}.repair_fixture_receipt TO '{USER}'@'localhost';")
    # Pass the ephemeral local password via process environment, not command line.
    os.environ["MYSQL_PWD"]=pw
    client=["mysql","--no-defaults","--protocol=socket","--socket=/var/run/mysqld/mysqld.sock",
            "-u"+USER,"-N","-B",SCHEMA]
    p=dict(guid=42,account=7,epoch=11,revision=1,attempt=100,npc=999,item=900,entry=1234,
           slot=15,before=1000,cost=250,durability=0,maximum=100,prepared=20,
           token="11111111111111111111111111111111")
    tx,proof=effect(p)
    def snapshot():
        return [run(client,q) for q in ("SELECT * FROM characters ORDER BY guid;",
                "SELECT * FROM item_instance ORDER BY guid;", "SELECT * FROM character_inventory ORDER BY item;",
                "SELECT * FROM cosmic_character_owner_active;", "SELECT * FROM naxx_challenge_payment_attempt;",
                "SELECT * FROM repair_fixture_receipt;")]
    initial=snapshot()
    for field,value in (("account",8),("revision",2),("token","22222222222222222222222222222222"),
                        ("slot",16),("cost",251),("attempt",101),("durability",1)):
        bad=dict(p,**{field:value})
        run(client,effect(bad)[0],False)
        require(snapshot()==initial,"refused operation changed data: "+field)
    run(client,effect(p,True)[0],False)
    require(snapshot()==initial,"failed tail did not roll back")
    # Competing membership, then remove the synthetic fixture condition.
    run(admin,"INSERT INTO mail_items VALUES (77,900,42);")
    run(client,tx,False)
    require(snapshot()==initial,"mail membership refusal changed data")
    run(admin,"DELETE FROM mail_items WHERE item_guid=900;")
    # Actual CSA active slot, using exact schema; no runtime admission inferred.
    run(admin,"""INSERT INTO ip_alt_operation VALUES (301,42,7,1,0,0,1,1,43,1,1,1,10,1000,0,0,0,NULL,1);
                INSERT INTO ip_alt_active_operation VALUES (42,301);""")
    run(client,tx,False)
    require(snapshot()==initial,"CSA competing hold refusal changed data")
    run(admin,"DELETE FROM ip_alt_active_operation WHERE buyer_guid=42;")
    require(run(client,proof)=="0","receipt falsely proven before effect")
    run(client,tx)  # Positive client exit status, not Core async acknowledgement.
    require(run(client,proof)=="1","independent exact receipt proof failed")
    final=snapshot()
    require(run(client,"SELECT money FROM characters WHERE guid=42;")=="750","wrong debit")
    require(run(client,"SELECT durability FROM item_instance WHERE guid=900;")=="100","wrong durability")
    # All stored item columns and unrelated row unchanged, except target durability.
    old=initial[1].splitlines(); new=final[1].splitlines()
    require(len(old)==len(new)==2 and old[1]==new[1],"unrelated item changed")
    a=old[0].split("\t"); b=new[0].split("\t")
    require(len(a)==len(b)==14 and a[:11]==b[:11] and a[12:]==b[12:]
            and a[11]=="0" and b[11]=="100","unexpected item field change")
    require(initial[2]==final[2] and initial[4]==final[4],"inventory or original open attempt changed")
    require(run(client,"SELECT money FROM characters WHERE guid=43;")=="555","unrelated balance changed")
    run(client,tx,False)
    require(snapshot()==final,"duplicate changed data")
    require(run(client,proof)=="1","duplicate damaged receipt")
    # Readback is not authorization: a changed postimage invalidates proof.
    run(admin,"UPDATE item_instance SET durability=99 WHERE guid=900;")
    require(run(client,proof)=="0","stale postimage accepted")
    require(run(client,"SELECT COUNT(*) FROM repair_fixture_receipt;")=="1","receipt lost")
    print("PASS: real MySQL guarded one-item debit/durability/receipt, refusal, rollback, replay and independent postimage; original Challenge hold retained. No native writer, recovery or gameplay certification.")

if __name__=="__main__":
    main()
