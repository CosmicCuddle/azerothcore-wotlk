-- TEST-ONLY: disposable DDL for the three tables #200 proposes (tests/pb59/DURABLE_CUSTODY_IMPLEMENTATION.md,
-- "Reviewed restart recovery marker"), plus the harness's one-use approval table. Not a migration and not loaded by
-- any updater. Column choices are this harness's reading of the design; #200 supplies no DDL.
CREATE TABLE `pb59_custody_grant_write_set` (
  `installation_id` BIGINT UNSIGNED NOT NULL,
  `realm_id` INT UNSIGNED NOT NULL,
  `generation` BIGINT UNSIGNED NOT NULL,
  `ordinal` BIGINT UNSIGNED NOT NULL,
  `restore_epoch` BINARY(16) NOT NULL,
  `seal_allocator` BINARY(16) NOT NULL,
  `format_version` SMALLINT UNSIGNED NOT NULL,
  `selected_count` SMALLINT UNSIGNED NOT NULL,
  `selection_digest` BINARY(32) NOT NULL,
  PRIMARY KEY (`installation_id`, `realm_id`, `generation`, `ordinal`),
  CONSTRAINT `fk_pb59_write_set_seal` FOREIGN KEY (`installation_id`, `realm_id`, `generation`, `ordinal`)
    REFERENCES `pb59_custody_grant_set` (`installation_id`, `realm_id`, `generation`, `ordinal`)
) ENGINE=InnoDB;

CREATE TABLE `pb59_custody_grant_write_member` (
  `installation_id` BIGINT UNSIGNED NOT NULL,
  `realm_id` INT UNSIGNED NOT NULL,
  `generation` BIGINT UNSIGNED NOT NULL,
  `ordinal` BIGINT UNSIGNED NOT NULL,
  `position` SMALLINT UNSIGNED NOT NULL,
  `item_guid` INT UNSIGNED NOT NULL,
  `link_owner` INT UNSIGNED NOT NULL,
  `link_bag` INT UNSIGNED NOT NULL,
  `link_slot` TINYINT UNSIGNED NOT NULL,
  `item_entry` INT UNSIGNED NULL,
  `item_owner` INT UNSIGNED NOT NULL,
  `creator_guid` INT UNSIGNED NOT NULL,
  `gift_creator_guid` INT UNSIGNED NOT NULL,
  `item_count` INT UNSIGNED NOT NULL,
  `duration` INT NOT NULL,
  `charges` TINYTEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NULL,
  `flags` INT UNSIGNED NULL,
  `enchantments` TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL,
  `random_property_id` SMALLINT NOT NULL,
  `durability` SMALLINT UNSIGNED NOT NULL,
  `played_time` INT UNSIGNED NOT NULL,
  `item_text` TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NULL,
  PRIMARY KEY (`installation_id`, `realm_id`, `generation`, `ordinal`, `position`),
  UNIQUE KEY `uq_pb59_write_member_item` (`installation_id`, `realm_id`, `generation`, `ordinal`, `item_guid`),
  CONSTRAINT `fk_pb59_write_member_set` FOREIGN KEY (`installation_id`, `realm_id`, `generation`, `ordinal`)
    REFERENCES `pb59_custody_grant_write_set` (`installation_id`, `realm_id`, `generation`, `ordinal`)
) ENGINE=InnoDB;

CREATE TABLE `pb59_custody_restart_marker` (
  `installation_id` BIGINT UNSIGNED NOT NULL,
  `realm_id` INT UNSIGNED NOT NULL,
  `generation` BIGINT UNSIGNED NOT NULL,
  `ordinal` BIGINT UNSIGNED NOT NULL,
  `restore_epoch` BINARY(16) NOT NULL,
  `seal_allocator` BINARY(16) NOT NULL,
  `selection_digest` BINARY(32) NOT NULL,
  `review_digest` BINARY(32) NOT NULL,
  `operator_id` VARCHAR(128) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL,
  `recorded_at` TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  PRIMARY KEY (`installation_id`, `realm_id`, `generation`, `ordinal`),
  UNIQUE KEY `uq_pb59_restart_marker_review` (`installation_id`, `realm_id`, `restore_epoch`, `review_digest`),
  CONSTRAINT `fk_pb59_restart_marker_write_set` FOREIGN KEY (`installation_id`, `realm_id`, `generation`, `ordinal`)
    REFERENCES `pb59_custody_grant_write_set` (`installation_id`, `realm_id`, `generation`, `ordinal`)
) ENGINE=InnoDB;

-- HARNESS: stands in for the trusted review source's one-use approvals.
CREATE TABLE `pb59_test_restart_approval` (
  `approval_digest` BINARY(32) NOT NULL PRIMARY KEY,
  `consumed` TINYINT UNSIGNED NOT NULL
) ENGINE=InnoDB;
