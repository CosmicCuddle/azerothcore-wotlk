-- CosmicCuddle - isolated generic challenge operation receipt, NOT updater migration.
-- Strict InnoDB, reviewed original Stage 2/4 and managed owner schema required.
CREATE TABLE cosmic_challenge_reward_batch_receipt (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL,
    payload MEDIUMBLOB NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY challenge_batch_owner_revision (epoch,prior_revision),
    CONSTRAINT challenge_batch_owner_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (operation_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1
        AND attachment_generation>0 AND OCTET_LENGTH(payload)>0 AND ok IN (0,1))
) ENGINE=InnoDB;
