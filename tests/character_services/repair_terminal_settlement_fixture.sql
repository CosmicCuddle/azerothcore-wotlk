-- Disposable fixture only. NOT an updater migration.
-- Apply only after original Challenge pricing and reconciliation fixture schemas.
CREATE TABLE repair_fixture_terminal (
    attempt_id BIGINT UNSIGNED NOT NULL,
    evidence_attempt BIGINT UNSIGNED NOT NULL,
    resolved_at BIGINT UNSIGNED NOT NULL,
    PRIMARY KEY (attempt_id),
    UNIQUE KEY terminal_evidence (evidence_attempt),
    CONSTRAINT fixture_terminal_payment_fk FOREIGN KEY (attempt_id)
        REFERENCES naxx_challenge_payment_attempt (attempt_id),
    CONSTRAINT fixture_terminal_evidence_fk FOREIGN KEY (evidence_attempt)
        REFERENCES repair_fixture_reconciliation (attempt_id),
    CHECK (attempt_id=evidence_attempt AND resolved_at>0)
) ENGINE=InnoDB;

-- Preserve all existing open and human-reviewed outcome constraints.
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
    );
-- The CHECK cannot enforce cross-table evidence existence. The trusted
-- transaction builder and independent readback are mandatory; no direct
-- journal writer may set outcome 4. Joint review remains required.
