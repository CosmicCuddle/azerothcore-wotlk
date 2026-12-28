-- DEVELOPMENT CANDIDATE ONLY. Loaded by disposable MySQL workflow.
-- Not an updater migration. Requires strict SQL mode and MySQL 8.0.16+
-- (enforced CHECK constraints). Never apply to production or backups.
-- One active durable owner per character; immutable epoch and retirement.
CREATE TABLE cosmic_character_owner_epoch (
    epoch BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL UNIQUE,
    UNIQUE KEY owner_identity (guid,account_id,epoch),
    CHECK (guid>0 AND account_id>0)
) ENGINE=InnoDB;
CREATE TABLE cosmic_character_owner_active (
    guid INT UNSIGNED NOT NULL PRIMARY KEY,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL UNIQUE,
    revision BIGINT UNSIGNED NOT NULL,
    CONSTRAINT cosmic_owner_active_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (revision>0)
) ENGINE=InnoDB;
CREATE TABLE cosmic_character_owner_release (
    epoch BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    final_revision BIGINT UNSIGNED NOT NULL,
    CONSTRAINT cosmic_owner_release_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (final_revision>0)
) ENGINE=InnoDB;

-- Narrow money-only save journal; NOT a full character-save replacement.
CREATE TABLE cosmic_character_money_save (
    save_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    outcome TINYINT UNSIGNED NOT NULL,
    before_money INT UNSIGNED NOT NULL,
    requested_money INT UNSIGNED NOT NULL,
    UNIQUE KEY owner_save_revision (epoch,prior_revision),
    CONSTRAINT cosmic_money_save_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (save_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1 AND outcome IN (1,2))
) ENGINE=InnoDB;
CREATE TABLE cosmic_character_money_save_check (
    save_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    ok TINYINT UNSIGNED NOT NULL,
    CONSTRAINT cosmic_money_save_check_identity FOREIGN KEY (save_id)
        REFERENCES cosmic_character_money_save(save_id),
    CHECK (ok=1)
) ENGINE=InnoDB;

-- DEVELOPMENT ONLY: separate full-character transaction marker. A successful
-- marker proves atomic transaction commit, not independent hook/pet writers
-- or exact recovery of all live dirty state. Never install as a migration.
CREATE TABLE cosmic_character_full_save (
    save_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    before_money INT UNSIGNED NOT NULL,
    requested_money INT UNSIGNED NOT NULL,
    boss_observation VARBINARY(220) NULL,
    quest_observation VARBINARY(220) NULL,
    -- 0 = unclassified historical evidence, never eligible for final recovery.
    -- 1 = ordinary full save, 2 = final logout, captured before serialization.
    save_kind TINYINT UNSIGNED NOT NULL DEFAULT 0,
    has_current_pet TINYINT UNSIGNED NOT NULL DEFAULT 0,
    -- NULL = unknown/uncaptured; only explicit captured zero is empty.
    inventory_count INT UNSIGNED NULL DEFAULT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY owner_full_save_revision (epoch,prior_revision),
    CONSTRAINT cosmic_full_save_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (save_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1 AND ok IN (0,1)
        AND save_kind IN (0,1,2) AND has_current_pet IN (0,1) AND inventory_count<=4096)
) ENGINE=InnoDB;

-- Immutable exact inventory evidence attached to the original save.
-- New=1, changed=2, removed=3, unchanged=4. Never installed live.
CREATE TABLE cosmic_character_full_save_item (
    save_id BIGINT UNSIGNED NOT NULL,
    item INT UNSIGNED NOT NULL,
    owner INT UNSIGNED NOT NULL,
    bag INT UNSIGNED NOT NULL,
    slot TINYINT UNSIGNED NOT NULL,
    kind TINYINT UNSIGNED NOT NULL,
    entry INT UNSIGNED NOT NULL,
    item_count INT UNSIGNED NOT NULL,
    creator INT UNSIGNED NOT NULL,
    gift_creator INT UNSIGNED NOT NULL,
    duration INT NOT NULL,
    flags INT UNSIGNED NOT NULL,
    durability SMALLINT UNSIGNED NOT NULL,
    played INT UNSIGNED NOT NULL,
    random_property SMALLINT NOT NULL,
    charges VARBINARY(255) NOT NULL,
    enchantments BLOB NOT NULL,
    item_text BLOB NOT NULL,
    PRIMARY KEY (save_id,item),
    CONSTRAINT cosmic_full_save_item_identity FOREIGN KEY (save_id) REFERENCES cosmic_character_full_save(save_id),
    CHECK (item>0 AND owner>0 AND entry>0 AND bag<>item AND kind IN (1,2,3,4)
        AND (kind=3 OR item_count>0) AND duration>=0)
) ENGINE=InnoDB;

-- Disposable-only journal for free automatic/unlink changes. No gold,
-- progression, travel or entitlement writes are part of this operation.
CREATE TABLE cosmic_character_reference_change (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    prior_preference_revision BIGINT UNSIGNED NOT NULL,
    prior_mode TINYINT UNSIGNED NOT NULL,
    prior_reference INT UNSIGNED NOT NULL,
    requested_mode TINYINT UNSIGNED NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    UNIQUE KEY owner_reference_revision (epoch,prior_revision),
    CONSTRAINT cosmic_reference_change_identity FOREIGN KEY (guid,account_id,epoch)
        REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (operation_id>0 AND prior_revision>0 AND settled_revision=prior_revision+1 AND requested_mode IN (0,2) AND ok IN (0,1))
) ENGINE=InnoDB;
