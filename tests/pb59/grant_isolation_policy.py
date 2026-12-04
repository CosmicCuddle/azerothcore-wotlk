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

Built-in exception (CS01 #68 7425977446 §1): only for that exact build, and only for exact facts. Each built-in
account must be locked, unproxied and hold no role. Its grants must be exactly the build's list. An extra grant, or
a GRANT OPTION, is REFUSED; a missing one is UNKNOWN, because a changed build is no longer the reviewed one. The
objects defined by a built-in account must be exactly the build's inventory (type, schema, name, definer, SQL
SECURITY). Its definer-context objects must also match the reviewed definition digests: an extra one, or a changed
definition, is REFUSED. Without a supported build, no built-in fact is judged: UNKNOWN. The exception is never
extended by account name or version alone.

Under that profile, a schema-level grant's database name is a LIKE pattern: `%` and `_` are wildcards and `\\`
escapes. A pattern that matches the custody schema reaches it. A schema-level grant on the custody schema, by
pattern or exactly, is refused for every non-dba role; custody rights are table- or column-level only. Table and
column names in grants are literal. Global grants beyond USAGE (static or dynamic, e.g. SET_USER_ID, SYSTEM_USER)
are refused for services.

Stored objects: SQL SECURITY DEFINER routines and views, and every trigger and event, run with their definer's
rights. Any such object whose definer holds custody rights is a bridge for anyone who can invoke or fire it, so it is
refused. The inventory of stored objects must be attested, even if empty.

Roles: world (worldserver/GM/modules), updater, writer, resolver, readback, dba, system (the locked built-in
accounts that define the sys-schema objects; attested locked, with no data-reaching global and no custody right),
and role (MySQL roles: locked accounts that exist only to be granted). Bindings name the exact accounts per role.
The dba account must not be bound to any service role, which covers credential reuse.

MySQL role graph (CS01 #80 7423123607 D2; disposable R7 showed an inactive role can be activated by its holder with
SET ROLE ALL). A GRANTED role is part of the holder's privileges whether or not it is active or default, so:
- the attestation must carry the whole role graph: every edge from mysql.role_edges (role, grantee, admin option),
  every default role from mysql.default_roles, and the global `mandatory_roles` and `activate_all_roles_on_login`;
- no service or system account may hold any role (transitively: roles granted to roles, and any account granted as a
  role). Each service account's effective rights are its own grants plus the grants of every role it can reach, and
  those are judged by the same rules, so a reason names the role that reaches custody;
- `mandatory_roles` must be empty (it grants roles to every account) and `activate_all_roles_on_login` OFF;
- an edge whose role is not a bound account has unknown rights: UNKNOWN unless a refusal already applies. An edge
  granted to an unbound account is refused, like a grant. A role account that can log in (not locked) is refused;
- the per-account `any_role` fact must agree with the graph, otherwise UNKNOWN.

Character tables (CS01 #68 7425977446 §4, isolated proposal; disposable W4 on Core #190). The attestation names the
bound character schema, a literal name distinct from the custody schema. The protected-grant writer may hold exactly
table-level `INSERT` on `item_instance` and `character_inventory` there, and needs both for readiness. It may hold
nothing else in that schema: no other table, privilege or column, and no schema-level grant that matches it. So no
UPDATE, DELETE or REPLACE, and no upsert. The operator (resolver) and readback accounts may hold no
character-schema privilege beyond SELECT (and schema-level LOCK TABLES); their reads are justified separately. The
world and updater accounts write character data by design and are not judged here. Residual trust boundary: INSERT
can still mint arbitrary rows outside the application, so these grants do not authenticate a grant. The dedicated
session, inaccessible credentials, the sealed ledger, the native write owner, admission and drain, and the
duplicate-key refusal remain mandatory.

Locking-read exception (CS01 D1 option A; disposable R1/R3/R8): on 8.0.46 a `SELECT ... FOR UPDATE` needs more than
SELECT, and the smallest addition found is `LOCK TABLES` on the custody schema. So exactly `LOCK TABLES`, at schema
level, on the literal custody schema name (`acore_pb59_custody` or `acore\\_pb59\\_custody`), without GRANT OPTION,
is allowed for the writer and the resolver only, and required for their readiness. Every other schema-level grant
that reaches custody stays refused.
"""
import hashlib
import re

ACCEPTED, REFUSED, UNKNOWN = "ACCEPTED", "REFUSED", "UNKNOWN"
READY, NOT_READY = "READY", "NOT_READY"
# Reviewed support profiles: (flavour, exact VERSION() string) -> that build's built-in system accounts, the
# data-reaching global privileges they hold out of the box, and their definer-context objects. Only the build of the
# disposable runs is listed. Anything else is UNKNOWN, never guessed.
# The built-ins were observed by the R6 observer on a fresh 8.0.46 instance (--initialize-insecure, #186 child, report
# r6b): every grant row of the three locked accounts, and the 150 objects mysql.sys defines (100 views, 26 procedures
# and 22 functions, all SQL SECURITY INVOKER, plus two DEFINER triggers on sys.sys_config). The trigger digests were
# observed the same way (definition_digest() below); `builtin_object_inventory` is object_inventory_digest() of the
# 150 objects. Only these exact facts are accepted for exactly those accounts.
_INFOSCHEMA, _SESSION, _SYS = "'mysql.infoschema'@'localhost'", "'mysql.session'@'localhost'", "'mysql.sys'@'localhost'"


def _globals(account, *privileges):
    return {(account, p, "", "", "") for p in privileges}


SUPPORTED_PROFILES = {
    ("mysql", "8.0.46-0ubuntu0.24.04.5"): {
        "system": frozenset({_INFOSCHEMA, _SESSION, _SYS}),
        "builtin_grants": frozenset(
            _globals(_INFOSCHEMA, "AUDIT_ABORT_EXEMPT", "FIREWALL_EXEMPT", "SELECT", "SYSTEM_USER") |
            _globals(_SESSION, "AUDIT_ABORT_EXEMPT", "AUTHENTICATION_POLICY_ADMIN", "BACKUP_ADMIN", "CLONE_ADMIN",
                     "CONNECTION_ADMIN", "FIREWALL_EXEMPT", "PERSIST_RO_VARIABLES_ADMIN", "SESSION_VARIABLES_ADMIN",
                     "SHUTDOWN", "SUPER", "SYSTEM_USER", "SYSTEM_VARIABLES_ADMIN") |
            {(_SESSION, "SELECT", "mysql", "user", ""), (_SESSION, "SELECT", "performance_schema", "", "")} |
            _globals(_SYS, "AUDIT_ABORT_EXEMPT", "FIREWALL_EXEMPT", "SYSTEM_USER", "USAGE") |
            {(_SYS, "TRIGGER", "sys", "", ""), (_SYS, "SELECT", "sys", "sys_config", "")}),
        "builtin_definer_objects": {
            ("trigger", "sys", "sys_config_insert_set_user", _SYS):
                "52e56cd63c3a46d90aa5c4a7e64aca5387659df1cd2e3af82d960abfbb738286",
            ("trigger", "sys", "sys_config_update_set_user", _SYS):
                "2471b60fdfac158b6ae69dde9505f0bd5aa9b8878a3205d41c63b7db7f330789",
        },
        "builtin_object_inventory": "fefddb30a1905430a70512a98383b13321f90ef93b3f3d4eef0d02129ee2824b",
    },
}
CHARACTER_TABLES = ("item_instance", "character_inventory")
CHARACTER_READS = ("SELECT", "LOCK TABLES")     # what resolver and readback may hold there; justified elsewhere
CUSTODY_SCHEMA = "acore_pb59_custody"
CUSTODY_SCHEMA_ESCAPED = "acore\\_pb59\\_custody"
TABLES = ("pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member", "pb59_custody_active_owner",
          "pb59_custody_active_item", "pb59_custody_grant_set", "pb59_custody_grant_candidate")
ACTIVE = ("pb59_custody_active_owner", "pb59_custody_active_item")
CLEARANCE_COLUMNS = ("cleared_at", "resolved_by", "resolution_code", "evidence_digest")
SERVICE_ROLES = ("world", "updater", "writer", "resolver", "readback")
ROLES = SERVICE_ROLES + ("dba", "system", "role")
LOCKING = ("writer", "resolver")
SCHEMA_LOCK = ("LOCK TABLES", "*", "")           # the D1-A exception, as a readiness entry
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
# CREATE ROLE defaults the host to '%'.
ROLE_ACCOUNT = re.compile(r"'[A-Za-z0-9_-]{1,32}'@'(%|[a-z0-9.:-]{1,255})'")
NAME = re.compile(r"[A-Za-z0-9_$%\\-]{1,64}")
OBJECT_NAME = re.compile(r"[A-Za-z0-9_$-]{1,64}")
OBJECT_TYPES = ("procedure", "function", "view", "trigger", "event")
DIGEST = re.compile(r"[0-9a-f]{64}")

# The store row is provisioned by the dba; the writer only advances last_generation (disposable R1).
REQUIRED = {
    "writer": {("SELECT", t, "") for t in TABLES} | {("INSERT", t, "") for t in TABLES[1:]} |
              {("UPDATE", "pb59_custody_store", "last_generation"), SCHEMA_LOCK} |
              {("INSERT", "character:" + t, "") for t in CHARACTER_TABLES},
    "resolver": {("SELECT", t, "") for t in TABLES} | {("DELETE", t, "") for t in ACTIVE} |
                {("UPDATE", "pb59_custody_attempt", c) for c in CLEARANCE_COLUMNS} | {SCHEMA_LOCK},
}
ALLOWED = {
    "writer": REQUIRED["writer"],
    "resolver": REQUIRED["resolver"],
}


def definition_digest(definition_fields):
    """sha256 of an object's definition, as the observer attests it: the fields joined by newlines. For a trigger
    they are ACTION_TIMING, EVENT_MANIPULATION, EVENT_OBJECT_SCHEMA, EVENT_OBJECT_TABLE, ACTION_ORIENTATION and
    ACTION_STATEMENT; for a routine ROUTINE_DEFINITION, a view VIEW_DEFINITION and an event EVENT_DEFINITION."""
    return hashlib.sha256("\n".join(definition_fields).encode()).hexdigest()


def object_inventory_digest(objects):
    """sha256 over the sorted "type schema name definer sql_security" lines of the given object facts."""
    lines = sorted(" ".join((o["type"], o["schema"], o["name"], o["definer"], o["sql_security"])) for o in objects)
    return hashlib.sha256("\n".join(lines).encode()).hexdigest()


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
    """(case_insensitive, the build's built-in facts) for an exactly supported profile, else None."""
    p = att.get("profile")
    if not isinstance(p, dict) or set(p) != {"flavor", "version", "partial_revokes", "lower_case_table_names"}:
        return None
    if type(p["flavor"]) is not str or type(p["version"]) is not str:
        return None
    build = SUPPORTED_PROFILES.get((p["flavor"], p["version"]))
    if build is None or p["partial_revokes"] is not False:
        return None
    if type(p["lower_case_table_names"]) is not int or p["lower_case_table_names"] not in (0, 1, 2):
        return None
    return p["lower_case_table_names"] != 0, build


def _valid_account(role, account):
    pattern = SYSTEM_ACCOUNT if role == "system" else ROLE_ACCOUNT if role == "role" else ACCOUNT
    return type(account) is str and pattern.fullmatch(account) is not None


def _any_account(value):
    return type(value) is str and any(p.fullmatch(value) for p in (ACCOUNT, SYSTEM_ACCOUNT, ROLE_ACCOUNT))


def _role_graph(graph, role_of, refused, unknown):
    """{grantee: {role, ...}} of the validated edges. Appends refusals and unknowns; never echoes raw values."""
    held = {}
    if not (isinstance(graph, dict) and
            set(graph) == {"edges", "default_roles", "mandatory_roles", "activate_all_roles_on_login"} and
            isinstance(graph["edges"], list) and isinstance(graph["default_roles"], list)):
        unknown.append("role graph not attested")
        return None
    if type(graph["mandatory_roles"]) is not str:
        unknown.append("mandatory_roles not attested")
    elif graph["mandatory_roles"] != "":
        refused.append("mandatory_roles is set: every account would hold those roles")
    if type(graph["activate_all_roles_on_login"]) is not bool:
        unknown.append("activate_all_roles_on_login not attested")
    elif graph["activate_all_roles_on_login"]:
        refused.append("activate_all_roles_on_login is ON")
    seen = set()
    for e in graph["edges"]:
        if not (isinstance(e, dict) and set(e) == {"role", "grantee", "admin"} and _any_account(e["role"]) and
                _any_account(e["grantee"]) and type(e["admin"]) is bool):
            unknown.append("malformed role edge")
            continue
        if (e["role"], e["grantee"]) in seen:
            refused.append(f"{e['grantee']}: duplicate role edge")
        seen.add((e["role"], e["grantee"]))
        grantee_role = role_of.get(e["grantee"])
        if grantee_role is None:
            refused.append(f"{e['grantee']}: role granted to an unbound account")
            continue
        if e["role"] not in role_of:
            unknown.append(f"{e['grantee']}: holds a role that is not a bound account (rights unknown)")
        if grantee_role != "dba":
            refused.append(f"{e['grantee']} ({grantee_role}): holds role {e['role']}" +
                           (" WITH ADMIN OPTION" if e["admin"] else ""))
        held.setdefault(e["grantee"], set()).add(e["role"])
    for d in graph["default_roles"]:
        if not (isinstance(d, dict) and set(d) == {"account", "role"} and _any_account(d["account"]) and
                _any_account(d["role"])):
            unknown.append("malformed default role")
        elif (d["role"], d["account"]) not in seen:
            unknown.append(f"{d['account']}: default role without a matching role edge")
    return held


def _closure(account, held):
    """Every role `account` can activate, directly or through roles granted to roles (cycles tolerated)."""
    reached, todo = set(), list(held.get(account, ()))
    while todo:
        role = todo.pop()
        if role not in reached:
            reached.add(role)
            todo.extend(held.get(role, ()))
    reached.discard(account)
    return reached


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
        ci, build = True, None                    # judge conservatively: case-insensitive reaches more
    else:
        ci, build = profile
    expected_system = build["system"] if build else None
    characters = att.get("character_schema")
    if type(characters) is not str or not OBJECT_NAME.fullmatch(characters):
        unknown.append("character schema not attested as a literal name")
        characters = None
    elif _same_name(characters, CUSTODY_SCHEMA, ci):
        refused.append("character schema is the custody schema")
        characters = None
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
        if role_of[account] in ("system", "role") and not f["locked"]:
            refused.append(f"{account}: {role_of[account]} account not locked")
        if role_of[account] in ("dba", "role"):
            if role_of[account] == "role" and f["any_proxy"]:
                refused.append(f"{account}: proxy present")
        elif f["any_role"] or f["any_proxy"]:
            refused.append(f"{account}: role or proxy present")
    held = _role_graph(att.get("role_graph"), role_of, refused, unknown)
    if held is not None:
        for account, f in facts.items():
            if account in state["locked"] and f["any_role"] != bool(held.get(account)):
                unknown.append(f"{account}: any_role fact contradicts the role graph")

    have, seen, by_account = state["have"], set(), {}
    for g in grants:
        if not (isinstance(g, dict) and set(g) == {"account", "privilege", "schema", "table", "column", "grantable"}
                and all(type(g[k]) is str for k in ("account", "privilege", "schema", "table", "column"))
                and type(g["grantable"]) is bool and g["privilege"] and g["privilege"] == g["privilege"].upper()):
            unknown.append("malformed grant fact")
            continue
        if g["account"] not in role_of:
            if _any_account(g["account"]):
                refused.append(f"{g['account']}: grant for an unbound account")
            else:
                refused.append("grant for an account that is not normalized")
            continue
        key = tuple(g[k] for k in ("account", "privilege", "schema", "table", "column"))
        if key in seen:
            refused.append(f"{g['account']}: duplicate grant fact")
        seen.add(key)
        by_account.setdefault(g["account"], []).append(g)

    def judge(account, role, g, via):
        """Judge one grant as a right of `account` (its own, or reached through role `via`)."""
        who = f"{account} ({role})" + (f" via role {via}" if via else "")
        if g["grantable"]:
            refused.append(f"{who}: GRANT OPTION")
        if role == "system" and not via:
            # A built-in holds exactly its build's grants (roles reaching it are refused by the graph).
            if build is None:
                unknown.append(f"{who}: built-in grant not judged without a supported build")
            elif tuple(g[k] for k in ("account", "privilege", "schema", "table", "column")) not in \
                    build["builtin_grants"]:
                refused.append(f"{who}: grant is not a built-in of the supported build")
            return
        if not g["schema"]:
            if g["table"] or g["column"]:
                unknown.append("global fact with a table or column")
            elif g["privilege"] != "USAGE":
                refused.append(f"{who}: global privilege reaches custody")
            return
        if not NAME.fullmatch(g["schema"]):
            unknown.append(f"{who}: unparseable schema name")
            return
        if not g["table"]:
            if characters and role in ("writer", "resolver", "readback"):
                reaches = schema_pattern_matches(g["schema"], characters, ci)
                if reaches is None:
                    unknown.append(f"{who}: ambiguous schema pattern")
                elif reaches and (role == "writer" or g["privilege"] not in CHARACTER_READS):
                    refused.append(f"{who}: schema-level grant on {g['schema']} reaches the character tables")
            matches = schema_pattern_matches(g["schema"], CUSTODY_SCHEMA, ci)
            if matches is None:
                unknown.append(f"{who}: ambiguous schema pattern")
            elif matches:
                literal = any(_same_name(g["schema"], n, ci) for n in (CUSTODY_SCHEMA, CUSTODY_SCHEMA_ESCAPED))
                if g["privilege"] == "LOCK TABLES" and role in LOCKING and literal and not g["grantable"]:
                    if not via:
                        have.setdefault(account, set()).add(SCHEMA_LOCK)
                    return                        # D1-A: the only schema-level custody right a service may hold
                refused.append(f"{who}: schema-level grant on {g['schema']} reaches custody")
            return
        if characters and _same_name(g["schema"], characters, ci):
            if role == "writer":
                table = next((t for t in CHARACTER_TABLES if _same_name(g["table"], t, ci)), None)
                if table is None or g["privilege"] != "INSERT" or g["column"]:
                    refused.append(f"{who}: character-schema privilege not allowed for the protected-grant writer")
                elif not via:
                    have.setdefault(account, set()).add(("INSERT", "character:" + table, ""))
            elif role in ("resolver", "readback") and g["privilege"] not in CHARACTER_READS:
                refused.append(f"{who}: character-schema write not allowed for this role")
            return
        if not _same_name(g["schema"], CUSTODY_SCHEMA, ci):
            return                                # table grants name a literal schema; elsewhere is not judged
        table = next((t for t in TABLES if _same_name(g["table"], t, ci)), None)
        entry = (g["privilege"], table, g["column"])
        if role not in ALLOWED or table is None or entry not in ALLOWED[role]:
            refused.append(f"{who}: custody privilege not allowed for this role")
            return
        if not via:
            have.setdefault(account, set()).add(entry)

    for account, role in role_of.items():
        if role in ("dba", "role"):
            continue                              # a role's rights are judged as rights of whoever can reach it
        for g in by_account.get(account, ()):
            judge(account, role, g, None)
        for via in sorted(_closure(account, held or {})):
            for g in by_account.get(via, ()):
                judge(account, role, g, via)

    if build is not None and bound["system"]:
        observed = {tuple(g[k] for k in ("account", "privilege", "schema", "table", "column"))
                    for account in bound["system"] for g in by_account.get(account, ())}
        if not build["builtin_grants"] <= observed:
            unknown.append("built-in grants differ from the supported build (missing)")

    # A role account as definer runs with the role's rights, which may reach custody; refuse it conservatively.
    custody_holders = {a for a, r in role_of.items() if r in ("writer", "resolver", "dba", "role")}
    system_objects = []
    if not isinstance(objects, list):
        unknown.append("stored-object inventory not attested")
    else:
        for o in objects:
            if not (isinstance(o, dict) and
                    set(o) == {"type", "schema", "name", "definer", "sql_security", "definition_sha256"} and
                    all(type(o[k]) is str for k in o) and o["type"] in OBJECT_TYPES and
                    o["sql_security"] in ("DEFINER", "INVOKER") and OBJECT_NAME.fullmatch(o["schema"]) and
                    OBJECT_NAME.fullmatch(o["name"]) and DIGEST.fullmatch(o["definition_sha256"]) and
                    _any_account(o["definer"])):
                unknown.append("malformed stored-object fact")
                continue
            if role_of.get(o["definer"]) == "system":
                system_objects.append(o)
            definer_context = o["type"] in ("trigger", "event") or o["sql_security"] == "DEFINER"
            if definer_context and (o["definer"] in custody_holders or o["definer"] not in role_of):
                # A definer that is unbound, or that holds custody rights, runs custody-capable code for its caller.
                refused.append(f"{o['type']} {o['schema']}.{o['name']}: definer-context object as "
                               f"{o['definer']} bridges custody rights")
            elif definer_context and role_of[o["definer"]] == "system":
                # Built-in system accounts may hold data-reaching globals, so only the build's own objects run as them.
                key = (o["type"], o["schema"], o["name"], o["definer"])
                if build is None:
                    unknown.append(f"{o['type']} {o['schema']}.{o['name']}: system definer not judged without a "
                                   "supported build")
                elif key not in build["builtin_definer_objects"]:
                    refused.append(f"{o['type']} {o['schema']}.{o['name']}: definer-context object as "
                                   f"{o['definer']} is not a built-in of the supported build")
                elif o["definition_sha256"] != build["builtin_definer_objects"][key]:
                    refused.append(f"{o['type']} {o['schema']}.{o['name']}: built-in definition differs from the "
                                   "supported build")
        if build is not None and object_inventory_digest(system_objects) != build["builtin_object_inventory"]:
            unknown.append("objects defined by built-in accounts differ from the supported build's inventory")

    refused, unknown = list(dict.fromkeys(refused)), list(dict.fromkeys(unknown))   # one reason per fact kind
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
