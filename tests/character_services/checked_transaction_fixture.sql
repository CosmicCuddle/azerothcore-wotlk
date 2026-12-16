-- DISPOSABLE ip_paid_harness ONLY. Requires historical harness schema.
-- Never execute on production or on an owner backup. No updater path.
CREATE TABLE harness_checked_transaction (
    id INT UNSIGNED PRIMARY KEY,
    value INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
INSERT INTO harness_checked_transaction(id,value) VALUES (1,10);
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)
VALUES (1220,1,'AltTest1220',1,1,0,60,1000000,'',0);
