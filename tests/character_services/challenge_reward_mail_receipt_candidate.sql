-- DEVELOPMENT ONLY; exact Stage 2 Challenge and managed-owner candidate schema required.
-- Not an updater migration. Strict SQL mode and stable InnoDB schema required.
-- One original reward claim, item, mail and owner revision. No production activation.
CREATE TABLE cosmic_challenge_reward_mail_receipt (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    rule_id VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    level TINYINT UNSIGNED NOT NULL,
    reward_kind ENUM('title','talent','item','achievement') NOT NULL,
    item_guid INT UNSIGNED NOT NULL UNIQUE,
    mail_id INT UNSIGNED NOT NULL UNIQUE,
    payload VARBINARY(4096) NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY challenge_mail_owner_revision (epoch,prior_revision),
    UNIQUE KEY challenge_mail_original_claim (guid,rule_id,level,reward_kind),
    CONSTRAINT challenge_mail_owner_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CONSTRAINT challenge_mail_milestone_identity FOREIGN KEY (guid,rule_id,level,reward_kind)
        REFERENCES naxx_challenge_milestone(guid,rule_id,level,reward_kind),
    CHECK (operation_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1
        AND reward_kind='item' AND level>0 AND item_guid>0 AND mail_id>0 AND ok IN (0,1))
) ENGINE=InnoDB;
