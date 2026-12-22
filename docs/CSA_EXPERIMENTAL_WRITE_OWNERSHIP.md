# Character Services: experimental writer ownership gate

Development candidate only. Default off. Do not enable on production.

`CosmicAltProgression.ExperimentalWriteOwnership = 0`

This is a separate startup-only option; configuration reload cannot change the latched value. The existing ExperimentalLoginSnapshot option is still needed for snapshot admission, and ExperimentalControlledRelogPayments is still needed for paid delivery. With ownership enabled, unsupported login modes are refused rather than loading without a token. The former managed coordinator admission lane is excluded from this candidate. Without ownership enabled, new ownership requirements do not apply to existing snapshot-only tests; retained durable purchase admission guards remain active. No Vezrath payment callback is activated by this change.

Before authorizing any enablement, review all Playerbots, module, offline, raw and external writers, exact restart reconciliation, account-wide operations, and native gameplay tests. This gate does not certify that these requirements are complete. Do not toggle the snapshot config while ownership mode is active; legacy login will refuse instead of bypassing ownership. Restart with an approved configuration only after disposition of all retained purchases. No live deployment or commissioning is authorized.

The separately default-off `CosmicAltProgression.ExperimentalVezrathPurchases = 0` gate controls isolated NPC payment testing. It must be true both when the exact paid confirmation is staged and when it is consumed, and is rechecked by the Core queue and poll. A review-only confirmation cannot initiate a paid relog. A queued operation is not a successful debit notification. Do not enable either gate on the live server.
