# Isolated policy compilation results — 2026-12-16

Owner CosmicCuddle approved isolated Character Services and Alt Progression test-target compilation and disposable MySQL testing, -j8, preserving all branches/builds/databases/custom modifications. No production worldserver compilation, stable merges, installation or deployment.

## Executed evidence

Pinned source: Core 2f397eaa6692c748e38abbee95b3132d250f06af (same build sources as documentation head 895419ae2b98b6151431f7ed94f9124af7802f5f), IP 5627e9e134aec07e25ee4f0e227d7a8a0fafb8bc, CS f12aa8d8cc402f4e53a1e073d7044b33b8d5e098. GitHub connector retrieved 17 individual source blobs; copies reconstructed in a new disposable local directory and each git hash-object matched the corresponding pinned blob SHA before final build. No production checkout or build touched. Direct standalone GNU Make wrapper, not the prepared Core CMake targets (full checkout unavailable). GNU g++ Debian 14.2.0-19, flags -std=c++20 -UNDEBUG -Wall -Wextra -pthread; make -B -f policy-test.mk -j8 all. Build exited 0, no compiler diagnostics printed. Eight executables invoked separately; all exit 0, including static_assert and runtime assert tests. No test sources modified to obtain pass.

| Executable | Result |
|---|---|
| alt_purchase_contract | PASS exit=0 |
| alt_purchase_readback | PASS exit=0 |
| alt_tariff_policy | PASS exit=0 |
| alt_travel_policy | PASS exit=0 |
| alt_reference_policy | PASS exit=0 |
| alt_character_write_ordering | PASS exit=0 |
| alt_character_session_leases | PASS exit=0 |
| alt_ordered_character_transaction_dispatcher | PASS exit=0 |

## Exact verified blobs

```
562366ba6b6a7febdef2fa571d917e74daaedf67 core/src/server/database/Database/CharacterSessionLeases.h
b12612a2af03f3d55bb72f5fca21edb6eb1a4ab8 core/src/server/database/Database/CharacterWriteOrdering.h
c4ab340bdec93bac2ba1a91d74b1221a7ad31d2f core/src/server/database/Database/OrderedCharacterTransactionDispatcher.h
ade1722a1786e09ab18293bdecafe28632eeb44e core/tests/character_services/character_session_leases.cpp
f8f0dd9544de465089a711f7d4ede2745278745c core/tests/character_services/character_write_ordering.cpp
09ade3c817e3b7f83addd61aee4f8b1b706125fa core/tests/character_services/ordered_character_transaction_dispatcher.cpp
98620508a8d0269b5db9630ba528858a506c20dc cs/src/CharacterServicesAltReferencePolicy.h
93eefc909389db616eb405ca6e69093da0c4f140 cs/tests/character_services_alt_reference_policy.cpp
aac5b3e5600aada94afe4360e7832ec7a3c53618 ip/src/IndividualProgressionAltPurchaseContract.h
f0e52c670d6e83af732193bdc8df09dabe70f7a2 ip/src/IndividualProgressionAltPurchaseReadback.h
18cb8e5931f4f6d2c76f0e70a083917d49e3a03a ip/src/IndividualProgressionAltTariffPolicy.h
4b82945dfb5a51e53fb30d2a52104268fd449983 ip/src/IndividualProgressionAltTravelPolicy.h
9ef84c779415e3884f05f2379da41498d125e21f ip/src/IndividualProgressionReceiptPolicy.h
a68841fb99efff5b77438670d2df4bd936df3a4b ip/tests/alt_purchase_contract.cpp
fc906ad536d943aa5b7e17f9d5220142432f8720 ip/tests/alt_purchase_readback.cpp
7da5a647d5d3e0906e754ea092bdd440c6c0b793 ip/tests/alt_tariff_policy.cpp
ee0b03613120aafadcf76eb333456cff7e90b18d ip/tests/alt_travel_policy.cpp
```

## Blocked, not tested

Direct Git clone/ls-remote fails with DNS resolution for github.com in the local execution environment. No mysql, mysqld, Docker or Podman executable found. Therefore no full source-matched Core CMake configuration, database library build, four real-DB executables, schema creation or SQL execution took place. No CI run dispatched. Need separate verified isolated environment with full pinned checkouts, MySQL 8.0.16+ and dependencies; owner has already approved isolated test scope, no repeat approval required for same scope. Do not substitute mock DB results or historical #184 results for these tests.

Eight passes validate only standalone policy and fake-pool/session behavior. Actual Core DB worker/transaction compatibility, production writer/session integration, durable recovery under faults, actual Player reconciliation and gameplay remain unverified. No production build, install, merge, deployment, live DB/config/DBC change. All other workstreams preserved.
