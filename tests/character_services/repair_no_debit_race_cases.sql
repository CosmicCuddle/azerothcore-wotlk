-- Fresh disposable rows only, after existing six no-debit cases.
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online) VALUES
(1207,1307,'Fence1207',1000,'',0,1),
(1208,1308,'Fence1208',1000,'',0,1),
(1209,1309,'Fence1209',1000,'',0,1),
(1210,1310,'Fence1210',1000,'',0,1),
(1211,1311,'Fence1211',1000,'',0,1),
(1212,1312,'Fence1212',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text) VALUES
(4207,1234,1207,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race'),
(4208,1234,1208,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race'),
(4209,1234,1209,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race'),
(4210,1234,1210,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race'),
(4211,1234,1211,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race'),
(4212,1234,1212,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit race');
INSERT INTO character_inventory VALUES (1207,0,15,4207),(1208,0,15,4208),(1209,0,15,4209),(1210,0,15,4210),(1211,0,15,4211),(1212,0,15,4212);
INSERT INTO naxx_challenge_run VALUES (1207,2,1),(1208,2,1),(1209,2,1),(1210,2,1),(1211,2,1),(1212,2,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
VALUES (1207,'cost-of-living',1,0,0,0),(1208,'cost-of-living',1,0,0,0),(1209,'cost-of-living',1,0,0,0),(1210,'cost-of-living',1,0,0,0),(1211,'cost-of-living',1,0,0,0),(1212,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (1207,'cost-of-living',4,5,6,7,8,9,10),(1208,'cost-of-living',4,5,6,7,8,9,10),(1209,'cost-of-living',4,5,6,7,8,9,10),(1210,'cost-of-living',4,5,6,7,8,9,10),(1211,'cost-of-living',4,5,6,7,8,9,10),(1212,'cost-of-living',4,5,6,7,8,9,10);

-- Root loads only in existing guarded disposable runner after approval.
-- Existing two async connections, sole sync connection and bounded named
-- gate. The harness requires observed distinct InnoDB worker contention.
DELIMITER //
CREATE TRIGGER fixture_no_debit_owner_race AFTER UPDATE ON cosmic_character_owner_active FOR EACH ROW
BEGIN
    IF OLD.guid IN (1207,1208) AND OLD.revision=1 AND NEW.revision=2 THEN
        IF COALESCE(GET_LOCK('cosmic_fixture_terminal_race_gate',15),0)<>1 THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture no-debit owner race gate timeout';
        END IF;
        DO RELEASE_LOCK('cosmic_fixture_terminal_race_gate');
    END IF;
END//
CREATE TRIGGER fixture_no_debit_journal_race AFTER UPDATE ON naxx_challenge_payment_attempt FOR EACH ROW
BEGIN
    IF OLD.resolution=0 AND ((OLD.guid=1210 AND NEW.resolution=5) OR (OLD.guid=1211 AND NEW.resolution=3)) THEN
        IF COALESCE(GET_LOCK('cosmic_fixture_terminal_race_gate',15),0)<>1 THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture no-debit journal race gate timeout';
        END IF;
        DO RELEASE_LOCK('cosmic_fixture_terminal_race_gate');
    END IF;
END//
DELIMITER ;
