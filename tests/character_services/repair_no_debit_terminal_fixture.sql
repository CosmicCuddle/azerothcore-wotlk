-- Proposed disposable outcome 5 ONLY. No updater or production migration.
-- Load after existing positive terminal and no-debit fence fixtures.
ALTER TABLE repair_fixture_no_debit_fence
    ADD UNIQUE KEY no_debit_exact_identity
    (attempt_id,guid,account_id,epoch,prior_revision,fenced_revision,request_id,attachment_generation,operation_id);
CREATE TABLE repair_fixture_no_debit_terminal (
    attempt_id BIGINT UNSIGNED PRIMARY KEY,
    guid INT UNSIGNED NOT NULL, account_id INT UNSIGNED NOT NULL,
    epoch BIGINT UNSIGNED NOT NULL, prior_revision BIGINT UNSIGNED NOT NULL,
    fenced_revision BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL, operation_id BIGINT UNSIGNED NOT NULL,
    actual_debit INT UNSIGNED NOT NULL, resolved_at BIGINT UNSIGNED NOT NULL,
    FOREIGN KEY (attempt_id,guid,account_id,epoch,prior_revision,fenced_revision,request_id,attachment_generation,operation_id)
        REFERENCES repair_fixture_no_debit_fence
        (attempt_id,guid,account_id,epoch,prior_revision,fenced_revision,request_id,attachment_generation,operation_id),
    CHECK (actual_debit=0 AND resolved_at>0)
) ENGINE=InnoDB;
ALTER TABLE naxx_challenge_payment_attempt
    DROP CHECK naxx_payment_resolution,
    ADD CONSTRAINT naxx_payment_resolution CHECK (
        (resolution=0 AND resolved_at IS NULL AND reviewer_guid IS NULL AND review_note IS NULL)
        OR (resolution BETWEEN 1 AND 3 AND resolved_at IS NOT NULL
            AND resolved_at>=prepared_at AND reviewer_guid IS NOT NULL
            AND reviewer_guid>0 AND review_note IS NOT NULL
            AND CHAR_LENGTH(TRIM(review_note))>0)
        OR (resolution=4 AND service_kind=4 AND offer_id=0
            AND resolved_at IS NOT NULL AND resolved_at>=prepared_at
            AND reviewer_guid IS NULL AND review_note IS NULL)
        OR (resolution=5 AND service_kind=4 AND offer_id=0
            AND resolved_at IS NOT NULL AND resolved_at>=prepared_at
            AND reviewer_guid IS NULL AND review_note IS NULL)
    );
-- Cross-table evidence is mandatory in builder and independent proof;
-- direct journal updates are not authorized. Production numbering unapproved.
