-- DISPOSABLE ip_paid_harness ONLY. Requires historical harness schema.
-- Never execute on production or on an owner backup. No updater path.
CREATE TABLE harness_checked_transaction (
    id INT UNSIGNED PRIMARY KEY,
    value INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
INSERT INTO harness_checked_transaction(id,value) VALUES (1,10);
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)
VALUES (1220,1,'AltTest1220',1,1,0,60,1000000,'',0);

-- Ordinary save fixture, deliberately separate from paid purchase operation IDs.
-- Loaded only after disposable IP lease schema. No live updater migration.
CREATE TABLE harness_alt_save_assertion (
    save_id BIGINT UNSIGNED NOT NULL,
    phase TINYINT UNSIGNED NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    PRIMARY KEY (save_id,phase),
    CHECK (ok=1)
) ENGINE=InnoDB;
CREATE TABLE harness_alt_save_journal (
    save_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    lease_epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    outcome TINYINT UNSIGNED NOT NULL,
    before_money INT UNSIGNED NOT NULL,
    requested_money INT UNSIGNED NOT NULL,
    UNIQUE KEY owner_revision (lease_epoch,prior_revision),
    FOREIGN KEY (guid,account_id,lease_epoch)
        REFERENCES harness_alt_lease_epoch(guid,account_id,epoch),
    CHECK (prior_revision>0 AND settled_revision=prior_revision+1),
    CHECK (outcome IN (1,2))
) ENGINE=InnoDB;
