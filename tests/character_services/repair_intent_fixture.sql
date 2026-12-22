-- Isolated fixture only. No updater migration. Original Challenge journal
-- and existing durable owner row remain authoritative admission holds.
CREATE TABLE repair_fixture_intent (
    attempt_id BIGINT UNSIGNED PRIMARY KEY,
    guid INT UNSIGNED NOT NULL, account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL, prior_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL, npc_guid BIGINT UNSIGNED NOT NULL,
    item_guid INT UNSIGNED NOT NULL, item_entry INT UNSIGNED NOT NULL,
    slot TINYINT UNSIGNED NOT NULL, before_money INT UNSIGNED NOT NULL,
    cost INT UNSIGNED NOT NULL, before_durability SMALLINT UNSIGNED NOT NULL,
    after_durability SMALLINT UNSIGNED NOT NULL, prepared_at BIGINT UNSIGNED NOT NULL,
    UNIQUE KEY repair_intent_revision(epoch,prior_revision),
    FOREIGN KEY (attempt_id) REFERENCES naxx_challenge_payment_attempt(attempt_id),
    FOREIGN KEY (guid,account_id,epoch) REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (prior_revision>0 AND item_guid>0 AND item_entry>0 AND npc_guid>0 AND prepared_at>0
        AND cost>0 AND cost<=before_money AND before_money<=2147483646
        AND before_durability<after_durability AND slot<19)
) ENGINE=InnoDB;
