CREATE TABLE repair_fixture_receipt (
        attempt_id BIGINT UNSIGNED PRIMARY KEY, guid INT UNSIGNED NOT NULL, account_id INT UNSIGNED NOT NULL,
        epoch BIGINT UNSIGNED NOT NULL, prior_revision BIGINT UNSIGNED NOT NULL, settled_revision BIGINT UNSIGNED NOT NULL,
        claim_token BINARY(16) NOT NULL, npc_guid BIGINT UNSIGNED NOT NULL, item_guid INT UNSIGNED NOT NULL,
        item_entry INT UNSIGNED NOT NULL, slot TINYINT UNSIGNED NOT NULL, before_money INT UNSIGNED NOT NULL,
        cost INT UNSIGNED NOT NULL, before_durability SMALLINT UNSIGNED NOT NULL,
        after_durability SMALLINT UNSIGNED NOT NULL, prepared_at BIGINT UNSIGNED NOT NULL,
        UNIQUE KEY repair_revision(epoch,prior_revision),
        FOREIGN KEY (attempt_id) REFERENCES naxx_challenge_payment_attempt(attempt_id),
        FOREIGN KEY (guid,account_id,epoch) REFERENCES cosmic_character_owner_epoch(guid,account_id,epoch),
        CHECK (cost>0 AND cost<=before_money AND before_durability<after_durability
            AND slot<19 AND settled_revision=prior_revision+1)
        ) ENGINE=InnoDB;
INSERT INTO characters (guid,account,name,money,taximask,innTriggerId,online)
    VALUES (42,7,'RepairProof',1000,'',0,1),(43,8,'StaleProof',1000,'',0,1),(44,9,'FailProof',1000,'',0,1);
INSERT INTO item_instance (guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (900,1234,42,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'preserve'),
           (901,1234,43,18,1,'0 0 0 0 0',9,'4 5 6',0,100,'stale'),
           (902,1234,44,19,1,'0 0 0 0 0',10,'7 8 9',0,101,'rollback'),
           (903,1235,42,20,1,'0 0 0 0 0',11,'1 2 3',30,102,'unrelated');
INSERT INTO character_inventory VALUES (42,0,15,900),(43,0,15,901),(44,0,15,902),(42,0,16,903);
INSERT INTO naxx_challenge_run VALUES (42,3,1),(43,3,1),(44,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (42,'cost-of-living',1,0,0,0),(43,'cost-of-living',1,0,0,0),(44,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (42,'cost-of-living',4,4,4,4,4,4,4),(43,'cost-of-living',4,4,4,4,4,4,4),(44,'cost-of-living',4,4,4,4,4,4,4);
INSERT INTO naxx_challenge_payment_attempt(attempt_id,guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)
    VALUES (100,42,4,999,900,1,250,1000,20),(101,43,4,999,901,1,250,1000,20),(102,44,4,999,902,1,250,1000,20);
-- Synthetic failure AFTER the native debit and receipt insert. No live trigger.
DELIMITER //
CREATE TRIGGER repair_fixture_inject_failure BEFORE UPDATE ON item_instance FOR EACH ROW
BEGIN
    IF OLD.guid=902 AND NEW.durability<>OLD.durability THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture injected late durability failure';
    END IF;
END//
DELIMITER ;

-- Additional reservation-only owners. No pre-created hold.
INSERT INTO characters (guid,account,name,money,taximask,innTriggerId,online)
    VALUES (45,10,'ChFirst',1000000,'',0,1),(46,11,'IPFirst',1000000,'',0,1),(47,12,'RaceProof',1000000,'',0,1);
INSERT INTO item_instance (guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
    VALUES (904,1234,45,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'first'),
           (905,1234,46,18,1,'0 0 0 0 0',8,'1 2 3',0,99,'second'),
           (906,1234,47,19,1,'0 0 0 0 0',8,'1 2 3',0,99,'race');
INSERT INTO character_inventory VALUES (45,0,15,904),(46,0,15,905),(47,0,15,906);
INSERT INTO naxx_challenge_run VALUES (45,3,1),(46,3,1),(47,3,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
    VALUES (45,'cost-of-living',1,0,0,0),(46,'cost-of-living',1,0,0,0),(47,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (45,'cost-of-living',4,4,4,4,4,4,4),(46,'cost-of-living',4,4,4,4,4,4,4),(47,'cost-of-living',4,4,4,4,4,4,4);
