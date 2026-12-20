-- DISPOSABLE TEST CANDIDATE ONLY; never run on production.
-- Retained exact terminal settlement intent; no entitlement or payment ledger.
-- Production migration ownership/review and full recovery remain outstanding.
CREATE TABLE ip_alt_settlement_intent (
    allocation_domain BIGINT UNSIGNED NOT NULL,
    attempt_id BIGINT UNSIGNED NOT NULL,
    occurrence_sequence BIGINT UNSIGNED NOT NULL,
    character_guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    preparation_epoch BIGINT UNSIGNED NOT NULL,
    request_key VARBINARY(128) NOT NULL,
    canonical_start VARBINARY(1024) NOT NULL,
    intent_payload MEDIUMBLOB NOT NULL,
    state TINYINT UNSIGNED NOT NULL,
    recovery_at BIGINT UNSIGNED NULL,
    recovery_audit VARBINARY(128) NULL,
    PRIMARY KEY (allocation_domain,attempt_id),
    KEY settlement_intent_pending (state,character_guid),
    CHECK (allocation_domain>0 AND attempt_id>0 AND occurrence_sequence>0),
    CHECK (character_guid>0 AND account_id>0 AND preparation_epoch>0),
    CHECK (OCTET_LENGTH(request_key) BETWEEN 1 AND 128 AND OCTET_LENGTH(canonical_start) BETWEEN 1 AND 1024),
    CHECK (OCTET_LENGTH(intent_payload) BETWEEN 1 AND 16384),
    -- 2 means independently audited committed effect, not original ACK.
    CHECK ((state IN (0,1) AND recovery_at IS NULL AND recovery_audit IS NULL) OR
           (state=2 AND recovery_at IS NOT NULL AND recovery_at>0 AND recovery_audit IS NOT NULL
             AND OCTET_LENGTH(recovery_audit) BETWEEN 1 AND 128))
) ENGINE=InnoDB;
