-- TEST-ONLY: disposable DDL for the native #202/#206 journal and the #200 marker. Not a migration and not loaded by
-- any updater. Columns follow tests/pb59/DURABLE_CUSTODY_IMPLEMENTATION.md as of #206: the header carries
-- allocator_incarnation, selection_digest, format_version, selected_count and the nullable plan_serial (nonzero for
-- format 2); each member carries position, item_guid and the payload. Types other than plan_serial are this harness's
-- choice; #202-#206 supply no DDL.
CREATE TABLE `pb59_custody_grant_write_set` (
  `installation_id` BIGINT UNSIGNED NOT NULL,
  `realm_id` INT UNSIGNED NOT NULL,
  `generation` BIGINT UNSIGNED NOT NULL,
  `ordinal` BIGINT UNSIGNED NOT NULL,
  `restore_epoch` BINARY(16) NOT NULL,
  `allocator_incarnation` BINARY(16) NOT NULL,
  `selection_digest` BINARY(32) NOT NULL,
  `format_version` SMALLINT UNSIGNED NOT NULL,
  `selected_count` SMALLINT UNSIGNED NOT NULL,
  `plan_serial` BIGINT UNSIGNED NULL,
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
  `payload` VARBINARY(8192) NOT NULL,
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
  `operator_id` VARCHAR(288) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL,
  `recorded_at` TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  PRIMARY KEY (`installation_id`, `realm_id`, `generation`, `ordinal`),
  UNIQUE KEY `uq_pb59_restart_marker_review` (`installation_id`, `realm_id`, `restore_epoch`, `review_digest`),
  CONSTRAINT `fk_pb59_restart_marker_write_set` FOREIGN KEY (`installation_id`, `realm_id`, `generation`, `ordinal`)
    REFERENCES `pb59_custody_grant_write_set` (`installation_id`, `realm_id`, `generation`, `ordinal`)
) ENGINE=InnoDB;

-- HARNESS: stands in for the trusted review source's durable one-use approvals.
CREATE TABLE `pb59_test_restart_approval` (
  `approval_digest` BINARY(32) NOT NULL PRIMARY KEY,
  `consumed` TINYINT UNSIGNED NOT NULL
) ENGINE=InnoDB;
