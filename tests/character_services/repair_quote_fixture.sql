-- Disposable fixture only. Existing journal and intent remain authoritative.
CREATE TABLE repair_fixture_quote (
    attempt_id BIGINT UNSIGNED PRIMARY KEY,
    request_id BIGINT UNSIGNED NOT NULL,
    attachment_generation BIGINT UNSIGNED NOT NULL,
    activated_at BIGINT UNSIGNED NOT NULL,
    npc_entry INT UNSIGNED NOT NULL,
    map_id INT UNSIGNED NOT NULL,
    instance_id INT UNSIGNED NOT NULL,
    profile_image BLOB NOT NULL,
    FOREIGN KEY (attempt_id) REFERENCES repair_fixture_intent(attempt_id),
    CHECK (request_id>0 AND attachment_generation>0 AND activated_at>0 AND npc_entry>0
        AND OCTET_LENGTH(profile_image)>0)
) ENGINE=InnoDB;
