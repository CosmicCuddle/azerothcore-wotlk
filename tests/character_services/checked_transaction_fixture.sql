-- DISPOSABLE ip_paid_harness ONLY. Requires historical harness schema.
-- Never execute on production or on an owner backup. No updater path.
CREATE TABLE harness_checked_transaction (
    id INT UNSIGNED PRIMARY KEY,
    value INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
INSERT INTO harness_checked_transaction(id,value) VALUES (1,10);
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId)
VALUES (1220,1,'AltTest1220',1,1,0,60,1000000,'',0);

-- Ordinary save fixture, deliberately separate from paid purchase operation IDs.
-- Loaded only after disposable IP lease schema. No live updater migration.
CREATE TABLE harness_alt_save_assertion (
    save_id BIGINT UNSIGNED NOT NULL,
    phase TINYINT UNSIGNED NOT NULL,
    ok TINYINT UNSIGNED NOT NULL,
    PRIMARY KEY (save_id,phase),
    CHECK (ok=1)
) ENGINE=InnoDB;
CREATE TABLE harness_alt_save_journal (
    save_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    guid INT UNSIGNED NOT NULL,
    account_id INT UNSIGNED NOT NULL,
    lease_epoch BIGINT UNSIGNED NOT NULL,
    prior_revision BIGINT UNSIGNED NOT NULL,
    settled_revision BIGINT UNSIGNED NOT NULL,
    claim_token BINARY(16) NOT NULL,
    outcome TINYINT UNSIGNED NOT NULL,
    before_money INT UNSIGNED NOT NULL,
    requested_money INT UNSIGNED NOT NULL,
    UNIQUE KEY owner_revision (lease_epoch,prior_revision),
    FOREIGN KEY (guid,account_id,lease_epoch)
        REFERENCES harness_alt_lease_epoch(guid,account_id,epoch),
    CHECK (prior_revision>0 AND settled_revision=prior_revision+1),
    CHECK (outcome IN (1,2))
) ENGINE=InnoDB;

-- Dedicated save -> TBC purchase -> final save -> relog regression identities.
-- Never seed on owner DB. Preserve raw stage 7 and exact eight-slot receipt.
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(1231,1,'AltTest1231',1,1,0,60,40000000,'',0),
(1232,1,'AltTest1232',1,1,0,60,40000000,'',0);
INSERT INTO character_settings(guid,source,data) VALUES
(1231,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(1232,'ip_paid_expansion','0 0 0 1 0 0 0 0 ');
INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES
(1231,66001,1),(1231,66002,1),(1231,66003,1),(1231,66004,1),(1231,66005,1),(1231,66006,1),(1231,66007,1),
(1232,66001,1),(1232,66002,1),(1232,66003,1),(1232,66004,1),(1232,66005,1),(1232,66006,1),(1232,66007,1);

-- Separate shared Core ownership purchase test characters.
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(1241,1,'AltTest1241',1,1,0,60,40000000,'',0),
(1242,1,'AltTest1242',1,1,0,60,40000000,'',0);
INSERT INTO character_settings(guid,source,data) VALUES
(1241,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(1242,'ip_paid_expansion','0 0 0 1 0 0 0 0 ');
INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES
(1241,66001,1),(1241,66002,1),(1241,66003,1),(1241,66004,1),(1241,66005,1),(1241,66006,1),(1241,66007,1),
(1242,66001,1),(1242,66002,1),(1242,66003,1),(1242,66004,1),(1242,66005,1),(1242,66006,1),(1242,66007,1);

-- Coordinator purchase regression identities.
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(1243,1,'AltTest1243',1,1,0,60,40000000,'',0),
(1244,1,'AltTest1244',1,1,0,60,40000000,'',0);
INSERT INTO character_settings(guid,source,data) VALUES
(1243,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(1244,'ip_paid_expansion','0 0 0 1 0 0 0 0 ');
INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES
(1243,66001,1),(1243,66002,1),(1243,66003,1),(1243,66004,1),(1243,66005,1),(1243,66006,1),(1243,66007,1),
(1244,66001,1),(1244,66002,1),(1244,66003,1),(1244,66004,1),(1244,66005,1),(1244,66006,1),(1244,66007,1);

-- Purchase-scoped expansion fixtures, only in the disposable schema.
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(1251,1,'AltTest1251',1,1,0,60,40000000,'',0),
(1252,1,'AltTest1252',1,1,0,70,100000000,'',0);
INSERT INTO character_settings(guid,source,data) VALUES
(1251,'ip_paid_expansion','0 0 0 1 0 0 0 0 '),
(1252,'ip_paid_expansion','1 0 0 1 25000000 1799999999 0 0 ');
INSERT INTO character_queststatus_rewarded(guid,quest,active) VALUES
(1251,66007,1),(1252,66013,1);
