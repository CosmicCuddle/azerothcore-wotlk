-- Disposable candidate only. Do NOT add to an updater or live schema.
-- Load only in an explicitly approved isolated future test, after the
-- original repair intent, quote, receipt, reconciliation and terminal
-- fixtures. Existing payment outcome CHECK and open_guid unchanged.
CREATE TABLE repair_fixture_no_debit_fence (
    attempt_id BIGINT UNSIGNED NOT NULL,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    fenced_revision BIGINT UNSIGNED NOT NULL,
    request_id BIGINT UNSIGNED NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL,
    operation_id BIGINT UNSIGNED NOT NULL,
    PRIMARY KEY (attempt_id),
    UNIQUE KEY no_debit_owner_revision (guid,account_id,epoch,fenced_revision),
    FOREIGN KEY (attempt_id) REFERENCES repair_fixture_intent(attempt_id),
    FOREIGN KEY (guid,account_id,epoch) REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
    CHECK (prior_revision>0 AND fenced_revision>prior_revision
        AND fenced_revision-prior_revision=1 AND request_id>0 AND attachment_generation>0 AND operation_id>0)
) ENGINE=InnoDB;
