#!/usr/bin/env python3
"""PB59 custody grant-isolation policy checker (#80 7281538815, corrected per CS01 7282155414). It is pure: no SQL,
no grants and no database. It judges an operator's complete, typed attestation of one server against the minimum
separated roles. It never retrieves grants, and it never authorizes anything.

    evaluate(attestation) -> (ACCEPTED | REFUSED | UNKNOWN, [reasons])

UNKNOWN means the attestation is missing, incomplete, or outside the one supported profile, so a judgement would be
a guess. REFUSED means an observed fact breaks the policy. ACCEPTED requires every fact, every binding and every
required privilege. Refusals are checked first, so an incomplete attestation can't mask an observed violation.

Supported profile, which is attested, not detected:
- flavour "mysql" 8.0, `partial_revokes` OFF;
- `lower_case_table_names` 0 (names compared exactly) or 1 or 2 (names compared case-insensitively).

Under that profile, a schema-level grant's database name is a LIKE pattern: `%` and `_` are wildcards and `\\`
escapes. A pattern that matches the custody schema reaches it. A schema-level grant on the custody schema, by
pattern or exactly, is refused for every non-dba role; custody rights are table- or column-level only. Table and
column names in grants are literal. Global grants beyond USAGE (static or dynamic, e.g. SET_USER_ID, SYSTEM_USER)
are refused for services.

Stored objects: SQL SECURITY DEFINER routines and views, and every trigger and event, run with their definer's
rights. Any such object whose definer holds custody rights is a bridge for anyone who can invoke or fire it, so it is
refused. The inventory of stored objects must be attested, even if empty.

Roles: world (worldserver/GM/modules), updater, writer, resolver, readback, dba, and system (the locked built-in
accounts that define the sys-schema objects; attested locked, with no data-reaching global and no custody right).
Bindings name the exact accounts per role. The dba account must not be bound to any service role, which covers credential reuse.
"""
import re

ACCEPTED, REFUSED, UNKNOWN = "ACCEPTED", "REFUSED", "UNKNOWN"
CUSTODY_SCHEMA = "acore_pb59_custody"
TABLES = ("pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member", "pb59_custody_active_owner",
          "pb59_custody_active_item")
ACTIVE = ("pb59_custody_active_owner", "pb59_custody_active_item")
CLEARANCE_COLUMNS = ("cleared_at", "resolved_by", "resolution_code", "evidence_digest")
SERVICE_ROLES = ("world", "updater", "writer", "resolver", "readback")
ROLES = SERVICE_ROLES + ("dba", "system")
# Global privileges that reach table data or let a holder run code as someone else. A locked built-in "system"
# account (mysql.sys, mysql.session, mysql.infoschema) may hold other administrative globals; services may hold none.
DATA_GLOBALS = {"ALL PRIVILEGES", "SELECT", "INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "INDEX",
                "TRIGGER", "EXECUTE", "CREATE VIEW", "SHOW VIEW", "CREATE ROUTINE", "ALTER ROUTINE", "EVENT",
                "LOCK TABLES", "REFERENCES", "CREATE TEMPORARY TABLES", "FILE", "SUPER", "SET_USER_ID",
                "SYSTEM_USER", "PROXY"}
SINGLE = ("writer", "resolver", "dba")
# Already normalized by PB59ReadbackIdentity.h.
ACCOUNT = re.compile(r"'[A-Za-z0-9_-]{1,32}'@'[a-z0-9.:-]{1,255}'")
SYSTEM_ACCOUNT = re.compile(r"'mysql\.(sys|session|infoschema)'@'localhost'")
NAME = re.compile(r"[A-Za-z0-9_$%\\-]{1,64}")
OBJECT_TYPES = ("procedure", "function", "view", "trigger", "event")

REQUIRED = {
    "writer": {("SELECT", t, "") for t in TABLES} | {("INSERT", t, "") for t in TABLES} |
              {("UPDATE", "pb59_custody_store", "last_generation")},
    "resolver": {("SELECT", t, "") for t in TABLES} | {("DELETE", t, "") for t in ACTIVE} |
                {("UPDATE", "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS},
}
ALLOWED = {
    "writer": REQUIRED["writer"],
    "resolver": REQUIRED["resolver"],
}


def schema_pattern_matches(pattern, schema, case_insensitive):
    """MySQL database-name matching in grants: % any run, _ one character, \\ escapes the next character."""
    regex, i = "", 0
    while i < len(pattern):
        c = pattern[i]
        if c == "\\":
            if i + 1 == len(pattern):
                return None                      # dangling escape: ambiguous
            regex += re.escape(pattern[i + 1])
            i += 2
            continue
        regex += ".*" if c == "%" else "." if c == "_" else re.escape(c)
        i += 1
    return re.fullmatch(regex, schema, re.IGNORECASE if case_insensitive else 0) is not None


def _same_name(a, b, case_insensitive):
    return a.lower() == b.lower() if case_insensitive else a == b


def _profile(att):
    p = att.get("profile")
    if not isinstance(p, dict) or set(p) != {"flavor", "partial_revokes", "lower_case_table_names"}:
        return None
    if p["flavor"] != "mysql" or p["partial_revokes"] is not False:
        return None
    if type(p["lower_case_table_names"]) is not int or p["lower_case_table_names"] not in (0, 1, 2):
        return None
    return p["lower_case_table_names"] != 0


def evaluate(att):
    refused, unknown = [], []
    if not isinstance(att, dict):
        return UNKNOWN, ["no attestation"]
    ci = _profile(att)
    if ci is None:
        unknown.append("profile missing or unsupported (mysql, partial_revokes OFF, lower_case_table_names 0/1/2)")
        ci = True                                 # judge conservatively: case-insensitive reaches more
    bindings, facts = att.get("bindings"), att.get("accounts")
    grants, objects = att.get("grants"), att.get("stored_objects")
    if not isinstance(bindings, dict) or set(bindings) != set(ROLES) or \
            not all(isinstance(v, list) for v in bindings.values()):
        return UNKNOWN, unknown + ["role bindings missing or incomplete"]
    if not isinstance(facts, dict) or not isinstance(grants, list):
        return UNKNOWN, unknown + ["account facts or grant inventory missing"]

    role_of = {}
    for role, accounts in bindings.items():
        for account in accounts:
            pattern = SYSTEM_ACCOUNT if role == "system" else ACCOUNT
            if not isinstance(account, str) or not pattern.fullmatch(account):
                refused.append("binding account not normalized")
            elif account in role_of:
                refused.append(f"{account} bound to {role_of[account]} and {role}")   # incl. dba reuse
            else:
                role_of[account] = role
    for role in SINGLE:
        if len(bindings[role]) > 1:
            refused.append(f"more than one {role} account")
        elif not bindings[role]:
            unknown.append(f"no {role} account bound")
    for role in ("world", "updater"):
        if not bindings[role]:
            unknown.append(f"no {role} account bound")
    if set(facts) != set(role_of):
        unknown.append("account facts do not cover exactly the bound accounts")
    for account, f in facts.items():
        if not (isinstance(f, dict) and set(f) == {"any_role", "any_proxy", "locked"} and
                all(type(v) is bool for v in f.values())):
            unknown.append(f"{account}: role/proxy/lock facts incomplete")
        elif role_of.get(account) == "system" and not f["locked"]:
            refused.append(f"{account}: system account not locked")
        elif role_of.get(account) not in (None, "dba") and (f["any_role"] or f["any_proxy"]):
            refused.append(f"{account}: role or proxy present")

    have = {}
    seen = set()
    for g in grants:
        if not (isinstance(g, dict) and set(g) == {"account", "privilege", "schema", "table", "column", "grantable"}
                and all(type(g[k]) is str for k in ("account", "privilege", "schema", "table", "column"))
                and type(g["grantable"]) is bool and g["privilege"] and g["privilege"] == g["privilege"].upper()):
            unknown.append("malformed grant fact")
            continue
        key = tuple(g[k] for k in ("account", "privilege", "schema", "table", "column"))
        if key in seen:
            refused.append(f"{g['account']}: duplicate grant fact")
        seen.add(key)
        role = role_of.get(g["account"])
        if role is None:
            refused.append(f"{g['account']}: grant for an unbound account")
            continue
        if role == "dba":
            continue
        if g["grantable"]:
            refused.append(f"{g['account']}: GRANT OPTION")
        if not g["schema"]:
            if g["table"] or g["column"]:
                unknown.append("global fact with a table or column")
            elif g["privilege"] != "USAGE" and (role != "system" or g["privilege"] in DATA_GLOBALS):
                refused.append(f"{g['account']} ({role}): global {g['privilege']} reaches custody")
            continue
        if not NAME.fullmatch(g["schema"]):
            unknown.append(f"{g['account']}: unparseable schema name")
            continue
        if not g["table"]:
            matches = schema_pattern_matches(g["schema"], CUSTODY_SCHEMA, ci)
            if matches is None:
                unknown.append(f"{g['account']}: ambiguous schema pattern")
            elif matches:
                refused.append(f"{g['account']} ({role}): schema-level {g['privilege']} on "
                               f"{g['schema']} reaches custody")
            continue
        if not _same_name(g["schema"], CUSTODY_SCHEMA, ci):
            continue                              # table grants name a literal schema; elsewhere is not judged
        table = next((t for t in TABLES if _same_name(g["table"], t, ci)), None)
        entry = (g["privilege"], table, g["column"])
        if role not in ALLOWED or table is None or entry not in ALLOWED[role]:
            scope = ".".join(p for p in (g["schema"], g["table"], g["column"]) if p)
            refused.append(f"{g['account']} ({role}): {g['privilege']} on {scope} not allowed")
            continue
        have.setdefault(g["account"], set()).add(entry)

    custody_holders = {a for a, r in role_of.items() if r in ("writer", "resolver", "dba")}
    if not isinstance(objects, list):
        unknown.append("stored-object inventory not attested")
    else:
        for o in objects:
            if not (isinstance(o, dict) and set(o) == {"type", "schema", "name", "definer", "sql_security"} and
                    o["type"] in OBJECT_TYPES and o["sql_security"] in ("DEFINER", "INVOKER")):
                unknown.append("malformed stored-object fact")
                continue
            definer_context = o["type"] in ("trigger", "event") or o["sql_security"] == "DEFINER"
            if definer_context and (o["definer"] in custody_holders or o["definer"] not in role_of):
                # A definer that is unbound, or that holds custody rights, runs custody-capable code for its caller.
                refused.append(f"{o['type']} {o['schema']}.{o['name']}: definer-context object as "
                               f"{o['definer']} bridges custody rights")

    for role in ("writer", "resolver"):
        for account in bindings[role]:
            if not REQUIRED[role] <= have.get(account, set()):
                refused.append(f"{account} ({role}): required privileges missing for the provisioned profile")

    if refused:
        return REFUSED, refused + unknown
    if unknown:
        return UNKNOWN, unknown
    return ACCEPTED, []
