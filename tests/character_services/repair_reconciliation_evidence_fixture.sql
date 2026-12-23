-- Disposable test schema only. Not an updater migration or released ABI.
CREATE TABLE repair_fixture_reconciliation (
    attempt_id BIGINT UNSIGNED NOT NULL,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    request_id BIGINT UNSIGNED NOT NULL,
    PRIMARY KEY (attempt_id),
    UNIQUE KEY owner_revision (guid,account_id,epoch,settled_revision),
    CHECK (attempt_id > 0 AND guid > 0 AND account_id > 0 AND epoch > 0
           AND settled_revision > 1 AND request_id > 0)
) ENGINE=InnoDB;
