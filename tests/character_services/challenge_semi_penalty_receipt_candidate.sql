-- CosmicCuddle - isolated candidate only, not an updater migration.
-- Requires strict InnoDB and reviewed managed-owner / Stage 2 Challenge schema.
CREATE TABLE cosmic_challenge_semi_penalty_receipt (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL,
    died_at BIGINT UNSIGNED NOT NULL,
    payload VARBINARY(2048) NOT NULL,
    phase TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY semi_penalty_owner_revision (epoch,prior_revision),
    UNIQUE KEY semi_penalty_original_death (guid,died_at),
    CONSTRAINT semi_penalty_owner_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (operation_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1
        AND attachment_generation>0 AND died_at>0 AND OCTET_LENGTH(payload)>0 AND phase IN (0,1,2,3))
) ENGINE=InnoDB;

-- Phase 3 and ok=0 are in-transaction guards; neither is a valid
-- recovered/released penalty. A restart must quarantine either.
CREATE TABLE cosmic_challenge_semi_penalty_effect_check (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    ok TINYINT UNSIGNED NOT NULL,
    CONSTRAINT semi_effect_original_intent FOREIGN KEY (operation_id)
        REFERENCES cosmic_challenge_semi_penalty_receipt(operation_id),
    CHECK (ok IN (0,1))
) ENGINE=InnoDB;
