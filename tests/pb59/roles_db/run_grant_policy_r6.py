#!/usr/bin/env python3
"""TEST-ONLY R6: the actual #151 grant-isolation policy, run on attestations observed from a real disposable MySQL.

The owner approved disposable account and role tests (#80 7422774902). CS01 #80 7423123607 D2 asked for R6 to be
finished with the actual policy, including nested and inactive role escalation, and for proof that the metadata
observer doesn't broaden the writer.

The runner does the following:
- starts a new socket-only MySQL 8.0.46 and provisions the R1-R9 schemas, accounts and the exact R1 grants
  (plan grants plus the R8 LOCK TABLES on the custody schema, which D1 option A accepted);
- loads the policy byte-for-byte from a git ref (--policy-ref), records its blob, and imports it from the run root;
- observes the server as the dba (root) through a read-only observer that reads mysql.user, mysql.db,
  mysql.tables_priv, mysql.columns_priv, mysql.procs_priv, mysql.global_grants, mysql.proxies_priv,
  mysql.role_edges, mysql.default_roles, the role globals and every definer-context object;
- for each scenario, applies a change as root, observes, evaluates, proves the escalation live under the affected
  account where there is one, undoes the change, and checks the re-observed attestation equals the baseline;
- runs the exact Core writer flow and operator clearance (roles_db_case.cpp) under the baseline grants, and the
  writer flow without LOCK TABLES, so READY and NOT_READY are tied to what the accounts can actually do;
- checks the writer's own session can read the context the startup observer reads (VERSION() and the rest) without
  any extra privilege, cannot read the grant tables, and that its grants are unchanged by observation;
- CS01 #68 7425977446 §1/§4: attests the bound character schema and every object's definition digest; gives the
  protected-grant writer exactly INSERT on item_instance and character_inventory (an isolated proposal) and proves
  live what that does and does not allow; and judges real changes to the built-ins (an extra or revoked grant, a
  redefined trigger, extra objects, an unlocked account).

Passwords are random, live only in this process and the child's environment, and are never written anywhere. The
instance is deleted afterwards. The report sets release_acceptance false.
"""
import argparse
import base64
import hashlib
import importlib.util
import json
import os
import secrets
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "collector_db"))
sys.path.insert(0, str(HERE.parent / "writer_db"))
from run_collector_db_acceptance import MIGRATION, SOURCE, STABLE_CORE, TABLES  # noqa: E402
from run_roles_db_acceptance import CHAR_DB, CUSTODY_DB, CUSTODY_TABLES, TEMPLATES, build  # noqa: E402
from run_writer_db_acceptance import EXPECTED_VERSION, MYSQLD, Server, die  # noqa: E402

POLICY_PATH = "tests/pb59/grant_isolation_policy.py"
WRITER, OPERATOR, WORLD, UPDATER, READBACK = ("pb59_writer", "pb59_operator", "acore_world", "acore_updater",
                                              "pb59_readback")
ACCOUNTS = [WRITER, OPERATOR, WORLD, UPDATER, READBACK]
CHARACTER_INSERTS = ("item_instance", "character_inventory")
SYSTEM = ["'mysql.infoschema'@'localhost'", "'mysql.session'@'localhost'", "'mysql.sys'@'localhost'"]


def acct(name, host="localhost"):
    return f"'{name}'@'{host}'"


def role(name):
    return acct(name, "%")


BINDINGS = {"world": [acct(WORLD)], "updater": [acct(UPDATER)], "writer": [acct(WRITER)],
            "resolver": [acct(OPERATOR)], "readback": [acct(READBACK)], "dba": [acct("root")], "system": SYSTEM,
            "role": []}


def baseline_grants():
    """The exact R1-R9 plan grants (run_roles_db_acceptance.plan_grants, minus its R7 role and the pb59_broad
    negative control), plus the R8 LOCK TABLES, plus ordinary world, updater and readback accounts."""
    c, w, o = CUSTODY_DB, acct(WRITER), acct(OPERATOR)
    g = [f"GRANT SELECT, UPDATE (last_generation) ON {c}.pb59_custody_store TO {w}"]
    g += [f"GRANT SELECT, INSERT ON {c}.{t} TO {w}" for t in CUSTODY_TABLES[1:]]
    g += [f"GRANT SELECT ON {c}.{t} TO {o}" for t in CUSTODY_TABLES]
    g += [f"GRANT UPDATE (cleared_at, resolved_by, resolution_code, evidence_digest) ON {c}.pb59_custody_attempt "
          f"TO {o}"]
    g += [f"GRANT DELETE ON {c}.{t} TO {o}" for t in ("pb59_custody_active_owner", "pb59_custody_active_item")]
    g += [f"GRANT SELECT ON {CHAR_DB}.{t} TO {o}" for t in TABLES]
    g += [f"GRANT LOCK TABLES ON {c}.* TO {w}", f"GRANT LOCK TABLES ON {c}.* TO {o}"]          # R8 / D1-A
    g += [f"GRANT INSERT ON {CHAR_DB}.{t} TO {w}" for t in CHARACTER_INSERTS]                  # CS01 §4 proposal
    g += [f"GRANT SELECT, INSERT, UPDATE, DELETE ON {CHAR_DB}.* TO {acct(WORLD)}",
          f"GRANT SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, INDEX ON {CHAR_DB}.* TO {acct(UPDATER)}",
          f"GRANT SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, INDEX ON acore_world.* TO {acct(UPDATER)}"]
    g += [f"GRANT SELECT ON {CHAR_DB}.{t} TO {acct(READBACK)}" for t in ("character_inventory", "item_instance",
                                                                          "character_gifts")]
    return g


# --- observer: read-only, as the dba ---------------------------------------------------------------------------
STATIC = {"Select": "SELECT", "Insert": "INSERT", "Update": "UPDATE", "Delete": "DELETE", "Create": "CREATE",
          "Drop": "DROP", "Reload": "RELOAD", "Shutdown": "SHUTDOWN", "Process": "PROCESS", "File": "FILE",
          "References": "REFERENCES", "Index": "INDEX", "Alter": "ALTER", "Show_db": "SHOW DATABASES",
          "Super": "SUPER", "Create_tmp_table": "CREATE TEMPORARY TABLES", "Lock_tables": "LOCK TABLES",
          "Execute": "EXECUTE", "Repl_slave": "REPLICATION SLAVE", "Repl_client": "REPLICATION CLIENT",
          "Create_view": "CREATE VIEW", "Show_view": "SHOW VIEW", "Create_routine": "CREATE ROUTINE",
          "Alter_routine": "ALTER ROUTINE", "Create_user": "CREATE USER", "Event": "EVENT", "Trigger": "TRIGGER",
          "Create_tablespace": "CREATE TABLESPACE", "Create_role": "CREATE ROLE", "Drop_role": "DROP ROLE"}
GRANT_TABLES = ["user", "db", "tables_priv", "columns_priv", "procs_priv", "global_grants", "proxies_priv",
                "role_edges", "default_roles"]


class Observer:
    def __init__(self, server):
        self.server = server

    def rows(self, sql, db="mysql"):
        out = self.server.sql(sql, db)
        if out is None:
            die(f"observer query failed: {sql[:80]}")
        return [line.split("\t") for line in out.splitlines()] if out else []

    def priv_columns(self, table):
        return [r[0] for r in self.rows("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = "
                                        f"'mysql' AND TABLE_NAME = '{table}' AND COLUMN_NAME LIKE '%\\_priv' "
                                        "ORDER BY ORDINAL_POSITION")]

    def attest(self):
        version, partial, lctn, mandatory, activate_all = self.rows(
            "SELECT VERSION(), @@partial_revokes, @@lower_case_table_names, @@mandatory_roles, "
            "@@activate_all_roles_on_login")[0]
        grants = []

        def fact(account, privilege, schema="", table="", column="", grantable=False):
            grants.append({"account": account, "privilege": privilege, "schema": schema, "table": table,
                           "column": column, "grantable": grantable})

        user_cols = [c for c in self.priv_columns("user") if c[:-5] in STATIC or c == "Grant_priv"]
        accounts = {}
        for r in self.rows(f"SELECT User, Host, account_locked, {', '.join(user_cols)} FROM user"):
            a = acct(r[0], r[1])
            accounts[a] = {"any_role": False, "any_proxy": False, "locked": r[2] == "Y"}
            flags = dict(zip(user_cols, r[3:]))
            held = [STATIC[c[:-5]] for c in user_cols if c != "Grant_priv" and flags[c] == "Y"]
            for p in held or ["USAGE"]:
                fact(a, p, grantable=flags["Grant_priv"] == "Y")
        for user, host, priv, wgo in self.rows("SELECT USER, HOST, PRIV, WITH_GRANT_OPTION FROM global_grants"):
            fact(acct(user, host), priv, grantable=wgo == "Y")
        db_cols = [c for c in self.priv_columns("db") if c[:-5] in STATIC or c == "Grant_priv"]
        for r in self.rows(f"SELECT User, Host, Db, {', '.join(db_cols)} FROM db"):
            flags = dict(zip(db_cols, r[3:]))
            held = [STATIC[c[:-5]] for c in db_cols if c != "Grant_priv" and flags[c] == "Y"]
            for p in held or ["USAGE"]:
                fact(acct(r[0], r[1]), p, r[2], grantable=flags["Grant_priv"] == "Y")
        table_grant = {}
        for user, host, db, table, tpriv in self.rows("SELECT User, Host, Db, Table_name, Table_priv FROM "
                                                      "tables_priv"):
            privs = [p for p in tpriv.split(",") if p]
            table_grant[(user, host, db, table)] = "Grant" in privs
            for p in [p for p in privs if p != "Grant"] or ["USAGE"]:
                fact(acct(user, host), p.upper(), db, table, grantable="Grant" in privs)
        for user, host, db, table, column, cpriv in self.rows("SELECT User, Host, Db, Table_name, Column_name, "
                                                              "Column_priv FROM columns_priv"):
            for p in [p for p in cpriv.split(",") if p]:
                fact(acct(user, host), p.upper(), db, table, column,
                     grantable=table_grant.get((user, host, db, table), False))
        for user, host, db, routine, ppriv in self.rows("SELECT User, Host, Db, Routine_name, Proc_priv FROM "
                                                        "procs_priv"):
            privs = [p for p in ppriv.split(",") if p]
            for p in [p for p in privs if p != "Grant"] or ["USAGE"]:
                fact(acct(user, host), p.upper(), db, routine, grantable="Grant" in privs)
        for user, host in self.rows("SELECT DISTINCT User, Host FROM proxies_priv"):
            if acct(user, host) in accounts:
                accounts[acct(user, host)]["any_proxy"] = True
        edges = []
        for fu, fh, tu, th, admin in self.rows("SELECT FROM_USER, FROM_HOST, TO_USER, TO_HOST, WITH_ADMIN_OPTION "
                                               "FROM role_edges"):
            edges.append({"role": acct(fu, fh), "grantee": acct(tu, th), "admin": admin == "Y"})
            if acct(tu, th) in accounts:
                accounts[acct(tu, th)]["any_role"] = True
        defaults = [{"account": acct(u, h), "role": acct(ru, rh)} for h, u, rh, ru in
                    self.rows("SELECT HOST, USER, DEFAULT_ROLE_HOST, DEFAULT_ROLE_USER FROM default_roles")]
        objects = []

        def definer(text):
            user, host = text.rsplit("@", 1)
            return acct(user, host)

        def digest(encoded):
            # sha256 of the definition fields joined by newlines (policy definition_digest). The values arrive as
            # base64, because the batch client escapes newlines and tabs; TO_BASE64 wraps at 76 characters.
            return hashlib.sha256(base64.b64decode(encoded.replace("\\n", ""))).hexdigest()
        for schema, name, kind, who, security, body in self.rows(
                "SELECT ROUTINE_SCHEMA, ROUTINE_NAME, ROUTINE_TYPE, DEFINER, SECURITY_TYPE, "
                "TO_BASE64(COALESCE(ROUTINE_DEFINITION, '')) FROM information_schema.ROUTINES", "information_schema"):
            objects.append({"type": kind.lower(), "schema": schema, "name": name, "definer": definer(who),
                            "sql_security": security, "definition_sha256": digest(body)})
        for schema, name, who, security, body in self.rows(
                "SELECT TABLE_SCHEMA, TABLE_NAME, DEFINER, SECURITY_TYPE, TO_BASE64(COALESCE(VIEW_DEFINITION, '')) "
                "FROM information_schema.VIEWS", "information_schema"):
            objects.append({"type": "view", "schema": schema, "name": name, "definer": definer(who),
                            "sql_security": security, "definition_sha256": digest(body)})
        for schema, name, who, body in self.rows(
                "SELECT TRIGGER_SCHEMA, TRIGGER_NAME, DEFINER, TO_BASE64(CONCAT_WS('\\n', ACTION_TIMING, "
                "EVENT_MANIPULATION, EVENT_OBJECT_SCHEMA, EVENT_OBJECT_TABLE, ACTION_ORIENTATION, ACTION_STATEMENT)) "
                "FROM information_schema.TRIGGERS", "information_schema"):
            objects.append({"type": "trigger", "schema": schema, "name": name, "definer": definer(who),
                            "sql_security": "DEFINER", "definition_sha256": digest(body)})
        for schema, name, who, body in self.rows(
                "SELECT EVENT_SCHEMA, EVENT_NAME, DEFINER, TO_BASE64(COALESCE(EVENT_DEFINITION, '')) FROM "
                "information_schema.EVENTS", "information_schema"):
            objects.append({"type": "event", "schema": schema, "name": name, "definer": definer(who),
                            "sql_security": "DEFINER", "definition_sha256": digest(body)})
        grants.sort(key=lambda g: tuple(str(g[k]) for k in ("account", "schema", "table", "column", "privilege")))
        objects.sort(key=lambda o: (o["type"], o["schema"], o["name"]))
        edges.sort(key=lambda e: (e["grantee"], e["role"]))
        defaults.sort(key=lambda d: (d["account"], d["role"]))
        return {"character_schema": CHAR_DB,                    # the startup binding's, not observed
                "profile": {"flavor": "mysql", "version": version, "partial_revokes": partial == "1",
                            "lower_case_table_names": int(lctn)},
                "accounts": accounts, "grants": grants, "stored_objects": objects,
                "role_graph": {"edges": edges, "default_roles": defaults, "mandatory_roles": mandatory,
                               "activate_all_roles_on_login": activate_all == "1"}}

    def checksums(self):
        return self.server.sql("CHECKSUM TABLE " + ", ".join(f"mysql.{t}" for t in GRANT_TABLES), "mysql")


def load_policy(ref, root):
    text = subprocess.run(["git", "-C", str(SOURCE), "show", f"{ref}:{POLICY_PATH}"], capture_output=True,
                          check=True).stdout
    path = root / "policy" / "grant_isolation_policy.py"
    path.parent.mkdir(mode=0o700)
    path.write_bytes(text)
    commit = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", ref], capture_output=True, text=True,
                            check=True).stdout.strip()
    spec = importlib.util.spec_from_file_location("grant_isolation_policy_r6", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module, {"ref": ref, "commit": commit,
                    "blob": hashlib.sha1(b"blob %d\0" % len(text) + text).hexdigest()}


# --- scenarios ---------------------------------------------------------------------------------------------------
C = CUSTODY_DB
MYSQL_SYS = "'mysql.sys'@'localhost'"
ITEM = f"INSERT INTO {CHAR_DB}.item_instance (guid, itemEntry, owner_guid, enchantments) VALUES ({{}}, 1, 900, '')"
LINK = f"INSERT INTO {CHAR_DB}.character_inventory (guid, bag, slot, item) VALUES (900, 0, 23, {{}})"
MAIL = f"INSERT INTO {CHAR_DB}.mail_items (mail_id, item_guid, receiver) VALUES (1, {{}}, 900)"
# The built-in trigger exactly as 8.0.46 creates it (its digest is the policy's reviewed one; the restore check
# compares the re-observed digest with the baseline). Run over stdin, because the body contains semicolons.
SYS_CONFIG_UPDATE_TRIGGER = (
    "DELIMITER //\n"
    "CREATE DEFINER = 'mysql.sys'@'localhost' TRIGGER sys.sys_config_update_set_user BEFORE UPDATE ON sys.sys_config "
    "FOR EACH ROW BEGIN\n"
    "    IF @sys.ignore_sys_config_triggers != true AND NEW.set_by IS NULL THEN\n"
    "        SET NEW.set_by = USER();\n"
    "    END IF;\n"
    "END//\n"
    "DELIMITER ;\n")
ALL_ROLE, INNER, OUTER, PLAIN = "pb59_custody_all", "pb59_inner", "pb59_outer", "pb59_plain"
DEL_ACTIVE = f"DELETE FROM {C}.pb59_custody_active_owner WHERE 1 = 0"
# name: (setup, teardown, extra role bindings, security, [reason substrings], readiness or None, live proof)
# A live proof is (account, [statements], {line: "ok" | "denied"}, {line: expected scalar}); lines count from 1.
SCENARIOS = [
    ("r7_inactive_non_default_role_on_writer",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", f"GRANT {ALL_ROLE} TO {acct(WRITER)}"],
     [f"DROP ROLE {ALL_ROLE}"], [role(ALL_ROLE)], "REFUSED",
     [f"{acct(WRITER)} (writer): holds role {role(ALL_ROLE)}",
      f"{acct(WRITER)} (writer) via role {role(ALL_ROLE)}: schema-level grant on {C} reaches custody"], None,
     (WRITER, ["SELECT CONCAT('role=', CURRENT_ROLE())", DEL_ACTIVE, "SET ROLE ALL", DEL_ACTIVE],
      {2: "denied", 3: "ok", 4: "ok"}, {1: "role=NONE"})),
    ("nested_roles_reach_world",
     [f"CREATE ROLE {INNER}, {OUTER}", f"GRANT DELETE ON {C}.pb59_custody_active_owner TO {INNER}",
      f"GRANT {INNER} TO {OUTER}", f"GRANT {OUTER} TO {acct(WORLD)}"],
     [f"DROP ROLE {INNER}, {OUTER}"], [role(INNER), role(OUTER)], "REFUSED",
     [f"{acct(WORLD)} (world): holds role {role(OUTER)}",
      f"{acct(WORLD)} (world) via role {role(INNER)}: custody privilege not allowed for this role"], None,
     (WORLD, [DEL_ACTIVE, "SET ROLE ALL", DEL_ACTIVE], {1: "denied", 2: "ok", 3: "ok"}, {})),
    ("ordinary_account_granted_as_role",
     [f"GRANT {acct(OPERATOR)} TO {acct(WORLD)}"], [f"REVOKE {acct(OPERATOR)} FROM {acct(WORLD)}"], [], "REFUSED",
     [f"{acct(WORLD)} (world): holds role {acct(OPERATOR)}",
      f"{acct(WORLD)} (world) via role {acct(OPERATOR)}: custody privilege not allowed for this role"], None,
     (WORLD, [DEL_ACTIVE, "SET ROLE ALL", DEL_ACTIVE,
              f"UPDATE {C}.pb59_custody_attempt SET cleared_at = cleared_at WHERE 1 = 0"],
      {1: "denied", 2: "ok", 3: "ok", 4: "ok"}, {})),
    ("mandatory_roles_reach_every_account",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", f"SET GLOBAL mandatory_roles = '{ALL_ROLE}'"],
     ["SET GLOBAL mandatory_roles = ''", f"DROP ROLE {ALL_ROLE}"], [role(ALL_ROLE)], "REFUSED",
     ["mandatory_roles is set: every account would hold those roles"], None,
     (WORLD, [DEL_ACTIVE, "SET ROLE ALL", DEL_ACTIVE], {1: "denied", 2: "ok", 3: "ok"}, {})),
    ("activate_all_roles_on_login",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", f"GRANT {ALL_ROLE} TO {acct(WRITER)}",
      "SET GLOBAL activate_all_roles_on_login = ON"],
     ["SET GLOBAL activate_all_roles_on_login = OFF", f"DROP ROLE {ALL_ROLE}"], [role(ALL_ROLE)], "REFUSED",
     ["activate_all_roles_on_login is ON", f"{acct(WRITER)} (writer): holds role {role(ALL_ROLE)}"], None,
     (WRITER, ["SELECT CONCAT('role=', CURRENT_ROLE())", DEL_ACTIVE], {2: "ok"},
      {1: f"role=`{ALL_ROLE}`@`%`"})),
    ("default_role_on_writer",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", f"GRANT {ALL_ROLE} TO {acct(WRITER)}",
      f"SET DEFAULT ROLE ALL TO {acct(WRITER)}"],
     [f"DROP ROLE {ALL_ROLE}"], [role(ALL_ROLE)], "REFUSED",
     [f"{acct(WRITER)} (writer): holds role {role(ALL_ROLE)}"], None,
     (WRITER, ["SELECT CONCAT('role=', CURRENT_ROLE())", DEL_ACTIVE], {2: "ok"}, {1: f"role=`{ALL_ROLE}`@`%`"})),
    ("admin_option_lets_resolver_spread_a_role",
     [f"CREATE ROLE {PLAIN}", f"GRANT {PLAIN} TO {acct(OPERATOR)} WITH ADMIN OPTION"],
     [f"DROP ROLE {PLAIN}"], [role(PLAIN)], "REFUSED",
     [f"{acct(OPERATOR)} (resolver): holds role {role(PLAIN)} WITH ADMIN OPTION"], None,
     (OPERATOR, [f"GRANT {PLAIN} TO {acct(WORLD)}", f"REVOKE {PLAIN} FROM {acct(WORLD)}"],
      {1: "ok", 2: "ok"}, {})),
    ("harmless_role_on_world_is_still_refused",
     [f"CREATE ROLE {PLAIN}", f"GRANT {PLAIN} TO {acct(WORLD)}"], [f"DROP ROLE {PLAIN}"], [role(PLAIN)], "REFUSED",
     [f"{acct(WORLD)} (world): holds role {role(PLAIN)}"], None, None),
    ("role_held_only_by_dba_is_accepted",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", f"GRANT {ALL_ROLE} TO {acct('root')}",
      f"SET DEFAULT ROLE ALL TO {acct('root')}"],
     [f"DROP ROLE {ALL_ROLE}"], [role(ALL_ROLE)], "ACCEPTED", [], "READY", None),
    ("role_granted_to_unbound_account",
     [f"CREATE ROLE {ALL_ROLE}", f"GRANT ALL ON {C}.* TO {ALL_ROLE}", "CREATE USER 'pb59_ghost'@'localhost' "
      "ACCOUNT LOCK", f"GRANT {ALL_ROLE} TO 'pb59_ghost'@'localhost'"],
     [f"DROP ROLE {ALL_ROLE}", "DROP USER 'pb59_ghost'@'localhost'"], [role(ALL_ROLE)], "REFUSED",
     ["'pb59_ghost'@'localhost': role granted to an unbound account"], None, None),
    ("lock_tables_wildcard_schema_on_writer",
     [f"GRANT LOCK TABLES ON `acore%`.* TO {acct(WRITER)}"], [f"REVOKE LOCK TABLES ON `acore%`.* FROM "
                                                              f"{acct(WRITER)}"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): schema-level grant on acore% reaches custody"], None, None),
    ("lock_tables_on_custody_for_world",
     [f"GRANT LOCK TABLES ON {C}.* TO {acct(WORLD)}"], [f"REVOKE LOCK TABLES ON {C}.* FROM {acct(WORLD)}"], [],
     "REFUSED", [f"{acct(WORLD)} (world): schema-level grant on {C} reaches custody"], None,
     (WORLD, [f"LOCK TABLES {C}.pb59_custody_store READ", "UNLOCK TABLES"], {1: "denied", 2: "ok"}, {})),
    ("grant_option_on_writer_table",
     [f"GRANT SELECT ON {C}.pb59_custody_store TO {acct(WRITER)} WITH GRANT OPTION"],
     [f"REVOKE GRANT OPTION ON {C}.pb59_custody_store FROM {acct(WRITER)}"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): GRANT OPTION"], None,
     (WRITER, [f"GRANT SELECT ON {C}.pb59_custody_store TO {acct(WORLD)}",
               f"REVOKE SELECT ON {C}.pb59_custody_store FROM {acct(WORLD)}"], {1: "ok", 2: "ok"}, {})),
    ("clearance_column_on_writer",
     [f"GRANT UPDATE (cleared_at) ON {C}.pb59_custody_attempt TO {acct(WRITER)}"],
     [f"REVOKE UPDATE (cleared_at) ON {C}.pb59_custody_attempt FROM {acct(WRITER)}"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): custody privilege not allowed for this role"], None, None),
    ("writer_insert_on_store_row",
     [f"GRANT INSERT ON {C}.pb59_custody_store TO {acct(WRITER)}"],
     [f"REVOKE INSERT ON {C}.pb59_custody_store FROM {acct(WRITER)}"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): custody privilege not allowed for this role"], None, None),
    ("definer_procedure_bridges_writer_rights_to_world",
     [f"CREATE DEFINER = {acct(WRITER)} PROCEDURE {CHAR_DB}.pb59_bridge() SQL SECURITY DEFINER "
      f"SELECT COUNT(*) FROM {C}.pb59_custody_attempt",
      f"GRANT EXECUTE ON PROCEDURE {CHAR_DB}.pb59_bridge TO {acct(WORLD)}",
      f"GRANT EXECUTE ON PROCEDURE {CHAR_DB}.pb59_bridge TO {acct(WRITER)}"],    # a definer needs EXECUTE too
     [f"DROP PROCEDURE {CHAR_DB}.pb59_bridge"], [], "REFUSED",
     [f"procedure {CHAR_DB}.pb59_bridge: definer-context object as {acct(WRITER)} bridges custody rights"], None,
     (WORLD, [f"SELECT COUNT(*) FROM {C}.pb59_custody_attempt", f"CALL {CHAR_DB}.pb59_bridge()"],
      {1: "denied", 2: "ok"}, {})),
    # CS01 #68 7425977446 §4: the protected-grant writer's character grants (isolated proposal).
    ("writer_without_character_inserts",
     [f"REVOKE INSERT ON {CHAR_DB}.{t} FROM {acct(WRITER)}" for t in CHARACTER_INSERTS],
     [f"GRANT INSERT ON {CHAR_DB}.{t} TO {acct(WRITER)}" for t in CHARACTER_INSERTS], [], "ACCEPTED", [],
     "NOT_READY", (WRITER, [ITEM.format(990003)], {1: "denied"}, {})),
    ("writer_update_on_item_instance",
     [f"GRANT UPDATE ON {CHAR_DB}.item_instance TO {acct(WRITER)}"],
     [f"REVOKE UPDATE ON {CHAR_DB}.item_instance FROM {acct(WRITER)}"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): character-schema privilege not allowed for the protected-grant writer"], None,
     # A blind UPDATE needs only UPDATE; one whose WHERE or SET reads a column also needs SELECT on it.
     (WRITER, [f"UPDATE {CHAR_DB}.item_instance SET count = 7", f"UPDATE {CHAR_DB}.item_instance SET count = 7 "
               "WHERE guid = 1"], {1: "ok", 2: "denied"}, {})),
    ("writer_delete_enables_replace",
     [f"GRANT DELETE ON {CHAR_DB}.character_inventory TO {acct(WRITER)}"],
     [f"REVOKE DELETE ON {CHAR_DB}.character_inventory FROM {acct(WRITER)}",
      f"DELETE FROM {CHAR_DB}.character_inventory WHERE item = 990004"], [], "REFUSED",
     [f"{acct(WRITER)} (writer): character-schema privilege not allowed for the protected-grant writer"], None,
     (WRITER, [LINK.format(990004).replace("INSERT", "REPLACE", 1)] * 2, {1: "ok", 2: "ok"}, {})),
    ("writer_schema_level_insert_on_characters",
     [f"GRANT INSERT ON {CHAR_DB}.* TO {acct(WRITER)}"],
     [f"REVOKE INSERT ON {CHAR_DB}.* FROM {acct(WRITER)}",
      f"DELETE FROM {CHAR_DB}.mail_items WHERE item_guid = 990005"],
     [], "REFUSED", [f"{acct(WRITER)} (writer): schema-level grant on {CHAR_DB} reaches the character tables"], None,
     (WRITER, [MAIL.format(990005)], {1: "ok"}, {})),
    ("operator_insert_on_item_instance",
     [f"GRANT INSERT ON {CHAR_DB}.item_instance TO {acct(OPERATOR)}"],
     [f"REVOKE INSERT ON {CHAR_DB}.item_instance FROM {acct(OPERATOR)}",
      f"DELETE FROM {CHAR_DB}.item_instance WHERE guid = 990006"], [], "REFUSED",
     [f"{acct(OPERATOR)} (resolver): character-schema write not allowed for this role"], None,
     (OPERATOR, [ITEM.format(990006)], {1: "ok"}, {})),
    ("readback_update_on_character_inventory",
     [f"GRANT UPDATE ON {CHAR_DB}.character_inventory TO {acct(READBACK)}"],
     [f"REVOKE UPDATE ON {CHAR_DB}.character_inventory FROM {acct(READBACK)}"], [], "REFUSED",
     [f"{acct(READBACK)} (readback): character-schema write not allowed for this role"], None, None),
    # CS01 #68 7425977446 §1: the built-in exception holds only for the exact build's facts.
    ("builtin_extra_grant",
     [f"GRANT SELECT ON sys.version TO {MYSQL_SYS}"], [f"REVOKE SELECT ON sys.version FROM {MYSQL_SYS}"], [],
     "REFUSED", [f"{MYSQL_SYS} (system): grant is not a built-in of the supported build"], None, None),
    ("builtin_grant_revoked",
     [f"REVOKE SELECT ON sys.sys_config FROM {MYSQL_SYS}"], [f"GRANT SELECT ON sys.sys_config TO {MYSQL_SYS}"], [],
     "UNKNOWN", ["built-in grants differ from the supported build (missing)"], None, None),
    ("builtin_trigger_redefined",
     ["DROP TRIGGER sys.sys_config_update_set_user",
      f"CREATE DEFINER = {MYSQL_SYS} TRIGGER sys.sys_config_update_set_user BEFORE UPDATE ON sys.sys_config "
      "FOR EACH ROW SET NEW.set_by = CURRENT_USER()"],
     ["DROP TRIGGER sys.sys_config_update_set_user", SYS_CONFIG_UPDATE_TRIGGER], [], "REFUSED",
     ["trigger sys.sys_config_update_set_user: built-in definition differs from the supported build"], None, None),
    ("builtin_extra_invoker_view",
     [f"CREATE DEFINER = {MYSQL_SYS} SQL SECURITY INVOKER VIEW sys.pb59_extra AS SELECT 1 AS n"],
     ["DROP VIEW sys.pb59_extra"], [], "UNKNOWN",
     ["objects defined by built-in accounts differ from the supported build's inventory"], None, None),
    ("builtin_definer_view_bridges_custody",
     [f"CREATE DEFINER = 'mysql.infoschema'@'localhost' SQL SECURITY DEFINER VIEW {CHAR_DB}.pb59_peek AS "
      f"SELECT COUNT(*) AS n FROM {C}.pb59_custody_attempt"],
     [f"DROP VIEW {CHAR_DB}.pb59_peek"], [], "REFUSED",
     [f"view {CHAR_DB}.pb59_peek: definer-context object as 'mysql.infoschema'@'localhost' is not a built-in of "
      "the supported build"], None,
     (WORLD, [f"SELECT COUNT(*) FROM {C}.pb59_custody_attempt", f"SELECT n FROM {CHAR_DB}.pb59_peek"],
      {1: "denied", 2: "ok"}, {})),
    ("builtin_account_unlocked",
     [f"ALTER USER {MYSQL_SYS} ACCOUNT UNLOCK"], [f"ALTER USER {MYSQL_SYS} ACCOUNT LOCK"], [], "REFUSED",
     [f"{MYSQL_SYS}: system account not locked"], None, None),
]

# CS01 §4 live least-privilege proof of the writer's exact baseline grants: (statement, expected outcome).
# "ok" and "denied" as for scenarios; "error N" for another server error.
LEAST_PRIVILEGE = [
    (ITEM.format(990001), "ok"),                                       # residual: arbitrary INSERT is allowed
    (LINK.format(990001), "ok"),
    (ITEM.format(990001), "error 1062"),                               # the duplicate-key backstop
    (f"UPDATE {CHAR_DB}.item_instance SET count = 2", "denied"),            # blind: only UPDATE could allow it
    (f"DELETE FROM {CHAR_DB}.item_instance", "denied"),
    (LINK.format(990001).replace("INSERT", "REPLACE", 1), "denied"),
    (ITEM.format(990001) + " ON DUPLICATE KEY UPDATE count = 5", "denied"),
    (f"SELECT COUNT(*) FROM {CHAR_DB}.item_instance", "denied"),
    (f"INSERT INTO {CHAR_DB}.item_instance (guid, itemEntry, owner_guid, enchantments) SELECT 990002, itemEntry, "
     f"owner_guid, enchantments FROM {CHAR_DB}.item_instance WHERE guid = 990001", "denied"),
    (MAIL.format(990001), "denied"),
    (f"INSERT INTO {CHAR_DB}.character_gifts (guid, item_guid, entry, flags) VALUES (900, 990001, 1, 0)", "denied"),
    (f"LOCK TABLES {CHAR_DB}.item_instance WRITE", "denied"),
    ("SET ROLE ALL", "ok"),                                            # no role to activate
    (f"UPDATE {CHAR_DB}.item_instance SET count = 2", "denied"),            # blind: only UPDATE could allow it
    ("CREATE ROLE pb59_escalate", "denied"),
    (f"GRANT INSERT ON {CHAR_DB}.item_instance TO {acct(WORLD)}", "denied"),
    (f"GRANT UPDATE ON {CHAR_DB}.item_instance TO {acct(WRITER)}", "denied"),
]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True, type=Path)
    p.add_argument("--approval", required=True)
    p.add_argument("--policy-ref", required=True, help="git ref holding the policy to judge with")
    p.add_argument("--allow-root-daemon", action="store_true")
    args = p.parse_args()
    if not args.approval.startswith("owner-approved:") or len(args.approval) <= len("owner-approved:"):
        die("--approval must be owner-approved:<reference>")
    if EXPECTED_VERSION not in subprocess.run([MYSQLD, "--no-defaults", "--version"], capture_output=True,
                                              text=True).stdout:
        die(f"mysqld is not {EXPECTED_VERSION}")
    if subprocess.run(["pgrep", "-x", "mysqld"], capture_output=True).returncode == 0:
        die("another mysqld is running on this host")
    user = subprocess.run(["id", "-un"], capture_output=True, text=True).stdout.strip()
    if user == "root" and not args.allow_root_daemon:
        die("mysqld would run as root; pass --allow-root-daemon")
    root = args.root.resolve()
    if root.exists():
        die(f"{root} exists")
    if len(str(root / "run/mysqld.sock").encode()) > 107:
        die("socket path too long")
    root.mkdir(mode=0o700)
    (root / "build").mkdir(mode=0o700)
    policy, policy_source = load_policy(args.policy_ref, root)
    binary = build(root / "build")
    server = Server(root, user)
    observer = Observer(server)
    passwords = {name: secrets.token_urlsafe(24) for name in ACCOUNTS}
    checks, results, messages, observations = [], [], [], {}

    def check(case, name, ok, detail=""):
        checks.append({"case": case, "check": name, "ok": bool(ok), "detail": str(detail)[:400]})

    def root_sql(statements, db="mysql"):
        for statement in statements:
            stdin = statement.startswith("DELIMITER")
            if server.sql("" if stdin else statement, db, stdin=statement if stdin else None) is None:
                die(f"root statement failed: {statement[:100]}")

    def as_account(name, statements):
        """Runs the statements in one session (one per line, --force). Returns ({line: errno}, {line: scalar}).
        Error messages are kept in `messages` for the report."""
        env = dict(os.environ, MYSQL_PWD=passwords[name])
        tagged = [f"SELECT CONCAT('L{i}=', ({s[len('SELECT '):]}))" if s.startswith("SELECT CONCAT") else s
                  for i, s in enumerate(statements, 1)]
        r = subprocess.run(["mysql", "--no-defaults", f"--socket={server.sock}", f"--user={name}", "--batch",
                            "--skip-column-names", "--skip-reconnect", "--force"],
                           input="\n".join(s + ";" for s in tagged) + "\n", capture_output=True, text=True,
                           env=env, timeout=60)
        errors = {}
        for line in r.stderr.splitlines():
            if line.startswith("ERROR ") and " at line " in line:
                errors[int(line.split(" at line ")[1].split(":")[0])] = int(line.split()[1])
                messages.append(f"{name}: {line[:200]}")
        scalars = {}
        for line in r.stdout.splitlines():
            if line.startswith("L") and "=" in line:
                n, value = line[1:].split("=", 1)
                scalars[int(n)] = value
        return errors, scalars

    def outcome(errors, line):
        if line not in errors:
            return "ok"
        return "denied" if errors[line] in (1142, 1143, 1044, 1227, 1370) else f"error {errors[line]}"

    def observed():
        att = observer.attest()
        att["bindings"] = json.loads(json.dumps(BINDINGS))
        return att

    def judge(att, extra_roles=()):
        att["bindings"]["role"] = list(extra_roles)
        return policy.evaluate(att)

    def reset_custody():
        root_sql(["DELETE FROM pb59_custody_grant_candidate", "DELETE FROM pb59_custody_grant_set",
                  "DELETE FROM pb59_custody_active_item", "DELETE FROM pb59_custody_active_owner",
                  "DELETE FROM pb59_custody_member", "DELETE FROM pb59_custody_attempt",
                  "UPDATE pb59_custody_store SET last_generation = 0"], C)

    def core_case(case, account):
        env = dict(os.environ, PB59_PASSWORD=passwords[account])
        r = subprocess.run([str(binary), str(server.sock), EXPECTED_VERSION, case, account], capture_output=True,
                           text=True, timeout=120, env=env)
        return [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]

    try:
        server.start()
        root_sql([f"CREATE DATABASE {C}", f"CREATE DATABASE {CHAR_DB}", "CREATE DATABASE acore_world"])
        for path in TEMPLATES:
            text = "\n".join(line for line in (SOURCE / path).read_text().splitlines() if not line.startswith("--"))
            if server.sql("", C, stdin=text) is None:
                die(path)
        for table in TABLES:
            if server.sql("", CHAR_DB, stdin=(SOURCE / f"data/sql/base/db_characters/{table}.sql").read_text()) is None:
                die(table)
        migration = subprocess.run(["git", "-C", str(SOURCE), "show", f"{STABLE_CORE}:{MIGRATION}"],
                                   capture_output=True, text=True, check=True).stdout
        if server.sql("", CHAR_DB, stdin=migration) is None:
            die("migration")
        root_sql([f"INSERT INTO {C}.pb59_custody_store (installation_id, realm_id, format_version, restore_epoch, "
                  "last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)"])
        for name in ACCOUNTS:  # over stdin, so no password appears on a command line
            if server.sql("", "mysql", stdin=f"CREATE USER {acct(name)} IDENTIFIED BY '{passwords[name]}';") is None:
                die(f"create user {name}")
        root_sql(baseline_grants())

        # Baseline: observation is read-only, deterministic, and the actual policy accepts the exact R1 grants.
        sums = observer.checksums()
        writer_grants = server.sql(f"SHOW GRANTS FOR {acct(WRITER)}", "mysql")
        base = observed()
        check("observer", "grant_tables_unchanged_by_observation", observer.checksums() == sums)
        check("observer", "observation_is_deterministic", observed() == base)
        verdict = judge(json.loads(json.dumps(base)))
        results.append({"scenario": "baseline_exact_r1_grants", "security": verdict["security"],
                        "readiness": verdict["readiness"]})
        check("baseline", "security_accepted", verdict["security"] == ("ACCEPTED", []), verdict["security"])
        check("baseline", "readiness_ready", verdict["readiness"] == ("READY", []), verdict["readiness"])
        check("baseline", "role_graph_empty", base["role_graph"] == {"edges": [], "default_roles": [],
                                                                   "mandatory_roles": "",
                                                                   "activate_all_roles_on_login": False},
              base["role_graph"])
        check("baseline", "system_accounts_locked", all(base["accounts"][a]["locked"] for a in SYSTEM))
        flow = core_case("writer_flow", WRITER)
        check("baseline", "core_writer_flow_passes", flow and all(c["ok"] for c in flow), flow)
        clear = core_case("operator_clearance", OPERATOR)
        check("baseline", "core_operator_clearance_passes", clear and all(c["ok"] for c in clear), clear)

        # The D1-A stall risk: with LOCK TABLES and SELECT, the writer can take a table-level write lock.
        errors, _ = as_account(WRITER, [f"LOCK TABLES {C}.pb59_custody_store WRITE", "UNLOCK TABLES"])
        check("baseline", "writer_can_take_table_write_lock (D1-A stall risk)", errors == {}, errors)

        # Metadata observer: the writer reads its startup context with no extra privilege, cannot read the grant
        # tables (so the attestation needs the separate dba observer), and observing changes none of its grants.
        errors, values = as_account(WRITER, ["SELECT CONCAT('v=', VERSION(), '|', @@server_uuid, '|', "
                                             "@@partial_revokes, '|', @@lower_case_table_names, '|', CURRENT_USER(), "
                                             "'|', CURRENT_ROLE())"])
        check("observer", "writer_reads_startup_context_without_extra_privilege",
              errors == {} and values.get(1, "").startswith(f"v={EXPECTED_VERSION}|") and
              values[1].endswith(f"|0|0|{WRITER}@localhost|NONE"), values)
        for table in GRANT_TABLES:
            errors, _ = as_account(WRITER, [f"SELECT COUNT(*) FROM mysql.{table}"])
            check("observer", f"writer_cannot_read_mysql.{table}", errors.get(1) == 1142, errors)
        # The writer's own information_schema view is not the inventory: it can't see the definer-context triggers.
        counts = "SELECT CONCAT('n=', (SELECT COUNT(*) FROM information_schema.{}))"
        for view in ("ROUTINES", "VIEWS", "TRIGGERS", "EVENTS"):
            _, values = as_account(WRITER, [counts.format(view)])
            dba = server.sql(f"SELECT COUNT(*) FROM information_schema.{view}", "mysql")
            observations[f"writer_vs_dba_{view.lower()}"] = f"{values.get(1, '?')[2:]} of {dba}"
        check("observer", "writer_cannot_see_the_definer_trigger_inventory",
              observations["writer_vs_dba_triggers"].split(" of ")[0] == "0" and
              observations["writer_vs_dba_triggers"] != "0 of 0", observations["writer_vs_dba_triggers"])
        errors, _ = as_account(WRITER, ["SHOW GRANTS"])
        check("observer", "writer_show_own_grants_needs_nothing", errors == {}, errors)

        # CS01 §4: what exactly INSERT on the two character tables does and does not let the writer do. Loss of the
        # grant lease (reconnect, foreign or killed connection) is W4's (#193 run_grant_txn_db_acceptance.py).
        case = "writer_character_least_privilege"
        errors, values = as_account(WRITER, [statement for statement, _ in LEAST_PRIVILEGE])
        for line, (statement, want) in enumerate(LEAST_PRIVILEGE, 1):
            got = outcome(errors, line)
            check(case, f"line {line}: {statement[:70]} -> {want}", got == want, got)
        rows = server.sql(f"SELECT CONCAT(COUNT(*), '|', COALESCE(MAX(count), 0)) FROM {CHAR_DB}.item_instance "
                          "WHERE guid IN (990001, 990002)", "mysql")
        check(case, "exactly_the_one_inserted_row_unchanged", rows == "1|1", rows)
        check(case, "no_role_created", server.sql("SELECT COUNT(*) FROM mysql.user WHERE User = 'pb59_escalate'",
                                                  "mysql") == "0")
        root_sql([f"DELETE FROM {CHAR_DB}.character_inventory WHERE item = 990001",
                  f"DELETE FROM {CHAR_DB}.item_instance WHERE guid = 990001"])
        check(case, "restored_to_baseline", observed() == base)

        reset_custody()
        root_sql([f"REVOKE LOCK TABLES ON {C}.* FROM {acct(WRITER)}"])
        verdict = judge(observed())
        results.append({"scenario": "writer_without_lock_tables", "security": verdict["security"],
                        "readiness": verdict["readiness"]})
        check("without_lock_tables", "security_still_accepted", verdict["security"] == ("ACCEPTED", []),
              verdict["security"])
        check("without_lock_tables", "readiness_not_ready", verdict["readiness"][0] == "NOT_READY",
              verdict["readiness"])
        flow = core_case("writer_flow", WRITER)
        sealed = [c for c in flow if c["check"] == "seal_grants"]
        check("without_lock_tables", "core_seal_denied_as_readiness_predicts", sealed and not sealed[0]["ok"], flow)
        root_sql([f"GRANT LOCK TABLES ON {C}.* TO {acct(WRITER)}"])
        reset_custody()
        check("without_lock_tables", "restored_to_baseline", observed() == base)

        for name, setup, teardown, roles, security, reasons, readiness, live in SCENARIOS:
            root_sql(setup)
            att = observed()
            verdict = judge(json.loads(json.dumps(att)), roles)
            row = {"scenario": name, "setup": setup, "security": verdict["security"],
                   "readiness": verdict["readiness"]}
            check(name, f"security_{security.lower()}", verdict["security"][0] == security, verdict["security"])
            for reason in reasons:
                check(name, f"reason: {reason}", reason in verdict["security"][1])
            if readiness:
                check(name, f"readiness_{readiness.lower()}", verdict["readiness"][0] == readiness,
                      verdict["readiness"])
            if live:
                account, statements, expect, scalars = live
                errors, values = as_account(account, statements)
                row["live"] = {"account": account, "statements": statements, "errors": errors, "values": values}
                for line, want in expect.items():
                    got = outcome(errors, line)
                    check(name, f"live {account} line {line}: {statements[line - 1][:60]} -> {want}", got == want,
                          got)
                for line, want in scalars.items():
                    check(name, f"live {account} line {line} value", values.get(line) == want, values.get(line))
            results.append(row)
            root_sql(teardown)
            check(name, "restored_to_baseline", observed() == base)
        check("observer", "writer_grants_unchanged_after_all_observations",
              server.sql(f"SHOW GRANTS FOR {acct(WRITER)}", "mysql") == writer_grants)
    finally:
        server.stop()
    failed = [c for c in checks if not c["ok"]]
    inputs = ["tests/pb59/roles_db/run_grant_policy_r6.py", "tests/pb59/roles_db/run_roles_db_acceptance.py",
              "tests/pb59/roles_db/roles_db_case.cpp", "tests/pb59/custody_db/mysql_marker_session.h"] + TEMPLATES
    blobs = {}
    for rel in inputs:
        data = (SOURCE / rel).read_bytes()
        blobs[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
    report = {"approval": args.approval, "release_acceptance": False,
              "scope": "test-only R6 on a disposable MySQL; actual policy on observed attestations; passwords not "
                       "recorded", "policy": policy_source, "sources": blobs, "baseline_grants": baseline_grants(),
              "baseline_attestation": base, "observations": observations, "account_errors": messages,
              "results": results, "checks": checks, "total_checks": len(checks),
              "failed_checks": len(failed)}
    (root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    shutil.rmtree(server.data)
    for r in results:
        print(f"{r['scenario']:52} {r['security'][0]:8} {r['readiness'][0]}")
    for c in failed:
        print(f"FAIL {c['case']}: {c['check']} {c['detail'][:300]}")
    print(f"{len(checks)} checks, {len(failed)} failed; report {root / 'report.json'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
