-- CSA-CLA-001. DISPOSABLE ip_paid_harness ONLY. Never execute on production,
-- on an owner backup or through the updater. Requires the Core characters
-- schema. Separate from the existing purchase fixtures (own table and GUIDs).
CREATE TABLE harness_fence_reservation (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    buyer_guid INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(2201,22,'FnLegacy',1,1,0,60,1000,'',0),
(2202,22,'FnStale',1,1,0,60,1000,'',0),
(2203,22,'FnSettle',1,1,0,60,1000,'',0),
(2204,22,'FnBusy',1,1,0,60,1000,'',0),
(2205,22,'FnUncertain',1,1,0,60,1000,'',0),
(2206,22,'FnMixed',1,1,0,60,1000,'',0);
