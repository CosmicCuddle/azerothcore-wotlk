# Disposable MySQL 8.0.46 run: exact commands (A1–A5, U6, U7)

Coordination #80 7277122950. **NOT RUN. No approval is implied.** Nothing here has been executed. Every step below
needs the owner's explicit approval, recorded as `PB59_NATIVE_APPROVAL=owner-approved:<comment id>`. The scripts
refuse to start without that token.

**Scope:**
- the installed `/usr/sbin/mysqld 8.0.46-0ubuntu0.24.04.5` only;
- socket only (`--skip-networking --mysqlx=OFF`);
- fictional accounts and data;
- no MariaDB, TCP/TLS, installs, worldserver, owner data, configs or credentials.

## 0. Host preparation (system changes: part of the approval)

These create OS identities only, and install no packages.

```bash
groupadd --system pb59probe
useradd --system --no-create-home --shell /usr/sbin/nologin --user-group pb59mysqld   # own primary group
useradd --system --no-create-home --shell /usr/sbin/nologin --groups pb59probe rbreader
useradd --system --no-create-home --shell /usr/sbin/nologin rbother          # not in pb59probe
install -d -o root -g root -m 0755 /srv/pb59
```

The OS accounts are used as follows:
- `pb59mysqld` runs the daemon.
- `rbreader` is the fictional readback OS user.
- `rbother` is the negative control. It can't traverse the instance tree, so it can't reach the socket at all.

They are removed at the end (§7).

## 1. Start

```bash
export PB59_NATIVE_APPROVAL=owner-approved:<id>
tests/pb59/native/disposable_mysql.sh check --daemon-user pb59mysqld --client-group pb59probe --parent /srv/pb59
ROOT=$(tests/pb59/native/disposable_mysql.sh start --daemon-user pb59mysqld --client-group pb59probe --parent /srv/pb59)
SOCK=$ROOT/run/mysqld.sock
PRIV=$(mktemp -d /root/pb59-evidence.XXXXXXXX)       # private evidence, 0700 by umask
M="mysql --no-defaults --socket=$SOCK --user=root --batch --skip-column-names"
```

`start` performs these checks:
- `mysqld` is exactly the expected version;
- the daemon user is not root and has no login shell;
- the parent directory is root-owned and not group- or world-writable;
- no other `mysqld` is running;
- the tree comes from `mktemp`, mode 0750 with owner `pb59mysqld` and group `pb59probe`; `data/` and `nofiles/` are daemon-only;
- every call uses `--no-defaults`;
- the PID file equals the started child, `/proc/<pid>/exe` is `mysqld`, and the process runs as the daemon user;
- the socket is 0660 and owned by group `pb59probe`.

It then records `instance.env` with the PID and its `/proc` start time.

## 2. Fixture (instance root, fictional)

```bash
$M <<'SQL'
INSTALL PLUGIN auth_socket SONAME 'auth_socket.so';    -- not loaded by default in MySQL 8.0.46
CREATE DATABASE probe;
CREATE TABLE probe.character_inventory (guid INT UNSIGNED, bag INT UNSIGNED, slot TINYINT UNSIGNED, item INT UNSIGNED PRIMARY KEY);
CREATE TABLE probe.item_instance (guid INT UNSIGNED PRIMARY KEY, itemEntry INT UNSIGNED, owner_guid INT UNSIGNED, durability SMALLINT UNSIGNED);
CREATE TABLE probe.character_gifts (guid INT UNSIGNED, item_guid INT UNSIGNED PRIMARY KEY, entry INT UNSIGNED, flags INT UNSIGNED);
CREATE TABLE probe.unrelated (id INT PRIMARY KEY);
CREATE USER 'rbreader'@'localhost' IDENTIFIED WITH auth_socket AS 'rbreader';
GRANT SELECT ON probe.character_inventory TO 'rbreader'@'localhost';
GRANT SELECT ON probe.item_instance TO 'rbreader'@'localhost';
GRANT SELECT ON probe.character_gifts TO 'rbreader'@'localhost';
CREATE DATABASE mdl_probe;
CREATE TABLE mdl_probe.t (id INT UNSIGNED PRIMARY KEY, v INT NOT NULL) ENGINE=InnoDB;
INSERT INTO mdl_probe.t VALUES (1, 100), (2, 200);
SQL
```

## 3. A1–A5: each outcome recorded separately

| | Command | Record |
|---|---|---|
| A1 | `runuser -u rbreader -- mysql --no-defaults --socket=$SOCK --user=rbreader -e 'SELECT CURRENT_USER()'` and the controls `runuser -u rbother -- mysql --no-defaults --socket=$SOCK --user=rbreader -e 'SELECT 1'` (expect it can't reach the socket) and, as OS root, `mysql --no-defaults --socket=$SOCK --user=rbreader -e 'SELECT 1'` (expect auth_socket to refuse it) | the exit code, `CURRENT_USER()`, and the errno of each control |
| A2 | `strace -f -e trace=connect,sendto,write,sendmsg -s 1024 -xx -o $PRIV/a2.strace runuser -u rbreader -- mysql --no-defaults --socket=$SOCK --user=rbreader -e 'SELECT 1'` (strace runs as root: rbreader can't write into `$PRIV`). Superseded form: `runuser -u rbreader -- strace -f -e trace=sendto,write,sendmsg -s 256 -o $PRIV/a2.strace mysql --no-defaults --socket=$SOCK --user=rbreader -e 'SELECT 1'` | **Private only.** The client's handshake-response bytes and their length. Post only "auth-response length N, zero password bytes". strace is present, so no install is needed; if it is missing, A2 stays unresolved. |
| A3 | Not in this run. It needs a fake handshake server, which is unwritten. Record the client defaults instead: `mysql --no-defaults --help \| grep -E 'enable-cleartext-plugin\|default-auth'` | the cleartext default; A3 stays **Unknown** |
| A4 | `python3 -I tests/pb59/native/peercred.py $SOCK > $PRIV/a4.json` | pid, uid, start time and executable, checked against `instance.env` |
| A5 | the same collector: SO_PEERCRED is read after `connect()` and before any byte is received or sent (`bytes_sent: 0`) | "pre-credential: path and peer facts; post-handshake: everything SQL" |

## 4. U6: privilege facts, collected as rbreader, then the operator-only facts

```bash
runuser -u rbreader -- mysql --no-defaults --socket=$SOCK --user=rbreader --batch -e "
 SELECT CURRENT_USER(), CURRENT_ROLE(), VERSION();
 SELECT GRANTEE, PRIVILEGE_TYPE, IS_GRANTABLE FROM information_schema.USER_PRIVILEGES;
 SELECT GRANTEE, TABLE_SCHEMA, PRIVILEGE_TYPE, IS_GRANTABLE FROM information_schema.SCHEMA_PRIVILEGES;
 SELECT GRANTEE, TABLE_SCHEMA, TABLE_NAME, PRIVILEGE_TYPE, IS_GRANTABLE FROM information_schema.TABLE_PRIVILEGES;
 SELECT GRANTEE, TABLE_SCHEMA, TABLE_NAME, COLUMN_NAME, PRIVILEGE_TYPE, IS_GRANTABLE FROM information_schema.COLUMN_PRIVILEGES;
 SELECT COUNT(*) FROM mysql.role_edges;" > $PRIV/u6_self.tsv 2> $PRIV/u6_self.err
$M -e "SELECT COUNT(*) FROM mysql.role_edges WHERE TO_USER='rbreader' AND TO_HOST='localhost';
       SELECT COUNT(*) FROM mysql.proxies_priv WHERE (User='rbreader' AND Host='localhost') OR (Proxied_user='rbreader' AND Proxied_host='localhost');" > $PRIV/u6_operator.tsv
```

How to read the results:
- **Raw rows are kept as they come.** Do not assume the `USAGE` row is present or shaped a certain way. The global
  row and its count are recorded exactly as MySQL returns them, and then compared with `EvaluatePrivileges`.
- **The self-read of `mysql.role_edges` is expected to fail.** Record its errno: it shows that role facts are not
  self-readable.
- **Operator facts are an attestation for this instance and this run only.** Each one is stamped with `ROOT`, the
  PID, the start time and the approval id. They are not a durable or continuous trust input, they are not reused
  for another instance, and they expire at teardown.

**Collector note (observed 30 Nov):** `CURRENT_USER()` returns `rbreader@localhost`, while grantee columns
return `'rbreader'@'localhost'`. A collector must normalize both to one form before `EvaluatePrivileges`, or the
evaluator correctly refuses with "wrong account identity". `mysql --force -e` stops at the first error, so run each
self query separately.

## 5. U7: H1–H4

```bash
python3 -I tests/pb59/native/u7_driver.py --socket $SOCK --version 8.0.46-0ubuntu0.24.04.5 --out $PRIV/u7.json
python3 -I tests/pb59/mdl/mdl_classify.py $PRIV/u7.json
```

- **Driver setup.** The driver sets `lock_wait_timeout`, `innodb_lock_wait_timeout` and `autocommit=1` in each
  session. It verifies `CONNECTION_ID()` and `@@autocommit` per session, that the three ids are distinct, and that
  all three are visible to the observer.
- **Error handling.** stderr is merged into the same pipe as stdout, so an error can never be overtaken by its
  sentinel. Only the errno is kept.
- **Timeouts.** A late step is recorded as `timeout` and the run stops.
- **No forced outcome.** H2's errno is whatever the server returns. A run that doesn't match the expectation
  classifies as REFUTED or INCONCLUSIVE, never CONFIRMED.

## 6. Teardown

```bash
tests/pb59/native/disposable_mysql.sh teardown --daemon-user pb59mysqld --root "$ROOT"
```

Before deleting anything, teardown checks:
- the root is a canonical, generated `pb59-mysql.XXXXXXXXXX` tree owned by the daemon user;
- `instance.env` describes exactly this root;
- the PID's `/proc` start time matches, so a reused PID is never signalled;
- the PID's executable is `mysqld`, its command line contains exactly `--datadir=$ROOT/data`, and the PID file is unchanged.

It then shuts down through the private socket and waits for that PID to exit (a `TERM` goes only to that same PID).
It checks that no process still serves the datadir, and only then runs `rm -rf --one-file-system` on the generated
tree.

## 7. After the run

```bash
userdel pb59mysqld
userdel rbreader
userdel rbother
groupdel pb59probe
rmdir /srv/pb59
```

The private evidence in `$PRIV` stays local. Only verdicts, versions, counts and redacted reasons are posted.
