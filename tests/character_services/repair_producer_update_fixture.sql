-- Disposable fixture only. Never install via a live updater.
CREATE TABLE repair_producer_update_fixture (
 operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
 guid INT UNSIGNED NOT NULL,
 account_id INT UNSIGNED NOT NULL,
 epoch BIGINT UNSIGNED NOT NULL,
 prior_revision BIGINT UNSIGNED NOT NULL,
 settled_revision BIGINT UNSIGNED NOT NULL,
 claim_token BINARY(16) NOT NULL,
 item_guid INT UNSIGNED NOT NULL,
 item_entry INT UNSIGNED NOT NULL,
 slot TINYINT UNSIGNED NOT NULL,
 before_durability SMALLINT UNSIGNED NOT NULL,
 after_durability SMALLINT UNSIGNED NOT NULL,
 UNIQUE KEY producer_owner_revision (guid,epoch,prior_revision),
 CHECK (operation_id>0 AND guid>0 AND account_id>0 AND epoch>0 AND prior_revision>0
    AND settled_revision=prior_revision+1 AND item_guid>0 AND item_entry>0 AND slot<19
    AND after_durability<before_durability)
) ENGINE=InnoDB;
