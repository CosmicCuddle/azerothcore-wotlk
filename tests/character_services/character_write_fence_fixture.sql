-- CSA-CLA-001. DISPOSABLE ip_paid_harness ONLY. Never execute on production,
-- on an owner backup or through the updater. Requires the Core characters
-- schema and NO IP schema: ip_alt_active_operation and ip_alt_resolution
-- below are minimal stand-ins for IP's durable active-operation (hold) and
-- resolution rows (only what the Core guard and the steps read). CREATE fails loudly if the real
-- IP table is present; DEV-01 maps the steps to the real IP schema.
CREATE TABLE ip_alt_active_operation (
    buyer_guid INT UNSIGNED NOT NULL PRIMARY KEY,
    operation_id BIGINT UNSIGNED NOT NULL UNIQUE
) ENGINE=InnoDB;
-- Stand-in for IP's exact resolution row: active row + resolution = a
-- resolved hold retained until the successor's verified release.
CREATE TABLE ip_alt_resolution (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    buyer_guid INT UNSIGNED NOT NULL,
    outcome TINYINT UNSIGNED NOT NULL CHECK (outcome IN (1,2)) -- 1 settled, 2 cancelled (no effect)
) ENGINE=InnoDB;
CREATE TABLE harness_fence_reservation (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    buyer_guid INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
CREATE TABLE harness_fence_receipt (
    operation_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    buyer_guid INT UNSIGNED NOT NULL,
    price INT UNSIGNED NOT NULL
) ENGINE=InnoDB;
INSERT INTO characters(guid,account,name,race,class,gender,level,money,taximask,innTriggerId) VALUES
(2201,22,'FnLegacy',1,1,0,60,1000,'',0),
(2202,22,'FnStale',1,1,0,60,1000,'',0),
(2203,22,'FnSettle',1,1,0,60,1000,'',0),
(2204,22,'FnBusy',1,1,0,60,1000,'',0),
(2205,22,'FnUncertain',1,1,0,60,1000,'',0),
(2206,22,'FnMixed',1,1,0,60,1000,'',0),
(2207,22,'FnTaint',1,1,0,60,1000,'',0),
(2208,22,'FnRawDebit',1,1,0,60,1000,'',0),
(2209,22,'FnRefused',1,1,0,60,1000,'',0),
(2210,22,'FnCrashSet',1,1,0,60,1000,'',0),
(2211,22,'FnRelease',1,1,0,60,1000,'',0);
