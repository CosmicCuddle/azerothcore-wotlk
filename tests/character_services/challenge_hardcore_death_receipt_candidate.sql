-- CosmicCuddle - isolated candidate only; not an updater migration.
-- Requires reviewed strict InnoDB managed-owner and Stage 2/4 Challenge schema.
CREATE TABLE cosmic_challenge_hardcore_death_receipt (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL UNIQUE,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL,
    activated_at BIGINT UNSIGNED NOT NULL,
    schema_version INT UNSIGNED NOT NULL,
    handler_version INT UNSIGNED NOT NULL,
    xp_multiplier_bits INT UNSIGNED NOT NULL,
    disable_level INT UNSIGNED NOT NULL,
    item_reward_amount INT UNSIGNED NOT NULL,
    death_level TINYINT UNSIGNED NOT NULL,
    died_at BIGINT UNSIGNED NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY challenge_death_owner_revision (epoch,prior_revision),
    CONSTRAINT challenge_death_owner_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (operation_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1
        AND attachment_generation>0 AND activated_at>0 AND died_at>=activated_at
        AND schema_version BETWEEN 1 AND 3 AND handler_version=1 AND death_level>0 AND ok IN (0,1))
) ENGINE=InnoDB;
