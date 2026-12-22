#!/usr/bin/env bash
# CosmicCuddle - hosted-only, fresh schema. Never use on a realm or backup.
set -euo pipefail
test "${GITHUB_ACTIONS:-}" = true
test "${RUNNER_ENVIRONMENT:-}" = github-hosted
test "${GITHUB_REPOSITORY:-}" = CosmicCuddle/azerothcore-wotlk
test "${GITHUB_REF:-}" = refs/heads/test/alt-progression-disposable-mysql-20261216
test "$(git -C core rev-parse HEAD)" = e690bc72f5fb6f43272b1d632ae1138c7e4e9276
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
snapshot() {
  mysql_root "$db" -N -B -e "$1"
}
# Capture all item columns except durability (the only permitted item change).
# Inventory and journal rows must be identical, not just matching row counts.
before_items="$(snapshot 'SELECT guid,itemEntry,owner_guid,creatorGuid,giftCreatorGuid,count,duration,charges,flags,enchantments,randomPropertyId,playedTime,text FROM item_instance ORDER BY guid')"
before_inventory="$(snapshot 'SELECT * FROM character_inventory ORDER BY item')"
before_attempts="$(snapshot 'SELECT * FROM naxx_challenge_payment_attempt WHERE attempt_id<=102 ORDER BY attempt_id')"
timeout 100 "$RUNNER_TEMP/repair-native-build/alt-progression-tests/alt_repair_native_mysql_harness" "127.0.0.1;$port;repairnative;repairnative;$db"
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
