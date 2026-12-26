-- Disposable fixture data only. Load after original shared repair schemas,
-- including reconciliation and terminal, and repair_no_debit_fence_fixture.sql.
-- No updater or existing workflow/runner changes. No DELETE or reset.
INSERT INTO characters(guid,account,name,money,taximask,innTriggerId,online)
VALUES (1201,1301,'FenceStale',1000,'',0,1),(1202,1302,'FenceRefused',1000,'',0,1),
       (1203,1303,'FencePaid',1000,'',0,1),(1204,1304,'FenceDrift',1000,'',0,1),
       (1205,1305,'FenceStamp',1000,'',0,1),(1206,1306,'FenceRelease',1000,'',0,1);
INSERT INTO item_instance(guid,itemEntry,owner_guid,creatorGuid,count,charges,flags,enchantments,durability,playedTime,text)
VALUES (4201,1234,1201,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit stale'),
       (4202,1234,1202,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit refused'),
       (4203,1234,1203,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit paid'),
       (4204,1234,1204,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit drift'),
       (4205,1234,1205,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit stamp'),
       (4206,1234,1206,17,1,'0 0 0 0 0',8,'1 2 3',0,99,'no-debit release');
INSERT INTO character_inventory VALUES (1201,0,15,4201),(1202,0,15,4202),(1203,0,15,4203),(1204,0,15,4204),(1205,0,15,4205),(1206,0,15,4206);
INSERT INTO naxx_challenge_run VALUES (1201,2,1),(1202,2,1),(1203,2,1),(1204,2,1),(1205,2,1),(1206,2,1);
INSERT INTO naxx_challenge_rule(guid,rule_id,handler_version,xp_multiplier_bits,disable_level,item_reward_amount)
VALUES (1201,'cost-of-living',1,0,0,0),(1202,'cost-of-living',1,0,0,0),(1203,'cost-of-living',1,0,0,0),
       (1204,'cost-of-living',1,0,0,0),(1205,'cost-of-living',1,0,0,0),(1206,'cost-of-living',1,0,0,0);
INSERT INTO naxx_challenge_cost_profile VALUES (1201,'cost-of-living',4,5,6,7,8,9,10),
       (1202,'cost-of-living',4,5,6,7,8,9,10),(1203,'cost-of-living',4,5,6,7,8,9,10),
       (1204,'cost-of-living',4,5,6,7,8,9,10),(1205,'cost-of-living',4,5,6,7,8,9,10),(1206,'cost-of-living',4,5,6,7,8,9,10);
