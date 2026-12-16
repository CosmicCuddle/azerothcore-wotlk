# Matched source-only test package — Character Services and Alt Progression

Owner CosmicCuddle; Coordination #61. **Prepared only; no compilation, SQL execution, CI dispatch or server installation authorized.**

## Pinned inputs (source at package preparation)
- Core ordering branch feature/alt-progression-keyed-ordering-20261216, 2f397eaa6692c748e38abbee95b3132d250f06af (includes test CMake and checked transaction fixture; subsequent documentation commit does not change build sources).
- IP feature/alt-progression-reconcile-20261216, 5627e9e134aec07e25ee4f0e227d7a8a0fafb8bc.
- Character Services feature/alt-progression-reference-20261216, f12aa8d8cc402f4e53a1e073d7044b33b8d5e098.
- Not the live installed tuple; not a combined release candidate. REP, XP-cap, NPC rename and other modules remain separate and are not claimed tested.

## Opt-in build targets
New root option COSMIC_ALT_PROGRESSION_TESTS=OFF by default. Explicit absolute ALT_PROGRESSION_IP_SOURCE and ALT_PROGRESSION_CS_SOURCE paths required. Dedicated tests/character_services CMakeLists adds EXCLUDE_FROM_ALL executables; no tests installed, no runtime execution, no database provisioning or module changes. Linux GCC/Clang, C++20, -UNDEBUG for active assert statements; db targets link Core database/mysql/common dependencies. Use fresh clean checkouts in a completely separate directory and build tree, no live checkout, modules, build or install directory. Configure with a Core application enabled (e.g. APPS_BUILD=auth-only), no real module checkout required in Core modules. Explicit targets only, not all/worldserver/install. Owner prefers -j8. Example **after explicit approval**, using separately provisioned source paths CORE, IP, CS and a new BUILD directory:
```bash
cmake -S "$CORE" -B "$BUILD" -DAPPS_BUILD=auth-only -DNOPCH=ON \
  -DCOSMIC_ALT_PROGRESSION_TESTS=ON \
  -DALT_PROGRESSION_IP_SOURCE="$IP" -DALT_PROGRESSION_CS_SOURCE="$CS"
cmake --build "$BUILD" --target alt_progression_policy_build -j8
cmake --build "$BUILD" --target alt_progression_db_build -j8
```
Not executed. Confirm CMake configure/link targets and MySQL development libraries in actual environment.

| Target group | Expected executables |
|---|---|
| alt_progression_policy_build | alt_character_write_ordering, alt_ordered_character_transaction_dispatcher, alt_character_session_leases, alt_purchase_contract, alt_purchase_readback, alt_tariff_policy, alt_travel_policy, alt_reference_policy (8) |
| alt_progression_db_build | alt_checked_transaction, alt_session_lease_harness, alt_leased_purchase_lifecycle_harness, alt_leased_restart_harness (4) |

Each executable under BUILD/alt-progression-tests. Capture exit code/stdout/stderr; any failure blocks release. No production binary linked by this requested target list; confirm build log. No claim tests compile or pass.

## Database fixture preparation (separate later approval)
Provision a dedicated disposable MySQL 8.0.16+ instance, distinct socket/port and data directory, synthetic data only, no access to production or backup. Create new empty ip_paid_harness (refuse if exists; no DROP/reset), least-privilege harness account limited to this database. The historical base SQL includes DROP TABLE and original harness_setup.sql has session-only sql_mode relaxation and test triggers; run ONLY in new verified empty disposable instance. Load pinned Core data/sql/base/db_characters files in reviewed order, historical IP harness_setup.sql, then IP candidate purchase schema, assertion table, purchase fixtures, lease schema and lease fixtures, leased effect schema, leased purchase fixtures, restart fixtures; Core checked_transaction_fixture.sql. New fixtures corrected to VARCHAR(12) names plus required taximask and innTriggerId; no global SQL mode changes. Review all prepared statement schema compatibility before execution. No historical destructive runner copied or used. Use one isolated instance per repeat; never reset or alter owner DB. Test harnesses expect local 127.0.0.1, user harness, database ip_paid_harness; do not pass any real credentials. Sequence checked transaction, lease, lifecycle, restart seed / resolve-only / retire-only / resume (separate invocations), capture durable results. Controlled process boundaries not real crash/COMMIT loss; separate fault-injection stage still needed.

## Gameplay integration review
Planner pp55–58 and subsequent approved Vezrath/automatic reference rules. Exact CS CharacterServices.cpp offers legacy generic tiers in OnGossipHello, dispatches action>=100 in OnGossipSelect, debits then calls void ForceUpdateProgressionState. Current isolated CS branch now validates full-width action before uint8 narrowing, so future or malformed high action IDs cannot wrap into legacy purchase tiers. Valid legacy actions unchanged; default-off new features still absent. No runtime paid integration claimed. New menu must use distinct action space dispatched before legacy generic range, server-owned fresh quote/confirmation, IP eligibility and sole debit, result-bearing durable outcome; no legacy bypass in new mode. Preserve identity actions 1–4, pending identity service behavior, cost config when legacy mode OFF; actual stage/reference data, verified provenance, owner/session lifecycle, travel per-viewer and paid expansion callers remain unresolved. No replacement with placeholder success. Source-matched disposable tests first, then actual runtime integration and combined native/gameplay tests, with separate approval for production.

## Approval boundary
Request owner approval for isolated policy and DB-test target compilation only; separate explicit approval for disposable schema/test execution (may be granted together). Never compile on/overwrite live build, run SQL against live/backup, merge stable, install or deploy. No DBC changes.
