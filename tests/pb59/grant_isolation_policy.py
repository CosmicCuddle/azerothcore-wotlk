#!/usr/bin/env python3
"""PB59 custody grant-isolation policy checker (#80 7281538815, corrected per CS01 7282155414). It is pure: no SQL,
no grants and no database. It judges an operator's complete, typed attestation of one server against the minimum
separated roles. It never retrieves grants, and it never authorizes anything.

Two separate verdicts (CS01 #80 7308591977):

    evaluate_security(attestation) -> (ACCEPTED | REFUSED | UNKNOWN, [reasons])     custody isolation only
    evaluate(attestation) -> {"security": ..., "readiness": (READY | NOT_READY | UNKNOWN, [reasons])}

Security: UNKNOWN means the attestation is missing, malformed, incomplete, or outside an exactly supported profile,
so a judgement would be a guess. REFUSED means an observed fact breaks isolation. ACCEPTED requires every fact and
every binding. Refusals are checked first, so an incomplete attestation can't mask an observed violation.
Readiness: whether the bound accounts can operate (one readback account bound, every required writer and resolver
privilege present, writer not locked). A locked resolver is allowed: operator clearance may be disabled while
inactive. READY implies ACCEPTED. The readback account's own U6 evidence is judged separately by EvaluatePrivileges.
Malformed input of any shape gives UNKNOWN or REFUSED, never an exception, and reasons never echo unvalidated values.

Supported profiles, which are attested, not detected (SUPPORTED_PROFILES):
- exactly flavour "mysql" with VERSION() "8.0.46-0ubuntu0.24.04.5" (the build of the 30 Nov disposable run);
  a missing or any other version is UNKNOWN;
- `partial_revokes` OFF;
- `lower_case_table_names` 0 (names compared exactly) or 1 or 2 (names compared case-insensitively);
- the built-in system accounts bound are exactly that build's (mysql.infoschema, mysql.session, mysql.sys).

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
Bindings name the exact accounts per role. The dba account must not be bound to any service role, which covers
credential reuse.
"""
import re

ACCEPTED, REFUSED, UNKNOWN = "ACCEPTED", "REFUSED", "UNKNOWN"
READY, NOT_READY = "READY", "NOT_READY"
# Reviewed support profiles: (flavour, exact VERSION() string) -> the exact built-in definer accounts on that build.
# Only the build exercised in the 30 Nov disposable run is listed. Anything else is UNKNOWN, never guessed.
SUPPORTED_PROFILES = {
    ("mysql", "8.0.46-0ubuntu0.24.04.5"): frozenset({"'mysql.infoschema'@'localhost'", "'mysql.session'@'localhost'",
                                                    "'mysql.sys'@'localhost'"}),
}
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
OBJECT_NAME = re.compile(r"[A-Za-z0-9_$-]{1,64}")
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
    """(case_insensitive, expected system accounts) for an exactly supported profile, else None."""
    p = att.get("profile")
    if not isinstance(p, dict) or set(p) != {"flavor", "version", "partial_revokes", "lower_case_table_names"}:
        return None
    if type(p["flavor"]) is not str or type(p["version"]) is not str:
        return None
    system = SUPPORTED_PROFILES.get((p["flavor"], p["version"]))
    if system is None or p["partial_revokes"] is not False:
        return None
    if type(p["lower_case_table_names"]) is not int or p["lower_case_table_names"] not in (0, 1, 2):
        return None
    return p["lower_case_table_names"] != 0, system


def _valid_account(role, account):
    return type(account) is str and (SYSTEM_ACCOUNT if role == "system" else ACCOUNT).fullmatch(account) is not None


def _analyse(att):
    """Security verdict plus the parsed state readiness needs. Reasons never echo an unvalidated input value."""
    refused, unknown = [], []
    state = {"bound": None, "locked": {}, "have": {}}
    if not isinstance(att, dict):
        return (UNKNOWN, ["no attestation"]), state
    profile = _profile(att)
    if profile is None:
        unknown.append("profile missing or not an exactly supported product/version "
                       "(mysql 8.0.46-0ubuntu0.24.04.5, partial_revokes OFF, lower_case_table_names 0/1/2)")
        ci, expected_system = True, None          # judge conservatively: case-insensitive reaches more
    else:
        ci, expected_system = profile
    bindings, facts = att.get("bindings"), att.get("accounts")
    grants, objects = att.get("grants"), att.get("stored_objects")
    if not isinstance(bindings, dict) or set(bindings) != set(ROLES) or \
            not all(isinstance(v, list) for v in bindings.values()):
        return (UNKNOWN, unknown + ["role bindings missing or incomplete"]), state
    if not isinstance(facts, dict) or not isinstance(grants, list):
        return (UNKNOWN, unknown + ["account facts or grant inventory missing"]), state

    # Only validated accounts are used from here on, as keys or otherwise.
    role_of, bound = {}, {role: [] for role in ROLES}
    for role in ROLES:
        for account in bindings[role]:
            if not _valid_account(role, account):
                refused.append(f"{role} binding entry is not a normalized account")
            elif account in role_of:
                refused.append(f"{account} bound to {role_of[account]} and {role}")   # incl. dba reuse
            else:
                role_of[account] = role
                bound[role].append(account)
    state["bound"] = bound
    for role in SINGLE:
        if len(bindings[role]) > 1:
            refused.append(f"more than one {role} account")
        elif not bindings[role]:
            unknown.append(f"no {role} account bound")
    for role in ("world", "updater"):
        if not bindings[role]:
            unknown.append(f"no {role} account bound")
    if expected_system is not None and set(bound["system"]) != expected_system:
        unknown.append("system account inventory differs from the supported build's built-in accounts")
    if set(facts) != set(role_of):
        unknown.append("account facts do not cover exactly the bound accounts")
    for account, f in facts.items():
        if account not in role_of:
            continue
        if not (isinstance(f, dict) and set(f) == {"any_role", "any_proxy", "locked"} and
                all(type(v) is bool for v in f.values())):
            unknown.append(f"{account}: role/proxy/lock facts incomplete")
            continue
        state["locked"][account] = f["locked"]
        if role_of[account] == "system" and not f["locked"]:
            refused.append(f"{account}: system account not locked")
        elif role_of[account] != "dba" and (f["any_role"] or f["any_proxy"]):
            refused.append(f"{account}: role or proxy present")

    have, seen = state["have"], set()
    for g in grants:
        if not (isinstance(g, dict) and set(g) == {"account", "privilege", "schema", "table", "column", "grantable"}
                and all(type(g[k]) is str for k in ("account", "privilege", "schema", "table", "column"))
                and type(g["grantable"]) is bool and g["privilege"] and g["privilege"] == g["privilege"].upper()):
            unknown.append("malformed grant fact")
            continue
        role = role_of.get(g["account"])
        if role is None:
            if ACCOUNT.fullmatch(g["account"]) or SYSTEM_ACCOUNT.fullmatch(g["account"]):
                refused.append(f"{g['account']}: grant for an unbound account")
            else:
                refused.append("grant for an account that is not normalized")
            continue
        key = tuple(g[k] for k in ("account", "privilege", "schema", "table", "column"))
        if key in seen:
            refused.append(f"{g['account']}: duplicate grant fact")
        seen.add(key)
        if role == "dba":
            continue
        if g["grantable"]:
            refused.append(f"{g['account']}: GRANT OPTION")
        if not g["schema"]:
            if g["table"] or g["column"]:
                unknown.append("global fact with a table or column")
            elif g["privilege"] != "USAGE" and (role != "system" or g["privilege"] in DATA_GLOBALS):
                refused.append(f"{g['account']} ({role}): global privilege reaches custody")
            continue
        if not NAME.fullmatch(g["schema"]):
            unknown.append(f"{g['account']}: unparseable schema name")
            continue
        if not g["table"]:
            matches = schema_pattern_matches(g["schema"], CUSTODY_SCHEMA, ci)
            if matches is None:
                unknown.append(f"{g['account']}: ambiguous schema pattern")
            elif matches:
                refused.append(f"{g['account']} ({role}): schema-level grant on {g['schema']} reaches custody")
            continue
        if not _same_name(g["schema"], CUSTODY_SCHEMA, ci):
            continue                              # table grants name a literal schema; elsewhere is not judged
        table = next((t for t in TABLES if _same_name(g["table"], t, ci)), None)
        entry = (g["privilege"], table, g["column"])
        if role not in ALLOWED or table is None or entry not in ALLOWED[role]:
            refused.append(f"{g['account']} ({role}): custody privilege not allowed for this role")
            continue
        have.setdefault(g["account"], set()).add(entry)

    custody_holders = {a for a, r in role_of.items() if r in ("writer", "resolver", "dba")}
    if not isinstance(objects, list):
        unknown.append("stored-object inventory not attested")
    else:
        for o in objects:
            if not (isinstance(o, dict) and set(o) == {"type", "schema", "name", "definer", "sql_security"} and
                    all(type(o[k]) is str for k in o) and o["type"] in OBJECT_TYPES and
                    o["sql_security"] in ("DEFINER", "INVOKER") and OBJECT_NAME.fullmatch(o["schema"]) and
                    OBJECT_NAME.fullmatch(o["name"]) and
                    (ACCOUNT.fullmatch(o["definer"]) or SYSTEM_ACCOUNT.fullmatch(o["definer"]))):
                unknown.append("malformed stored-object fact")
                continue
            definer_context = o["type"] in ("trigger", "event") or o["sql_security"] == "DEFINER"
            if definer_context and (o["definer"] in custody_holders or o["definer"] not in role_of):
                # A definer that is unbound, or that holds custody rights, runs custody-capable code for its caller.
                refused.append(f"{o['type']} {o['schema']}.{o['name']}: definer-context object as "
                               f"{o['definer']} bridges custody rights")

    if refused:
        return (REFUSED, refused + unknown), state
    if unknown:
        return (UNKNOWN, unknown), state
    return (ACCEPTED, []), state


def _readiness(security, state):
    """READY only if isolation is ACCEPTED and the bound accounts can do their jobs. A locked resolver is fine
    (operator clearance may be intentionally disabled while inactive); a locked writer is not ready."""
    if security[0] == UNKNOWN:
        return UNKNOWN, ["custody isolation unknown"]
    if security[0] == REFUSED:
        return NOT_READY, ["custody isolation refused"]
    bound, locked, have, reasons = state["bound"], state["locked"], state["have"], []
    if len(bound["readback"]) != 1:
        reasons.append("exactly one readback account must be bound (its U6 evidence is accepted separately)")
    for role in ("writer", "resolver"):
        for account in bound[role]:
            if not REQUIRED[role] <= have.get(account, set()):
                reasons.append(f"{account} ({role}): required privileges missing for the provisioned profile")
    for account in bound["writer"]:
        if locked.get(account, True):
            reasons.append(f"{account} (writer): account locked")
    return (NOT_READY, reasons) if reasons else (READY, [])


def evaluate_security(att):
    """(ACCEPTED | REFUSED | UNKNOWN, reasons): custody isolation only. Never raises."""
    try:
        return _analyse(att)[0]
    except Exception:  # noqa: BLE001 - malformed input must never become a crash or a verdict
        return UNKNOWN, ["internal error on malformed attestation"]


def evaluate(att):
    """{"security": (ACCEPTED | REFUSED | UNKNOWN, reasons), "readiness": (READY | NOT_READY | UNKNOWN, reasons)}.

    Security answers "can ordinary paths reach custody?"; readiness answers "can the bound accounts operate?".
    READY implies ACCEPTED. The readback account's own least privilege is judged by EvaluatePrivileges (U6), not
    here. Never raises."""
    try:
        security, state = _analyse(att)
        return {"security": security, "readiness": _readiness(security, state)}
    except Exception:  # noqa: BLE001
        failed = (UNKNOWN, ["internal error on malformed attestation"])
        return {"security": failed, "readiness": failed}
