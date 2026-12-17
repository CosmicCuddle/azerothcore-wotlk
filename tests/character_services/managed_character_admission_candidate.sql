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
