#!/usr/bin/env bash
# CosmicCuddle - hosted-only, fresh schema. Never use on a realm or backup.
set -euo pipefail
test "${GITHUB_ACTIONS:-}" = true
test "${RUNNER_ENVIRONMENT:-}" = github-hosted
test "${GITHUB_REPOSITORY:-}" = CosmicCuddle/azerothcore-wotlk
test "${GITHUB_REF:-}" = refs/heads/test/alt-progression-disposable-mysql-20261216
test "$(git -C core rev-parse HEAD)" = 363bc343af50a5796d70c64f40e00bf826296fa5
test "$(git -C ip rev-parse HEAD)" = 1a88f7f0d7b3dc471ca7165137b0b7ad6063a043
test "$(git -C challenge rev-parse HEAD)" = 7b4b4b2f5ca5a5742637ef161236bdcfd445e490
sudo systemctl start mysql
ROOT=(sudo mysql --no-defaults --protocol=socket --socket=/var/run/mysqld/mysqld.sock -uroot)
if ! "${ROOT[@]}" -N -e 'SELECT 1' >/dev/null 2>&1; then
  ROOT=(env MYSQL_PWD=root mysql --no-defaults --protocol=socket --socket=/var/run/mysqld/mysqld.sock -uroot)
fi
mysql_root() { "${ROOT[@]}" "$@"; }
test "$(mysql_root -N -e 'SELECT VERSION()' | cut -d. -f1-2)" = 8.0
test "$(mysql_root -N -e 'SELECT @@bind_address')" = 127.0.0.1
port="$(mysql_root -N -e 'SELECT @@port')"
[[ "$port" =~ ^[0-9]+$ ]]
db=cosmic_repair_native_proof
test "$(mysql_root -N -e "SELECT COUNT(*) FROM information_schema.schemata WHERE schema_name='$db'")" = 0
test "$(mysql_root -N -e "SELECT COUNT(*) FROM mysql.user WHERE User='repairnative'")" = 0
mysql_root <<'SQL'
SET GLOBAL sql_mode='STRICT_ALL_TABLES,NO_ENGINE_SUBSTITUTION';
CREATE DATABASE cosmic_repair_native_proof CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
CREATE USER 'repairnative'@'127.0.0.1' IDENTIFIED BY 'repairnative';
CREATE USER 'repairnative'@'localhost' IDENTIFIED BY 'repairnative';
GRANT SELECT,INSERT,UPDATE,DELETE ON cosmic_repair_native_proof.* TO 'repairnative'@'127.0.0.1','repairnative'@'localhost';
SQL
test "$(mysql_root -N -e "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema='$db'")" = 0
for f in core/data/sql/base/db_characters/*.sql; do
  mysql_root "$db" < "$f"
done
test "$(mysql_root "$db" -N -e 'SELECT MAX(name) FROM updates')" = 2026_06_01_00.sql
for f in 2026_06_24_00.sql 2026_07_18_00.sql 2026_07_21_00.sql 2026_07_22_00.sql 2026_08_15_00.sql 2026_10_31_00.sql 2026_11_03_00.sql; do
  mysql_root "$db" < "core/data/sql/updates/db_characters/$f"
done
mysql_root "$db" < core/tests/character_services/managed_character_admission_candidate.sql
mysql_root "$db" < ip/tests/db_harness/alt_purchase_schema_candidate.sql
mysql_root "$db" < ip/tests/db_harness/alt_managed_purchase_schema_candidate.sql
mysql_root "$db" < challenge/development/stage-02/character_schema.sql
mysql_root "$db" < challenge/development/stage-03/character_pricing_schema.sql
mysql_root "$db" < control/tests/character_services/shared_service_admission_fixture.sql
# Real full statement catalogue prepares two TRUNCATE statements. Same
# exact table-specific permissions as previous real connector harness.
for table in guild_member_withdraw gm_ticket; do
  mysql_root -e "GRANT DROP ON $db.$table TO 'repairnative'@'127.0.0.1','repairnative'@'localhost'"
done
# Capture only synthetic schema statement error metadata on failure.
# No database password, SQL values or owner data in diagnostics.
mysql_root -e "UPDATE performance_schema.setup_consumers SET ENABLED='YES' WHERE NAME IN ('events_statements_current','events_statements_history_long')"
diagnostic() {
  mysql_root -N -B -e "SELECT EVENT_NAME,MYSQL_ERRNO,RETURNED_SQLSTATE,MESSAGE_TEXT FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO<>0 ORDER BY TIMER_START DESC LIMIT 25" || true
}
snapshot() {
  mysql_root "$db" -N -B -e "$1"
}

# Each matrix variant gets its own newly created database in a separate
# standard hosted job. No deletion/reuse of prior test identities.
scenario="${COSMIC_FIXTURE_SCENARIO:-consolidated}"
case "$scenario" in consolidated|terminal|evidence|frozen-effect) ;; *) exit 2 ;; esac
if [ "$scenario" != consolidated ]; then
  mysql_root "$db" < core/tests/character_services/repair_intent_fixture.sql
  mysql_root "$db" < core/tests/character_services/repair_quote_fixture.sql
  mysql_root "$db" < core/tests/character_services/repair_reconciliation_evidence_fixture.sql
  mysql_root "$db" < core/tests/character_services/repair_terminal_settlement_fixture.sql
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (77,42,'FrozenPaid',1000,'',0,1),(78,43,'FrozenHeld',1000,'',0,1),(79,44,'FrozenRate',1000,'',0,1),(80,45,'FrozenFail',1000,'',0,1),(81,46,'FrozenLocal',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (937,1234,77,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical paid'),
           (938,1234,78,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical held'),
           (939,1234,79,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical changed profile'),
           (940,1234,80,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical failed durability'),(941,1234,81,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical local failure');
INSERT INTO character_inventory VALUES (77,0,15,937),(78,0,15,938),(79,0,15,939),(80,0,15,940),(81,0,15,941);
INSERT INTO naxx_challenge_run VALUES (77,2,1),(78,2,1),(79,2,1),(80,2,1),(81,2,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (77,'cost-of-living',1,0,0,0),(78,'cost-of-living',1,0,0,0),(79,'cost-of-living',1,0,0,0),(80,'cost-of-living',1,0,0,0),(81,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (77,'cost-of-living',4,5,6,7,8,9,10),(78,'cost-of-living',4,5,6,7,8,9,10),(79,'cost-of-living',4,5,6,7,8,9,10),(80,'cost-of-living',4,5,6,7,8,9,10),(81,'cost-of-living',4,5,6,7,8,9,10);
DELIMITER //
CREATE TRIGGER fixture_frozen_effect_failure BEFORE UPDATE ON item_instance FOR EACH ROW
BEGIN
    IF OLD.guid=940 AND NEW.durability<>OLD.durability THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture canonical late durability failure';
    END IF;
END//
DELIMITER ;
SQL

  # Dedicated late failures for the original non-GM branches.
  case "$scenario" in
    terminal)
      mysql_root "$db" <<'SQL'
DELIMITER //
CREATE TRIGGER fixture_terminal_late_failure BEFORE UPDATE ON naxx_challenge_payment_attempt FOR EACH ROW
BEGIN
    IF OLD.guid=81 AND OLD.resolution=0 AND NEW.resolution=4 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture terminal late journal failure';
    END IF;
END//
DELIMITER ;
SQL
      mode=--terminal ;;
    evidence)
      mysql_root "$db" <<'SQL'
DELIMITER //
CREATE TRIGGER fixture_evidence_late_failure BEFORE INSERT ON repair_fixture_reconciliation FOR EACH ROW
BEGIN
    IF NEW.guid=81 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture evidence insert failure';
    END IF;
END//
DELIMITER ;
SQL
      mode=--evidence-failure ;;
    frozen-effect) mode=--frozen-effect ;;
  esac
  alternate_old() {
    snapshot 'SELECT * FROM characters WHERE guid NOT BETWEEN 77 AND 81 ORDER BY guid'
    snapshot 'SELECT * FROM item_instance WHERE owner_guid NOT BETWEEN 77 AND 81 ORDER BY guid'
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid NOT BETWEEN 77 AND 81 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid NOT BETWEEN 77 AND 81 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt WHERE guid NOT BETWEEN 77 AND 81 ORDER BY attempt_id'
  }
  old="$(alternate_old)"
  inv="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
  fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
  timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" "$mode" || { diagnostic; exit 1; }
  test "$old" = "$(alternate_old)"
  test "$inv" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
  test "$fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
  test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid IN (77,81) AND money=750) OR (guid BETWEEN 78 AND 80 AND money=1000)')" = 5
  test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid IN (937,941) AND durability=100) OR (guid BETWEEN 938 AND 940 AND durability=0)')" = 5
  test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt WHERE guid IN (77,81)')" = 2
  test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid IN (77,81) AND revision=2) OR (guid BETWEEN 78 AND 80 AND revision=1)')" = 5
  case "$scenario" in
    terminal)
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_terminal')" = 1
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_reconciliation')" = 2
      timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --terminal-restart
      mysql_root "$db" -e 'DROP TRIGGER fixture_terminal_late_failure' ;;
    evidence)
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_reconciliation')" = 1
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_terminal')" = 0
      timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --evidence-restart
      mysql_root "$db" -e 'DROP TRIGGER fixture_evidence_late_failure' ;;
    frozen-effect)
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_reconciliation')" = 1
      test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_terminal')" = 0 ;;
  esac
  echo "PASS independent fresh $scenario fixture and original unrelated records"
  exit 0
fi

# Capture all item columns except durability (the only permitted item change).
# Inventory and journal rows must be identical, not just matching row counts.
before_items="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
before_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
before_attempts="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE attempt_id<=102 ORDER BY attempt_id')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" || { diagnostic; exit 1; }
test "$before_items" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$before_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$before_attempts" = "$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE attempt_id<=102 ORDER BY attempt_id')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid=42 AND money=750) OR (guid IN (43,44) AND money=1000)')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid=900 AND durability=100) OR (guid IN (901,902) AND durability=0) OR (guid=903 AND durability=30)')" = 4
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid=42 AND revision=2) OR (guid IN (43,44) AND revision=1)')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt')" = 1
echo 'PASS external independent full item-column, inventory, original journal, balance, durability and fence comparison'

test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active')" = 6
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE guid BETWEEN 45 AND 47 AND money=1000000')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE guid BETWEEN 904 AND 906 AND durability=0')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM characters c WHERE c.guid BETWEEN 45 AND 47 AND ((EXISTS (SELECT 1 FROM ip_alt_active_operation a WHERE a.buyer_guid=c.guid)) XOR (EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt a WHERE a.open_guid=c.guid)))')" = 3
echo 'PASS independently verified mutually exclusive original durable holds and unchanged reservation-only effects'

# Seed additional read-only inspection cases only AFTER original effect and
# cross-admission assertions. All six original durable holds remain intact.
mysql_root "$db" <<'SQL'
INSERT INTO characters (guid,account,name,money,taximask,innTriggerId,online)
    VALUES (48,13,'ClearProof',1000,'',0,0),(49,14,'ChalOnly',1000,'',0,0),
           (50,15,'OwnerOnly',1000,'',0,0),(51,16,'IPOnly',1000,'',0,0),
           (52,17,'ResolvedTest',1000,'',0,0);
INSERT INTO cosmic_character_owner_epoch(guid,account_id,claim_token)
    VALUES (50,15,UNHEX('77777777777777777777777777777777'));
INSERT INTO cosmic_character_owner_active(guid,account_id,epoch,revision)
    SELECT guid,account_id,epoch,1 FROM cosmic_character_owner_epoch WHERE guid=50;
INSERT INTO naxx_challenge_run VALUES (49,3,1),(52,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (49,'cost-of-living',1,0,0,0),(52,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (49,'cost-of-living',4,4,4,4,4,4,4),(52,'cost-of-living',4,4,4,4,4,4,4);
INSERT INTO naxx_challenge_payment_attempt(attempt_id,guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)
    VALUES (201,49,4,999,999,1,250,1000,20);
INSERT INTO naxx_challenge_payment_attempt(attempt_id,guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at,resolution,resolved_at,reviewer_guid,review_note)
    VALUES (202,52,4,999,999,1,250,1000,20,1,21,52,'synthetic existing terminal fixture only');
INSERT INTO ip_alt_operation VALUES (3001,51,16,1,0,0,0,0,42,1,1,1,250,1000,0,0,0,NULL,1);
INSERT INTO ip_alt_active_operation VALUES (51,3001);
SQL
admission_snapshot() {
    snapshot 'SELECT * FROM cosmic_character_owner_active ORDER BY guid'
    snapshot 'SELECT * FROM ip_alt_active_operation ORDER BY buyer_guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
}
before_admission="$(admission_snapshot)"
# Distinct executable process: no reconstruction of old in-memory leases.
timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --inspect-restart
test "$before_admission" = "$(admission_snapshot)"
# Simulated missing expected schema only on this fresh runner DB. Rename
# back even if the read-only observer rejects unexpectedly; never delete.
mysql_root "$db" -e 'RENAME TABLE naxx_challenge_payment_attempt TO naxx_payment_attempt_fixture_hidden'
trap 'mysql_root "$db" -e "RENAME TABLE naxx_payment_attempt_fixture_hidden TO naxx_challenge_payment_attempt"' EXIT
timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --inspect-missing
timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --claim-missing || { diagnostic; exit 1; }
# Verify missing optional schema was rejected by metadata preflight, not
# by executing against the absent table and entering Core fatal handling.
test "$(mysql_root -N -B -e "SELECT COUNT(*) FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO IN (1054,1146)")" = 0
echo 'PASS metadata preflight refused missing schema without native missing-table/field error'
mysql_root "$db" -e 'RENAME TABLE naxx_payment_attempt_fixture_hidden TO naxx_challenge_payment_attempt'
trap - EXIT
test "$before_admission" = "$(admission_snapshot)"
echo 'PASS external durable hold/receipt snapshot unchanged across fresh observer and missing schema check'

# Positive atomic claim intentionally retains one new owner. Never
# change the preceding read-only observer's snapshot expectations.
before_old_holds="$(snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<>48 ORDER BY guid')"
before_payments="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
before_ip="$(snapshot 'SELECT * FROM ip_alt_active_operation ORDER BY buyer_guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --claim-restart || { diagnostic; exit 1; }
test "$before_old_holds" = "$(snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<>48 ORDER BY guid')"
test "$before_payments" = "$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
test "$before_ip" = "$(snapshot 'SELECT * FROM ip_alt_active_operation ORDER BY buyer_guid')"
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid=48 AND account_id=13 AND revision=1')" = 1
echo 'PASS independent old hold snapshots and exactly one new atomic claim; no attachment'

# Separate intent-only phase, after all existing reservation, admission
# and restart assertions have finished. Never change existing holds.
mysql_root "$db" < core/tests/character_services/repair_intent_fixture.sql
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (53,18,'IntentPaid',1000,'',0,1),(54,19,'IntentHeld',1000,'',0,1),(55,20,'IntentDiff',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (913,1234,53,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'committed'),
           (914,1234,54,18,1,'0 0 0 0 0',8,'1 2 3',0,99,'reserved'),
           (915,1234,55,19,1,'0 0 0 0 0',8,'1 2 3',0,99,'changed');
INSERT INTO character_inventory VALUES (53,0,15,913),(54,0,15,914),(55,0,15,915);
INSERT INTO naxx_challenge_run VALUES (53,3,1),(54,3,1),(55,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (53,'cost-of-living',1,0,0,0),(54,'cost-of-living',1,0,0,0),(55,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (53,'cost-of-living',4,4,4,4,4,4,4),(54,'cost-of-living',4,4,4,4,4,4,4),(55,'cost-of-living',4,4,4,4,4,4,4);
SQL
intent_old_holds="$(snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<53 ORDER BY guid')"
intent_old_attempts="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<53 ORDER BY attempt_id')"
intent_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
intent_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --intent-write || { diagnostic; exit 1; }
test "$intent_old_holds" = "$(snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<53 ORDER BY guid')"
test "$intent_old_attempts" = "$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<53 ORDER BY attempt_id')"
test "$intent_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$intent_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid=53 AND money=750) OR (guid IN (54,55) AND money=1000)')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid=913 AND durability=100) OR (guid=914 AND durability=0) OR (guid=915 AND durability=1)')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt WHERE attempt_id BETWEEN 253 AND 255')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE attempt_id BETWEEN 253 AND 255 AND resolution=0')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid=53 AND revision=2) OR (guid IN (54,55) AND revision=1)')" = 3
intent_state() {
    admission_snapshot
    snapshot 'SELECT * FROM repair_fixture_intent ORDER BY attempt_id'
    snapshot 'SELECT guid,money FROM characters ORDER BY guid'
    snapshot 'SELECT guid,durability FROM item_instance ORDER BY guid'
}
before_observer="$(intent_state)"
timeout 45 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --intent-observe || { diagnostic; exit 1; }
test "$before_observer" = "$(intent_state)"
echo 'PASS independent durable intent, exact committed/reserved/changed effects and unchanged fresh-process observation'

# Integrated coordinator phase fixture; independent new characters, no
# alteration of earlier intent, owner or payment records.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (56,21,'CoordPaid',1000,'',0,1),(57,22,'CoordHeld',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (916,1234,56,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'coordinator committed'),
           (917,1234,57,18,1,'0 0 0 0 0',8,'1 2 3',0,99,'coordinator held');
INSERT INTO character_inventory VALUES (56,0,15,916),(57,0,15,917);
INSERT INTO naxx_challenge_run VALUES (56,3,1),(57,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (56,'cost-of-living',1,0,0,0),(57,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (56,'cost-of-living',4,4,4,4,4,4,4),(57,'cost-of-living',4,4,4,4,4,4,4);
SQL
coord_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<56 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<56 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<56 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt WHERE guid<56 ORDER BY attempt_id'
    snapshot 'SELECT guid,money FROM characters WHERE guid<56 ORDER BY guid'
    snapshot 'SELECT guid,durability FROM item_instance WHERE owner_guid<56 ORDER BY guid'
}
coord_old="$(coord_old_state)"
coord_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
coord_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --intent-coordinator || { diagnostic; exit 1; }
test "$coord_old" = "$(coord_old_state)"
test "$coord_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$coord_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid=56 AND money=750) OR (guid=57 AND money=1000)')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid=916 AND durability=100) OR (guid=917 AND durability=0)')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE attempt_id BETWEEN 256 AND 257')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt WHERE attempt_id=256')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt WHERE attempt_id=257')" = 0
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE attempt_id BETWEEN 256 AND 257 AND resolution=0')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid=56 AND revision=2) OR (guid=57 AND revision=1)')" = 2
echo 'PASS independent same-lane coordinator effects and retained original holds; no release'

# Bounded shared ordinary-save proof. Separate owners, no existing holds
# cleared or modified. Real prepared full-row item update versus repair hold.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (58,23,'FullBlocked',1000,'',0,1),(59,24,'FullFirst',1000,'',0,1),(60,25,'MoneyBlocked',1000,'',0,1),(61,26,'MoneyFirst',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (918,1234,58,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'ordinary save'),
           (919,1234,59,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'ordinary save'),
           (920,1234,60,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'ordinary save'),
           (921,1234,61,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'ordinary save');
INSERT INTO character_inventory VALUES (58,0,15,918),(59,0,15,919),(60,0,15,920),(61,0,15,921);
INSERT INTO naxx_challenge_run VALUES (58,3,1),(59,3,1),(60,3,1),(61,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (58,'cost-of-living',1,0,0,0),(59,'cost-of-living',1,0,0,0),(60,'cost-of-living',1,0,0,0),(61,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (58,'cost-of-living',4,4,4,4,4,4,4),(59,'cost-of-living',4,4,4,4,4,4,4),(60,'cost-of-living',4,4,4,4,4,4,4),(61,'cost-of-living',4,4,4,4,4,4,4);
SQL
ordinary_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<58 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<58 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<58 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
    snapshot 'SELECT guid,money FROM characters WHERE guid<58 ORDER BY guid'
    snapshot 'SELECT guid,durability FROM item_instance WHERE owner_guid<58 ORDER BY guid'
}
ordinary_old="$(ordinary_old_state)"
ordinary_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
ordinary_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --shared-ordinary-save || { diagnostic; exit 1; }
test "$ordinary_old" = "$(ordinary_old_state)"
test "$ordinary_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$ordinary_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid IN (58,59,60) AND money=1000) OR (guid=61 AND money=900)')" = 4
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid IN (918,920,921) AND durability=0) OR (guid=919 AND durability=1)')" = 4
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_full_save WHERE save_id IN (5058,5059,5060,5061) AND save_id=5059 AND ok=1')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_full_save WHERE save_id IN (5058,5059,5060,5061)')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_money_save WHERE save_id IN (5058,5059,5060,5061) AND save_id=5061 AND outcome=1')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_money_save WHERE save_id IN (5058,5059,5060,5061)')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE attempt_id BETWEEN 258 AND 261')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE attempt_id IN (258,260) AND resolution=0')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE attempt_id BETWEEN 258 AND 261')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid IN (58,60) AND revision=1) OR (guid IN (59,61) AND revision=2)')" = 4
echo 'PASS independent ordinary-save hold exclusion and positive save-first effects; prior records and item fields preserved'

# Real generated IDs, canonical zero offer. No effect or release.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (62,27,'GeneratedA',1000,'',0,1),(63,28,'GeneratedB',1000,'',0,1),(64,29,'StaleKey',1000,'',0,1),(65,30,'FailedKey',1000,'',0,1),(66,31,'KeyRaceA',1000,'',0,1),(67,32,'KeyRaceB',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (922,1234,62,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'generated key'),
           (923,1234,63,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'generated key'),
           (924,1234,64,17,1,'0 0 0 0 0',8,'1 2 3',1,99,'stale image'),
           (925,1234,65,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'intent failure'),
           (926,1234,66,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'concurrent A'),
           (927,1234,67,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'concurrent B');
INSERT INTO character_inventory VALUES (62,0,15,922),(63,0,15,923),(64,0,15,924),(65,0,15,925),(66,0,15,926),(67,0,15,927);
INSERT INTO naxx_challenge_run VALUES (62,3,1),(63,3,1),(64,3,1),(65,3,1),(66,3,1),(67,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (62,'cost-of-living',1,0,0,0),(63,'cost-of-living',1,0,0,0),(64,'cost-of-living',1,0,0,0),(65,'cost-of-living',1,0,0,0),(66,'cost-of-living',1,0,0,0),(67,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (62,'cost-of-living',4,4,4,4,4,4,4),(63,'cost-of-living',4,4,4,4,4,4,4),(64,'cost-of-living',4,4,4,4,4,4,4),(65,'cost-of-living',4,4,4,4,4,4,4),(66,'cost-of-living',4,4,4,4,4,4,4),(67,'cost-of-living',4,4,4,4,4,4,4);
DELIMITER //
CREATE TRIGGER fixture_generated_intent_failure BEFORE INSERT ON repair_fixture_intent FOR EACH ROW
BEGIN
    IF NEW.guid=65 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture generated intent second insert failure';
    END IF;
END//
DELIMITER ;
SQL
generated_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<62 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<62 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<62 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
}
generated_old="$(generated_old_state)"
generated_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
generated_items="$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
generated_money="$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --generated-attempt | tee "$RUNNER_TEMP/generated-attempt.log" || { diagnostic; exit 1; }
test "$generated_old" = "$(generated_old_state)"
test "$generated_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$generated_items" = "$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
test "$generated_money" = "$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
# Per-owner actual acknowledgement and exact durable outcome.
ack_line="$(grep '^GENERATED_CONCURRENT_ACK 66=[01] 67=[01]$' "$RUNNER_TEMP/generated-attempt.log")"
[[ "$ack_line" =~ ^GENERATED_CONCURRENT_ACK\ 66=([01])\ 67=([01])$ ]]
ack66="${BASH_REMATCH[1]}"
ack67="${BASH_REMATCH[2]}"
expected=$((2 + ack66 + ack67))
test "$expected" -ge 3
for guid in 66 67; do
    ack="$ack66"
    if test "$guid" = 67; then ack="$ack67"; fi
    test "$(snapshot "SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid=$guid")" = "$ack"
    test "$(snapshot "SELECT COUNT(*) FROM repair_fixture_intent WHERE guid=$guid")" = "$ack"
    if test "$ack" = 0; then
        test "$(mysql_root -N -B -e "SELECT COUNT(*) FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO=1213 AND SQL_TEXT LIKE '%naxx_challenge_payment_attempt%' AND SQL_TEXT LIKE '%guid=$guid %'")" != 0 || { diagnostic; exit 1; }
        echo "Verified native deadlock victim $guid, original negative acknowledgement and no durable reservation"
    fi
done
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid>=62')" = "$expected"
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE guid>=62')" = "$expected"
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent i JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id JOIN cosmic_character_owner_active a ON a.guid=i.guid AND a.account_id=i.account_id AND a.epoch=i.epoch AND a.revision=i.prior_revision WHERE i.guid IN (62,63,66,67) AND j.guid=i.guid AND j.service_kind=4 AND j.offer_id=0 AND j.quantity=1 AND j.npc_guid=i.npc_guid AND j.copper=i.cost AND j.balance_before=i.before_money AND j.prepared_at=i.prepared_at AND j.resolution=0 AND j.open_guid=i.guid')" = "$expected"
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 62 AND 67 AND revision=1')" = 6
test "$(mysql_root -N -B -e "SELECT COUNT(*) FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO=1644 AND MESSAGE_TEXT='fixture generated intent second insert failure'")" != 0
echo 'PASS independent original generated key binding, second INSERT failure rollback and unchanged prior records/item/money'

# Generated reservation through existing coordinator; no debit/release.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (68,33,'BoundKey',1000,'',0,1),(69,34,'BlockedKey',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (928,1234,68,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'bound coordinator'),
           (929,1234,69,17,1,'0 0 0 0 0',8,'1 2 3',1,99,'stale coordinator');
INSERT INTO character_inventory VALUES (68,0,15,928),(69,0,15,929);
INSERT INTO naxx_challenge_run VALUES (68,3,1),(69,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (68,'cost-of-living',1,0,0,0),(69,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (68,'cost-of-living',4,4,4,4,4,4,4),(69,'cost-of-living',4,4,4,4,4,4,4);
SQL
bound_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<68 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<68 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<68 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
}
bound_old="$(bound_old_state)"
bound_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
bound_items="$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
bound_money="$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --generated-coordinator || { diagnostic; exit 1; }
test "$bound_old" = "$(bound_old_state)"
test "$bound_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$bound_items" = "$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
test "$bound_money" = "$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid>=68')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE guid>=68')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent i JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id JOIN cosmic_character_owner_active a ON a.guid=i.guid AND a.account_id=i.account_id AND a.epoch=i.epoch AND a.revision=i.prior_revision WHERE i.guid=68 AND j.guid=i.guid AND j.service_kind=4 AND j.offer_id=0 AND j.quantity=1 AND j.npc_guid=i.npc_guid AND j.copper=i.cost AND j.balance_before=i.before_money AND j.prepared_at=i.prepared_at AND j.resolution=0 AND j.open_guid=i.guid')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid IN (68,69) AND revision=1')" = 2
echo 'PASS independent generated coordinator identity, exact unchanged effects and retained original owner holds'

# Frozen quote evidence: exact schema 2 and 3, original profile mismatch.
mysql_root "$db" < core/tests/character_services/repair_quote_fixture.sql
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (70,35,'QuoteAuto',1000,'',0,1),(71,36,'QuoteFull',1000,'',0,1),(72,37,'QuoteRate',1000,'',0,1),(73,38,'QuoteReason',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (930,1234,70,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'quote automatic'),
           (931,1234,71,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'quote overrides'),
           (932,1234,72,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'stale rate'),
           (933,1234,73,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'stale reason');
INSERT INTO character_inventory VALUES (70,0,15,930),(71,0,15,931),(72,0,15,932),(73,0,15,933);
INSERT INTO naxx_challenge_run VALUES (70,2,1),(71,3,1),(72,2,1),(73,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (70,'cost-of-living',1,0,0,0),(71,'cost-of-living',1,0,0,0),(72,'cost-of-living',1,0,0,0),(73,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (70,'cost-of-living',4,5,6,7,8,9,10),(71,'cost-of-living',4,5,6,7,8,9,10),(72,'cost-of-living',4,5,6,7,8,9,11),(73,'cost-of-living',4,5,6,7,8,9,10);
INSERT INTO naxx_challenge_cost_override VALUES
    (71,7,2,1,123,456,2,'Reviewed trainer'),(71,7,2,2,124,457,4,'Reviewed vendor'),
    (73,7,2,1,123,456,2,'Different trainer'),(73,7,2,2,124,457,4,'Reviewed vendor');
SQL
quote_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<70 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<70 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<70 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
    snapshot 'SELECT * FROM naxx_challenge_cost_profile WHERE guid<70 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_cost_override ORDER BY guid,offer_kind,npc_entry,offer_id'
}
quote_old="$(quote_old_state)"
quote_items="$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
quote_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
quote_money="$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --frozen-quote || { diagnostic; exit 1; }
test "$quote_old" = "$(quote_old_state)"
test "$quote_items" = "$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
test "$quote_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$quote_money" = "$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid>=70')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE guid>=70')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_quote')" = 2
test "$(snapshot "SELECT COUNT(*) FROM repair_fixture_quote v JOIN repair_fixture_intent i ON i.attempt_id=v.attempt_id JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id WHERE i.guid IN (70,71) AND j.guid=i.guid AND j.offer_id=0 AND j.resolution=0 AND j.open_guid=i.guid AND v.request_id=i.guid+7000 AND v.attachment_generation=2 AND v.activated_at=1 AND v.npc_entry=123 AND v.map_id=0 AND v.instance_id=0 AND ((i.guid=70 AND v.profile_image=BINARY '2:1:0:4:5:6:7:8:9:10') OR (i.guid=71 AND v.profile_image=BINARY '3:1:7:4:5:6:7:8:9:10|1,123,456,2,Reviewed trainer|2,124,457,4,Reviewed vendor'))")" = 2
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 70 AND 73 AND revision=1')" = 4
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_cost_profile WHERE guid IN (70,71,72) AND repair_quarters=11')" = 3
echo 'PASS independent exact frozen quotes, stale reservation rollback, changed current profile and unchanged money/item/previous records'

# Frozen quote and original generated ID through the existing coordinator.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (74,39,'FrozenAuto',1000,'',0,1),(75,40,'FrozenFull',1000,'',0,1),(76,41,'FrozenStale',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (934,1234,74,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'frozen coordinator automatic'),
           (935,1234,75,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'frozen coordinator overrides'),
           (936,1234,76,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'frozen coordinator stale');
INSERT INTO character_inventory VALUES (74,0,15,934),(75,0,15,935),(76,0,15,936);
INSERT INTO naxx_challenge_run VALUES (74,2,1),(75,3,1),(76,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (74,'cost-of-living',1,0,0,0),(75,'cost-of-living',1,0,0,0),(76,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (74,'cost-of-living',4,5,6,7,8,9,10),(75,'cost-of-living',4,5,6,7,8,9,10),(76,'cost-of-living',4,5,6,7,8,9,10);
INSERT INTO naxx_challenge_cost_override VALUES
    (75,7,2,1,123,456,2,'Reviewed trainer'),(75,7,2,2,124,457,4,'Reviewed vendor'),
    (76,7,2,1,123,456,2,'Different trainer'),(76,7,2,2,124,457,4,'Reviewed vendor');
SQL
frozen_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<74 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<74 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<74 ORDER BY attempt_id'
    snapshot 'SELECT v.* FROM repair_fixture_quote v JOIN repair_fixture_intent i ON i.attempt_id=v.attempt_id WHERE i.guid<74 ORDER BY v.attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id'
    snapshot 'SELECT * FROM naxx_challenge_cost_profile ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_cost_override ORDER BY guid,offer_kind,npc_entry,offer_id'
}
frozen_old="$(frozen_old_state)"
frozen_items="$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
frozen_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
frozen_money="$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --frozen-coordinator || { diagnostic; exit 1; }
test "$frozen_old" = "$(frozen_old_state)"
test "$frozen_items" = "$(snapshot 'SELECT * FROM item_instance ORDER BY guid')"
test "$frozen_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$frozen_money" = "$(snapshot 'SELECT guid,money FROM characters ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid>=74')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE guid>=74')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_quote')" = 4
test "$(snapshot "SELECT COUNT(*) FROM repair_fixture_quote v JOIN repair_fixture_intent i ON i.attempt_id=v.attempt_id JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id JOIN cosmic_character_owner_active a ON a.guid=i.guid AND a.account_id=i.account_id AND a.epoch=i.epoch AND a.revision=i.prior_revision WHERE i.guid IN (74,75) AND j.guid=i.guid AND j.offer_id=0 AND j.resolution=0 AND j.open_guid=i.guid AND v.request_id=i.guid+8100 AND v.attachment_generation=2 AND v.activated_at=1 AND v.npc_entry=123 AND v.map_id=0 AND v.instance_id=0 AND ((i.guid=74 AND v.profile_image=BINARY '2:1:0:4:5:6:7:8:9:10') OR (i.guid=75 AND v.profile_image=BINARY '3:1:7:4:5:6:7:8:9:10|1,123,456,2,Reviewed trainer|2,124,457,4,Reviewed vendor'))")" = 2
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 74 AND 76 AND revision=1')" = 3
echo 'PASS independent frozen coordinator quote/identity and original holds; no changes to money, item, profile or earlier records'

# Canonical frozen payment effect, same existing coordinator and original
# generated identity. No reconciliation, terminal transition or release.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (77,42,'FrozenPaid',1000,'',0,1),(78,43,'FrozenHeld',1000,'',0,1),(79,44,'FrozenRate',1000,'',0,1),(80,45,'FrozenFail',1000,'',0,1),(81,46,'FrozenLocal',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (937,1234,77,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical paid'),
           (938,1234,78,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical held'),
           (939,1234,79,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical changed profile'),
           (940,1234,80,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical failed durability'),(941,1234,81,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'canonical local failure');
INSERT INTO character_inventory VALUES (77,0,15,937),(78,0,15,938),(79,0,15,939),(80,0,15,940),(81,0,15,941);
INSERT INTO naxx_challenge_run VALUES (77,2,1),(78,2,1),(79,2,1),(80,2,1),(81,2,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (77,'cost-of-living',1,0,0,0),(78,'cost-of-living',1,0,0,0),(79,'cost-of-living',1,0,0,0),(80,'cost-of-living',1,0,0,0),(81,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (77,'cost-of-living',4,5,6,7,8,9,10),(78,'cost-of-living',4,5,6,7,8,9,10),(79,'cost-of-living',4,5,6,7,8,9,10),(80,'cost-of-living',4,5,6,7,8,9,10),(81,'cost-of-living',4,5,6,7,8,9,10);
DELIMITER //
CREATE TRIGGER fixture_frozen_effect_failure BEFORE UPDATE ON item_instance FOR EACH ROW
BEGIN
    IF OLD.guid=940 AND NEW.durability<>OLD.durability THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture canonical late durability failure';
    END IF;
END//
DELIMITER ;
SQL
effect_old_state() {
    snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<77 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<77 ORDER BY attempt_id'
    snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<77 ORDER BY attempt_id'
    snapshot 'SELECT v.* FROM repair_fixture_quote v JOIN repair_fixture_intent i ON i.attempt_id=v.attempt_id WHERE i.guid<77 ORDER BY v.attempt_id'
    snapshot 'SELECT * FROM repair_fixture_receipt WHERE guid<77 ORDER BY attempt_id'
    snapshot 'SELECT * FROM naxx_challenge_cost_profile WHERE guid<77 ORDER BY guid'
    snapshot 'SELECT * FROM naxx_challenge_cost_override ORDER BY guid,offer_kind,npc_entry,offer_id'
    snapshot 'SELECT guid,money FROM characters WHERE guid<77 ORDER BY guid'
    snapshot 'SELECT guid,durability FROM item_instance WHERE owner_guid<77 ORDER BY guid'
}
effect_old="$(effect_old_state)"
effect_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
effect_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
mysql_root "$db" < core/tests/character_services/repair_reconciliation_evidence_fixture.sql
mysql_root "$db" < core/tests/character_services/repair_terminal_settlement_fixture.sql
# Fresh hosted schema only. Observe actual distinct InnoDB row-lock waiters,
# not sleeps or sequential transactions. Narrow read-only metadata grants.
mysql_root <<'SQL'
GRANT SELECT ON performance_schema.data_locks TO 'repairnative'@'127.0.0.1','repairnative'@'localhost';
GRANT SELECT ON performance_schema.data_lock_waits TO 'repairnative'@'127.0.0.1','repairnative'@'localhost';
SQL
mysql_root "$db" <<'SQL'
DELIMITER //
CREATE TRIGGER fixture_terminal_race_gate AFTER UPDATE ON naxx_challenge_payment_attempt FOR EACH ROW
BEGIN
    IF OLD.resolution=0 AND ((OLD.guid=77 AND NEW.resolution=4) OR (OLD.guid=81 AND NEW.resolution=2)) THEN
        IF COALESCE(GET_LOCK('cosmic_fixture_terminal_race_gate',15),0)<>1 THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture terminal race gate timeout';
        END IF;
        DO RELEASE_LOCK('cosmic_fixture_terminal_race_gate');
    END IF;
END//
DELIMITER ;
SQL
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --terminal-race || { diagnostic; exit 1; }
mysql_root "$db" -e 'DROP TRIGGER fixture_terminal_race_gate'
mysql_root <<'SQL'
REVOKE SELECT ON performance_schema.data_locks FROM 'repairnative'@'127.0.0.1','repairnative'@'localhost';
REVOKE SELECT ON performance_schema.data_lock_waits FROM 'repairnative'@'127.0.0.1','repairnative'@'localhost';
SQL
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_terminal')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_reconciliation')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_terminal t JOIN repair_fixture_reconciliation e ON e.attempt_id=t.evidence_attempt JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision JOIN naxx_challenge_payment_attempt p ON p.attempt_id=t.attempt_id AND p.guid=e.guid WHERE e.guid=77 AND p.resolution=4 AND p.open_guid IS NULL AND p.reviewer_guid IS NULL AND p.review_note IS NULL AND p.resolved_at=t.resolved_at AND t.resolved_at=p.prepared_at+1')" = 1
echo 'PASS independent terminal evidence and retained durable owner claim'
test "$(snapshot "SELECT COUNT(*) FROM repair_fixture_reconciliation e JOIN repair_fixture_receipt r ON r.attempt_id=e.attempt_id JOIN cosmic_character_owner_active o ON o.guid=e.guid AND o.account_id=e.account_id AND o.epoch=e.epoch AND o.revision=e.settled_revision JOIN naxx_challenge_payment_attempt p ON p.attempt_id=e.attempt_id AND p.guid=e.guid WHERE e.guid=81 AND e.account_id=46 AND p.resolution=2 AND p.open_guid IS NULL AND p.resolved_at=p.prepared_at+2 AND p.reviewer_guid=9999 AND p.review_note='fixture reviewed applied' AND NOT EXISTS (SELECT 1 FROM repair_fixture_terminal t WHERE t.attempt_id=e.attempt_id)")" = 1
echo 'PASS independent human and machine winner evidence, original receipts and retained durable owner claims'

test "$effect_old" = "$(effect_old_state)"
test "$effect_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$effect_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE (guid IN (77,81) AND money=750) OR (guid BETWEEN 78 AND 80 AND money=1000)')" = 5
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid IN (937,941) AND durability=100) OR (guid BETWEEN 938 AND 940 AND durability=0)')" = 5
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_intent WHERE guid BETWEEN 77 AND 81')" = 5
test "$(snapshot "SELECT COUNT(*) FROM repair_fixture_quote v JOIN repair_fixture_intent i ON i.attempt_id=v.attempt_id JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id WHERE i.guid BETWEEN 77 AND 81 AND j.guid=i.guid AND j.service_kind=4 AND j.offer_id=0 AND j.quantity=1 AND j.npc_guid=i.npc_guid AND j.copper=i.cost AND j.balance_before=i.before_money AND j.prepared_at=i.prepared_at AND ((i.guid=77 AND j.resolution=4 AND j.open_guid IS NULL) OR (i.guid=81 AND j.resolution=2 AND j.open_guid IS NULL) OR (i.guid BETWEEN 78 AND 80 AND j.resolution=0 AND j.open_guid=i.guid)) AND v.request_id=i.guid+9100 AND v.attachment_generation=2 AND v.activated_at=1 AND v.npc_entry=123 AND v.map_id=0 AND v.instance_id=0 AND v.profile_image=BINARY '2:1:0:4:5:6:7:8:9:10'")" = 5
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid BETWEEN 77 AND 81')" = 5
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt WHERE guid BETWEEN 77 AND 81')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_receipt r JOIN repair_fixture_intent i ON i.attempt_id=r.attempt_id WHERE r.guid IN (77,81) AND r.guid=i.guid AND r.account_id=i.account_id AND r.epoch=i.epoch AND r.prior_revision=i.prior_revision AND r.settled_revision=i.prior_revision+1 AND r.claim_token=i.claim_token AND r.npc_guid=i.npc_guid AND r.item_guid=i.item_guid AND r.item_entry=i.item_entry AND r.slot=i.slot AND r.before_money=i.before_money AND r.cost=i.cost AND r.before_durability=i.before_durability AND r.after_durability=i.after_durability AND r.prepared_at=i.prepared_at')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid IN (77,81) AND revision=2) OR (guid BETWEEN 78 AND 80 AND revision=1)')" = 5
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_cost_profile WHERE (guid=79 AND repair_quarters=11) OR (guid IN (77,78,80,81) AND repair_quarters=10)')" = 5
test "$(mysql_root -N -B -e "SELECT COUNT(*) FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO=1644 AND MESSAGE_TEXT='fixture canonical late durability failure'")" != 0
echo 'PASS independent canonical effect, exact receipt and retained original journal; refused/late-failed effects unchanged'

# Owner reservations and bounded damage-only producer fixture.
# All synthetic names must fit the unchanged characters.name schema.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
 VALUES (82,47,'OwnerProofA',1000,'',0,1),(83,48,'OwnerProofB',1000,'',0,1),
 (84,49,'OwnerProofC',1000,'',0,1),(85,50,'OwnerProofD',1000,'',0,1),
 (86,51,'ProdProofA',1000,'',0,1),(87,52,'ProdProofB',1000,'',0,1),(88,53,'ProdProofC',1000,'',0,1),(89,54,'ProdProofD',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
 VALUES (942,1234,82,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'producer preimage');
INSERT INTO character_inventory VALUES (82,0,15,942);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
 VALUES (946,1234,84,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'group producer preimage');
INSERT INTO character_inventory VALUES (84,0,15,946);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
 VALUES (947,1234,86,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'typed producer'),
 (948,1234,87,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'stale producer'),
 (949,1234,88,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'late failure producer'),
 (950,1234,89,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'fresh release drift');
INSERT INTO character_inventory VALUES (86,0,15,947),(87,0,15,948),(88,0,15,949),(89,0,15,950);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
 VALUES (943,1234,82,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'mail conflict'),
 (944,1234,82,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'auction conflict'),
 (945,1234,82,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'guild conflict');
INSERT INTO character_inventory VALUES (82,0,12,943),(82,0,13,944),(82,0,14,945);
INSERT INTO mail_items(mail_id,item_guid,receiver) VALUES (943,943,83);
INSERT INTO auctionhouse(id,itemguid,itemowner) VALUES (944,944,82);
INSERT INTO guild_bank_item(guildid,TabId,SlotId,item_guid) VALUES (945,0,0,945);
SQL
mysql_root "$db" < core/tests/character_services/repair_producer_update_fixture.sql
mysql_root "$db" <<'SQL'
DELIMITER //
CREATE TRIGGER fixture_producer_late_failure BEFORE UPDATE ON item_instance FOR EACH ROW
BEGIN
    IF OLD.guid=949 AND NEW.durability<>OLD.durability THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture producer late durability failure';
    END IF;
END//
DELIMITER ;
SQL
owner_mail="$(snapshot 'SELECT * FROM mail_items ORDER BY item_guid')"
owner_auction="$(snapshot 'SELECT * FROM auctionhouse ORDER BY id')"
owner_guild="$(snapshot 'SELECT * FROM guild_bank_item ORDER BY guildid,TabId,SlotId')"
owner_items="$(snapshot 'SELECT * FROM item_instance WHERE guid NOT IN (947,950) ORDER BY guid')"
owner_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
owner_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
owner_journal="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
timeout 60 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --producer-owners || { diagnostic; exit 1; }
test "$owner_items" = "$(snapshot 'SELECT * FROM item_instance WHERE guid NOT IN (947,950) ORDER BY guid')"
test "$owner_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE guid=947 AND durability=20')" = 1
 test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE guid=950 AND durability=19')" = 1
test "$owner_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$owner_journal" = "$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE ((guid=82 AND account_id=47) OR (guid=83 AND account_id=48) OR (guid=84 AND account_id=49) OR (guid=85 AND account_id=50)) AND revision=1')" = 4
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE guid BETWEEN 82 AND 89 AND money=1000')" = 8
test "$(snapshot 'SELECT COUNT(*) FROM repair_producer_update_fixture')" = 2
test "$(snapshot 'SELECT COUNT(*) FROM repair_producer_update_fixture p JOIN cosmic_character_owner_active o ON o.guid=p.guid AND o.account_id=p.account_id AND o.epoch=p.epoch AND o.revision=p.settled_revision JOIN cosmic_character_owner_epoch e ON e.epoch=p.epoch AND e.claim_token=p.claim_token WHERE p.operation_id=9286 AND p.guid=86 AND p.account_id=51 AND p.prior_revision=1 AND p.settled_revision=2 AND p.item_guid=947 AND p.item_entry=1234 AND p.slot=15 AND p.before_durability=30 AND p.after_durability=20')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE (guid=86 AND account_id=51 AND revision=2) OR (guid=87 AND account_id=52 AND revision=1) OR (guid=88 AND account_id=53 AND revision=1) OR (guid=89 AND account_id=54 AND revision=2)')" = 4
test "$(mysql_root -N -B -e "SELECT COUNT(*) FROM performance_schema.events_statements_history_long WHERE CURRENT_SCHEMA='cosmic_repair_native_proof' AND MYSQL_ERRNO=1644 AND MESSAGE_TEXT='fixture producer late durability failure'")" != 0
test "$(snapshot 'SELECT COUNT(*) FROM repair_producer_update_fixture p JOIN cosmic_character_owner_active o ON o.guid=p.guid AND o.account_id=p.account_id AND o.epoch=p.epoch AND o.revision=p.settled_revision JOIN cosmic_character_owner_epoch e ON e.epoch=p.epoch AND e.claim_token=p.claim_token WHERE p.operation_id=9289 AND p.guid=89 AND p.account_id=54 AND p.prior_revision=1 AND p.settled_revision=2 AND p.item_guid=950 AND p.item_entry=1234 AND p.slot=15 AND p.before_durability=30 AND p.after_durability=20')" = 1
echo 'PASS independent producer exact durability receipts, drift and late rollback, other item fields unchanged'
echo 'PASS independent group reservation and producer update preserve unrelated items, inventory, money and payment journal'

test "$owner_mail" = "$(snapshot 'SELECT * FROM mail_items ORDER BY item_guid')"
test "$owner_auction" = "$(snapshot 'SELECT * FROM auctionhouse ORDER BY id')"
test "$owner_guild" = "$(snapshot 'SELECT * FROM guild_bank_item ORDER BY guildid,TabId,SlotId')"
echo 'PASS independent conflicting membership records unchanged'

# Real pool publication observation; no character data mutation.
timeout 60 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --pool-publication || { diagnostic; exit 1; }

# Negative unpublished cancellation cases use distinct synthetic owners,
# after all preceding independent snapshots have been checked.
mysql_root "$db" <<'SQL'
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
    VALUES (90,55,'CancelDrift',1000,'',0,1),(91,56,'CancelOwner',1000,'',0,1),(92,57,'CancelLate',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (951,1234,90,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'unpublished preproof drift'),
           (952,1234,91,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'unpublished owner refusal'),
           (953,1234,92,17,1,'0 0 0 0 0',8,'1 2 3',30,99,'unpublished postproof drift');
INSERT INTO character_inventory VALUES (90,0,15,951),(91,0,15,952),(92,0,15,953);
SQL
negative_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
negative_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
negative_payments="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
negative_intents="$(snapshot 'SELECT * FROM repair_fixture_intent ORDER BY attempt_id')"
negative_receipts="$(snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --unpublished-negative || { diagnostic; exit 1; }
test "$negative_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$negative_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$negative_payments" = "$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt ORDER BY attempt_id')"
test "$negative_intents" = "$(snapshot 'SELECT * FROM repair_fixture_intent ORDER BY attempt_id')"
test "$negative_receipts" = "$(snapshot 'SELECT * FROM repair_fixture_receipt ORDER BY attempt_id')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE guid BETWEEN 90 AND 92 AND money=1000')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 90 AND 92 AND account_id=guid-35 AND revision=1')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE (guid IN (951,953) AND durability=29) OR (guid=952 AND durability=30)')" = 3
echo 'PASS independent negative unpublished cancellation: original owner revisions, no payment, only injected durability changes'

# Successor cancellation path: preserve the complete earlier record set.
# Only fresh synthetic GUIDs 1201-1212 are used. Retain every durable
# result; do not reset the schema, journal, owner slots or character data.
no_debit_old_state() {
  snapshot 'SELECT * FROM characters WHERE guid<1201 OR guid>1212 ORDER BY guid'
  snapshot 'SELECT * FROM item_instance WHERE owner_guid<1201 OR owner_guid>1212 ORDER BY guid'
  snapshot 'SELECT * FROM cosmic_character_owner_active WHERE guid<1201 OR guid>1212 ORDER BY guid'
  snapshot 'SELECT * FROM cosmic_character_owner_epoch WHERE guid<1201 OR guid>1212 ORDER BY epoch'
  snapshot 'SELECT * FROM cosmic_character_owner_release WHERE guid<1201 OR guid>1212 ORDER BY epoch'
  snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE guid<1201 OR guid>1212 ORDER BY attempt_id'
  snapshot 'SELECT * FROM repair_fixture_intent WHERE guid<1201 OR guid>1212 ORDER BY attempt_id'
  snapshot 'SELECT q.* FROM repair_fixture_quote q JOIN repair_fixture_intent i ON i.attempt_id=q.attempt_id WHERE i.guid<1201 OR i.guid>1212 ORDER BY q.attempt_id'
  snapshot 'SELECT * FROM repair_fixture_receipt WHERE guid<1201 OR guid>1212 ORDER BY attempt_id'
  snapshot 'SELECT * FROM repair_fixture_reconciliation ORDER BY attempt_id'
  snapshot 'SELECT * FROM repair_fixture_terminal ORDER BY attempt_id'
}
old_no_debit="$(no_debit_old_state)"
mysql_root "$db" < core/tests/character_services/repair_no_debit_fence_fixture.sql
mysql_root "$db" < core/tests/character_services/repair_no_debit_terminal_fixture.sql
mysql_root "$db" < core/tests/character_services/repair_no_debit_fence_cases.sql
# Load the dedicated race rows and scoped triggers before taking the full
# item/inventory snapshot. The triggers only target the later six cases.
mysql_root "$db" < core/tests/character_services/repair_no_debit_race_cases.sql
no_debit_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
no_debit_item_fields="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
timeout 120 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --no-debit-fence || { diagnostic; exit 1; }
mysql_root <<'SQL'
GRANT SELECT ON performance_schema.data_locks TO 'repairnative'@'127.0.0.1','repairnative'@'localhost';
GRANT SELECT ON performance_schema.data_lock_waits TO 'repairnative'@'127.0.0.1','repairnative'@'localhost';
SQL
timeout 120 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --no-debit-race || { diagnostic; exit 1; }
mysql_root "$db" -e 'DROP TRIGGER fixture_no_debit_owner_race; DROP TRIGGER fixture_no_debit_journal_race'
mysql_root <<'SQL'
REVOKE SELECT ON performance_schema.data_locks FROM 'repairnative'@'127.0.0.1','repairnative'@'localhost';
REVOKE SELECT ON performance_schema.data_lock_waits FROM 'repairnative'@'127.0.0.1','repairnative'@'localhost';
SQL
timeout 60 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db" --no-debit-restart || { diagnostic; exit 1; }
test "$old_no_debit" = "$(no_debit_old_state)"
test "$no_debit_inventory" = "$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
test "$no_debit_item_fields" = "$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
test "$(snapshot 'SELECT COUNT(*) FROM characters WHERE guid BETWEEN 1201 AND 1212 AND ((guid IN (1203,1208) AND money=750) OR (guid=1204 AND money=999) OR (guid NOT IN (1203,1204,1208) AND money=1000))')" = 12
test "$(snapshot 'SELECT COUNT(*) FROM item_instance WHERE owner_guid BETWEEN 1201 AND 1212 AND ((owner_guid IN (1203,1208) AND durability=100) OR (owner_guid NOT IN (1203,1208) AND durability=0))')" = 12
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_no_debit_fence WHERE guid IN (1201,1202,1206,1207,1210,1211,1212)')" = 7
test "$(snapshot 'SELECT COUNT(*) FROM repair_fixture_no_debit_terminal WHERE guid IN (1201,1206,1210) AND actual_debit=0')" = 3
test "$(snapshot 'SELECT COUNT(*) FROM naxx_challenge_payment_attempt WHERE guid=1211 AND resolution=3 AND reviewer_guid=9999 AND open_guid IS NULL')" = 1
test "$(snapshot 'SELECT COUNT(*) FROM cosmic_character_owner_active WHERE guid BETWEEN 1201 AND 1212 AND ((guid IN (1204,1205,1209) AND revision=1) OR (guid NOT IN (1204,1205,1209) AND revision=2))')" = 12
echo 'PASS independent no-debit exact persisted state and previous unrelated evidence unchanged'
