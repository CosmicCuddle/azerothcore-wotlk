"""Disposable hosted-only MySQL check of the actual startup SQL predicates.
No server deployment, production database, native settlement effect or auto recovery.
"""
import itertools
import os
import pathlib
import subprocess

assert os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted"
assert os.environ.get("GITHUB_REPOSITORY") == "CosmicCuddle/azerothcore-wotlk"
assert os.environ.get("GITHUB_REF") == "refs/heads/test/alt-progression-disposable-mysql-20261216"
workspace = pathlib.Path(os.environ["GITHUB_WORKSPACE"])
tmp = pathlib.Path(os.environ["RUNNER_TEMP"])
core = workspace / "core"
env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("AC_", "MYSQL_"))}
subprocess.run(["sudo", "systemctl", "start", "mysql"], check=True, env=env, timeout=90)
base = ["mysql", "--no-defaults", "--protocol=socket", "--socket=/var/run/mysqld/mysqld.sock", "-uroot", "--batch", "--skip-column-names", "--raw"]
root = ["sudo"] + base
probe = subprocess.run(root + ["-e", "SELECT VERSION()"], env=env, capture_output=True, text=True, timeout=15)
if probe.returncode:
    root = base
    env["MYSQL_PWD"] = "root"  # fresh GitHub runner default; never external login
    probe = subprocess.run(root + ["-e", "SELECT VERSION()"], env=env, capture_output=True, text=True, timeout=15)
assert probe.returncode == 0, probe.stderr
assert probe.stdout.startswith("8."), probe.stdout
run_id, attempt = os.environ["GITHUB_RUN_ID"], os.environ["GITHUB_RUN_ATTEMPT"]
assert run_id.isascii() and run_id.isdecimal() and attempt.isascii() and attempt.isdecimal()
db = "cosmic_cthun_recovery_disposable_" + run_id + "_" + attempt
assert len(db) <= 64
def sql(statement, schema=None):
    args = root + (["--database=" + schema] if schema else [])
    result = subprocess.run(args, input=statement, text=True, env=env, capture_output=True, timeout=30)
    if result.returncode:
        raise RuntimeError(result.stderr)
    return result.stdout.strip()
assert sql("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME='" + db + "'") == "0"
sql("CREATE DATABASE `" + db + "`")
# Generate all queries from the original exact header, not copied predicates.
emitter = tmp / "cthun-startup-emit.cpp"
emitter.write_text(r'''#include "AltProgressionStartupRecovery.h"
#include <iostream>
using namespace Acore::AltProgressionStartupRecovery;
int main(){
 std::cout<<MetadataSql()<<'\n'<<ColumnsSql()<<'\n';
 for(int p=0;p<2;++p) for(int a=0;a<2;++a) for(int s=0;s<2;++s)
  std::cout<<PendingPredicate({bool(p),bool(a),bool(s),0})<<'\n';
}
''')
subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                "-I"+str(core/"src/server/database/Database"), str(emitter),
                "-o", str(tmp/"cthun-startup-emit")], check=True, timeout=60)
lines = subprocess.check_output([str(tmp/"cthun-startup-emit")], text=True).splitlines()
assert len(lines) == 10
metadata, columns = lines[:2]
predicates = dict(zip(itertools.product(range(2), repeat=3), lines[2:]))
checks = 0
def expect(statement, expected):
    global checks
    actual = sql(statement, db)
    assert actual == expected, (statement, actual, expected)
    checks += 1
def clear(p,a,s,expected):
    expect("SELECT IF((" + predicates[(p,a,s)] + "),1,0)", str(int(expected)))
try:
    expect(metadata, "0\t0\t0\t0\t0")
    expect(columns, "0")
    clear(0,0,0,True)
    for name in ("allocation","settlement"):
        p = core/"tests/character_services"/("alt_"+name+"_intent_candidate.sql")
        sql(p.read_text(), db)
    expect(metadata, "2\t2\t0\t1\t1")
    expect(columns, "2")
    clear(0,1,1,True)
    sql((core/"tests/character_services/alt_cthun_credit_recovery_candidate.sql").read_text(), db)
    expect(metadata,"3\t3\t1\t1\t1")  # partial pair must be refused by C++ reader
    sql((core/"tests/character_services/alt_cthun_reward_save_candidate.sql").read_text(), db)
    expect(metadata,"4\t4\t2\t1\t1")
    expect(columns,"4")
    clear(1,1,1,True)
    # Real candidate tables, synthetic receipts. No original game mutation.
    sql("INSERT INTO ip_alt_cthun_credit_recovery VALUES (1,1,1,10,20,7,220,'audit','reason','key','start','fresh','complete','credit',200,0)",db)
    clear(1,1,1,False)
    sql("UPDATE ip_alt_cthun_credit_recovery SET state=1",db)
    clear(1,1,1,True)
    sql("INSERT INTO ip_alt_cthun_reward_save VALUES (123,10,20,7,REPEAT('x',65),200,1,0,2,8,2,0)",db)
    clear(1,1,1,True)  # unverified reward evidence confers no grant
    sql("UPDATE ip_alt_cthun_reward_save SET marker_verified=1",db)
    clear(1,1,1,True)
    sql("INSERT INTO ip_alt_settlement_intent (allocation_domain,attempt_id,occurrence_sequence,character_guid,account_id,preparation_epoch,request_key,canonical_start,intent_payload,state) VALUES (1,1,1,10,20,7,'key','start','payload',0)",db)
    clear(1,1,1,False)
    sql("UPDATE ip_alt_settlement_intent SET state=1",db)
    clear(1,1,1,True)
    sql("UPDATE ip_alt_settlement_intent SET state=2,recovery_at=221,recovery_audit='review'",db)
    clear(1,1,1,True)
    # Test malformed state predicates on separate disposable, unconstrained
    # copies; never weaken actual candidate constraints.
    for table in ("ip_alt_cthun_credit_recovery","ip_alt_cthun_reward_save","ip_alt_allocation_intent","ip_alt_settlement_intent"):
        sql("RENAME TABLE "+table+" TO "+table+"_original",db)
        column="marker_verified" if table.endswith("reward_save") else "state"
        sql("CREATE TABLE "+table+" ("+column+" TINYINT NULL) ENGINE=InnoDB",db)
    cases=list(itertools.product((None,0,1,2,3),repeat=4))
    statements=[]
    for c,r,a,s in cases:
        for table,value in zip(("ip_alt_cthun_credit_recovery","ip_alt_cthun_reward_save","ip_alt_allocation_intent","ip_alt_settlement_intent"),(c,r,a,s)):
            statements.append("DELETE FROM "+table)
            statements.append("INSERT INTO "+table+" VALUES ("+("NULL" if value is None else str(value))+")")
        statements.append("SELECT IF(("+predicates[(1,1,1)]+"),1,0)")
    actual=sql(";\n".join(statements)+";",db).splitlines()
    expected=[str(int(c==1 and r in (0,1) and a in (1,2) and s in (1,2))) for c,r,a,s in cases]
    assert actual==expected
    checks+=len(cases)
    print(f"PASS {checks} native MySQL metadata/state predicate checks; not full settlement execution",flush=True)
finally:
    sql("DROP DATABASE `"+db+"`")
