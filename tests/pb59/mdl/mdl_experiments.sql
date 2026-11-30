-- U7 metadata-lock / consistent-snapshot experiment DESIGN (#80 7275221839 item 3). NOT EXECUTED; no approval implied.
-- Run only in a disposable MySQL 8 or MariaDB instance on a throwaway schema with fictional data, by an operator,
-- with three sessions: A (reader, the readback pattern), B (competing DDL/DML), C (observer, PROCESS privilege on the
-- disposable instance only). Each step is tagged `-- [Hn.step session]`; the operator records every step's outcome in
-- the transcript format of mdl_classify.py (status ok|error|blocked|timeout, errno, rows, monotonic time).
-- Every session first runs:  SET SESSION lock_wait_timeout = 10; SET SESSION innodb_lock_wait_timeout = 10;

-- [setup C]
CREATE DATABASE mdl_probe;
CREATE TABLE mdl_probe.t (id INT UNSIGNED PRIMARY KEY, v INT NOT NULL) ENGINE=InnoDB;
INSERT INTO mdl_probe.t VALUES (1, 100), (2, 200);

-- H1: after the reader touches t inside its snapshot, concurrent ALTER waits on the metadata lock.
-- [H1.1 A] SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
-- [H1.2 A] START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
-- [H1.3 A] SELECT 1 FROM mdl_probe.t LIMIT 0;
-- [H1.4 B] ALTER TABLE mdl_probe.t ADD COLUMN h1 INT NULL;            -- expected: blocked
-- [H1.5 C] SELECT STATE FROM information_schema.PROCESSLIST WHERE INFO LIKE 'ALTER TABLE mdl_probe.t%';
--           expected row: 'Waiting for table metadata lock'
-- [H1.6 A] ROLLBACK;                                                    -- then H1.4 completes (record its end time)

-- H2: DDL committed after the snapshot starts but before the reader's first access to t.
-- [H2.1 A] SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
-- [H2.2 A] START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
-- [H2.3 B] ALTER TABLE mdl_probe.t ADD COLUMN h2 INT NULL;            -- expected: ok (A holds no lock on t)
-- [H2.4 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- expected: error 1412 (ER_TABLE_DEF_CHANGED)
-- [H2.5 A] ROLLBACK;

-- H3: a waiting ALTER does not change what the reader sees (and is not evidence the read failed or was protected).
-- [H3.1 A] SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
-- [H3.2 A] START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
-- [H3.3 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- baseline rows
-- [H3.4 B] ALTER TABLE mdl_probe.t ADD COLUMN h3 INT NULL;            -- expected: blocked
-- [H3.5 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- expected: rows identical to H3.3, no error
-- [H3.6 A] ROLLBACK;

-- H4: a snapshot does not exclude writers; a committed write after the snapshot is invisible to the reader.
-- [H4.1 A] SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
-- [H4.2 A] START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
-- [H4.3 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- baseline rows
-- [H4.4 B] UPDATE mdl_probe.t SET v = v + 1 WHERE id = 1;             -- expected: ok, not blocked (autocommit)
-- [H4.5 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- expected: identical to H4.3
-- [H4.6 A] ROLLBACK;
-- [H4.7 A] SELECT id, v FROM mdl_probe.t ORDER BY id;                 -- expected: shows B's committed write

-- [teardown C]
DROP DATABASE mdl_probe;
