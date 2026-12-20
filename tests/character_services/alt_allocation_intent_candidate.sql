-- DISPOSABLE TEST CANDIDATE ONLY. No production migration or activation.
-- Retained native allocation intent, NOT an entitlement or payment ledger.
CREATE TABLE ip_alt_allocation_intent (
    allocation_domain BIGINT UNSIGNED NOT NULL,
    request_key VARBINARY(128) NOT NULL,
    canonical_start VARBINARY(1024) NOT NULL,
    character_guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    preparation_epoch BIGINT UNSIGNED NOT NULL,
    intent_payload MEDIUMBLOB NOT NULL,
    state TINYINT UNSIGNED NOT NULL,
    occurrence_sequence BIGINT UNSIGNED NULL,
    attempt_id BIGINT UNSIGNED NULL,
    PRIMARY KEY (allocation_domain,request_key),
    UNIQUE KEY allocation_intent_start (allocation_domain,canonical_start),
    KEY allocation_intent_pending_owner (state,character_guid,account_id),
    CHECK (allocation_domain>0 AND character_guid>0 AND account_id>0 AND preparation_epoch>0),
    CHECK (OCTET_LENGTH(request_key) BETWEEN 1 AND 128 AND OCTET_LENGTH(canonical_start) BETWEEN 1 AND 1024),
    CHECK (OCTET_LENGTH(intent_payload) BETWEEN 1 AND 16384),
    CHECK ((state=0 AND occurrence_sequence IS NULL AND attempt_id IS NULL) OR
           (state=1 AND occurrence_sequence IS NOT NULL AND occurrence_sequence>0 AND attempt_id IS NOT NULL AND attempt_id>0))
) ENGINE=InnoDB;
