"""TEST-ONLY: effective-privilege walker for PB59 protected-operation logins (matrix group A).

Two parties, never mixed:
- the root oracle reads the grant tables, the role graph and SHOW GRANTS. It only reads: every statement it runs
  must start with SELECT or SHOW, and the walker issues no GRANT, REVOKE, CREATE/ALTER/DROP USER or role change;
- the restricted worker is a separate login with its own credentials. Probes run on that login only. They are chosen
  to be checked by the server's privilege system and to leave no lasting effect when allowed (WHERE FALSE DML,
  DDL against names that already exist or are absent, GRANT to an account that does not exist).

The walker computes, for one declared account, the effective privileges in three role states: at login (default
roles, or every granted role when activate_all_roles_on_login is ON), after SET ROLE ALL (the most a worker can
reach on its own, mandatory roles included) and after SET ROLE NONE. It expands roles recursively and stops on
cycles. A verdict is ACCEPT only when the identity is exact, nothing is unknown, the role graph is acyclic, every
reachable role is a locked account, every reachable privilege is on the declared allow-list, the server's own
SHOW GRANTS ... USING agrees with the walk, and the worker's probes agree with the walk in every state.
Anything the walker does not understand is an unknown observation, and an unknown observation refuses.
"""
import json
import re

from disposable_mysql import error_code

# ---- vocabulary ------------------------------------------------------------------------------------------------
# mysql.user / mysql.db privilege columns -> privilege names. A Y in any other *_priv column is unknown.
USER_COLUMNS = {
    "Select_priv": "SELECT", "Insert_priv": "INSERT", "Update_priv": "UPDATE", "Delete_priv": "DELETE",
    "Create_priv": "CREATE", "Drop_priv": "DROP", "Reload_priv": "RELOAD", "Shutdown_priv": "SHUTDOWN",
    "Process_priv": "PROCESS", "File_priv": "FILE", "Grant_priv": "GRANT OPTION", "References_priv": "REFERENCES",
    "Index_priv": "INDEX", "Alter_priv": "ALTER", "Show_db_priv": "SHOW DATABASES", "Super_priv": "SUPER",
    "Create_tmp_table_priv": "CREATE TEMPORARY TABLES", "Lock_tables_priv": "LOCK TABLES",
    "Execute_priv": "EXECUTE", "Repl_slave_priv": "REPLICATION SLAVE", "Repl_client_priv": "REPLICATION CLIENT",
    "Create_view_priv": "CREATE VIEW", "Show_view_priv": "SHOW VIEW", "Create_routine_priv": "CREATE ROUTINE",
    "Alter_routine_priv": "ALTER ROUTINE", "Create_user_priv": "CREATE USER", "Event_priv": "EVENT",
    "Trigger_priv": "TRIGGER", "Create_tablespace_priv": "CREATE TABLESPACE", "Create_role_priv": "CREATE ROLE",
    "Drop_role_priv": "DROP ROLE",
}
DB_COLUMNS = {k: v for k, v in USER_COLUMNS.items() if k in {
    "Select_priv", "Insert_priv", "Update_priv", "Delete_priv", "Create_priv", "Drop_priv", "Grant_priv",
    "References_priv", "Index_priv", "Alter_priv", "Create_tmp_table_priv", "Lock_tables_priv", "Execute_priv",
    "Create_view_priv", "Show_view_priv", "Create_routine_priv", "Alter_routine_priv", "Event_priv", "Trigger_priv"}}
TABLE_SET = {"Select": "SELECT", "Insert": "INSERT", "Update": "UPDATE", "Delete": "DELETE", "Create": "CREATE",
             "Drop": "DROP", "Grant": "GRANT OPTION", "References": "REFERENCES", "Index": "INDEX", "Alter": "ALTER",
             "Create View": "CREATE VIEW", "Show view": "SHOW VIEW", "Trigger": "TRIGGER"}
COLUMN_SET = {"Select": "SELECT", "Insert": "INSERT", "Update": "UPDATE", "References": "REFERENCES"}
PROC_SET = {"Execute": "EXECUTE", "Alter Routine": "ALTER ROUTINE", "Grant": "GRANT OPTION"}
# Dynamic privileges registered by a stock 8.0.46 server. A granted name outside this list is unknown.
DYNAMIC = {
    "APPLICATION_PASSWORD_ADMIN", "AUDIT_ABORT_EXEMPT", "AUDIT_ADMIN", "AUTHENTICATION_POLICY_ADMIN", "BACKUP_ADMIN",
    "BINLOG_ADMIN", "BINLOG_ENCRYPTION_ADMIN", "CLONE_ADMIN", "CONNECTION_ADMIN", "ENCRYPTION_KEY_ADMIN",
    "FIREWALL_EXEMPT", "FLUSH_OPTIMIZER_COSTS", "FLUSH_STATUS", "FLUSH_TABLES", "FLUSH_USER_RESOURCES",
    "GROUP_REPLICATION_ADMIN", "GROUP_REPLICATION_STREAM", "INNODB_REDO_LOG_ARCHIVE", "INNODB_REDO_LOG_ENABLE",
    "PASSWORDLESS_USER_ADMIN", "PERSIST_RO_VARIABLES_ADMIN", "REPLICATION_APPLIER", "REPLICATION_SLAVE_ADMIN",
    "RESOURCE_GROUP_ADMIN", "RESOURCE_GROUP_USER", "ROLE_ADMIN", "SENSITIVE_VARIABLES_OBSERVER",
    "SERVICE_CONNECTION_ADMIN", "SESSION_VARIABLES_ADMIN", "SET_USER_ID", "SHOW_ROUTINE", "SYSTEM_USER",
    "SYSTEM_VARIABLES_ADMIN", "TABLE_ENCRYPTION_ADMIN", "TELEMETRY_LOG_ADMIN", "XA_RECOVER_ADMIN",
}
KNOWN_USER_ATTRIBUTES = {"metadata"}
DENIED_CODES = {1044, 1045, 1142, 1143, 1227, 1370, 3530}


def vocabulary():
    return {"user": dict(USER_COLUMNS), "db": dict(DB_COLUMNS), "table": dict(TABLE_SET), "column": dict(COLUMN_SET),
            "proc": dict(PROC_SET), "dynamic": set(DYNAMIC)}


def q(name):
    return "`" + name.replace("`", "``") + "`"


def acct(user, host):
    return f"{q(user)}@{q(host)}"


def sqlstr(text):
    return "'" + text.replace("\\", "\\\\").replace("'", "''") + "'"


class Oracle:
    """Read-only root view. Every statement must be a SELECT or a SHOW."""

    def __init__(self, server):
        self.server, self.statements = server, []

    def rows(self, statement):
        head = statement.lstrip().split(None, 1)[0].upper()
        if head not in ("SELECT", "SHOW"):
            raise ValueError(f"oracle is read-only: {statement[:60]}")
        self.statements.append(statement)
        out = self.server.sql(statement)
        if out is None:
            raise RuntimeError(f"oracle statement failed: {statement[:160]}")
        return [line.split("\t") for line in out.split("\n")] if out else []

    def value(self, statement):
        rows = self.rows(statement)
        return rows[0][0] if rows else None


# ---- grant-table walk ------------------------------------------------------------------------------------------
def _like(pattern, text):
    """MySQL host/db pattern match: % and _ wildcards, backslash escapes."""
    out, i = "", 0
    while i < len(pattern):
        c = pattern[i]
        if c == "\\" and i + 1 < len(pattern):
            out += re.escape(pattern[i + 1])
            i += 2
            continue
        out += ".*" if c == "%" else "." if c == "_" else re.escape(c)
        i += 1
    return re.fullmatch(out, text, re.S) is not None


def _has_wildcard(name):
    i = 0
    while i < len(name):
        if name[i] == "\\":
            i += 2
            continue
        if name[i] in "%_":
            return True
        i += 1
    return False


def _unescape(name):
    return re.sub(r"\\(.)", r"\1", name)


def _host_rank(host):
    # Socket logins match on 'localhost'. Literal hosts sort before patterns, longer literal prefixes first.
    if not _has_wildcard(host):
        return (0, 0)
    cut = min([host.find(c) for c in "%_" if c in host])
    return (1, -cut)


def identity(oracle, user, host, login_host="localhost"):
    """Which account the server picks for a socket login by user; and every account that could compete."""
    rows = oracle.rows("SELECT User, Host FROM mysql.user WHERE User IN (" + sqlstr(user) + ", '')")
    candidates = [(u, h) for u, h in rows if _like(h, login_host)]
    # MySQL sorts by host specificity first, then non-anonymous user before anonymous.
    candidates.sort(key=lambda uh: (_host_rank(uh[1]), uh[0] == ""))
    chosen = candidates[0] if candidates else None
    return {"declared": [user, host], "candidates": candidates, "predicted": list(chosen) if chosen else None,
            "exact": chosen == (user, host)}


def _principal_grants(oracle, voc, user, host, unknown):
    """Grants held directly by one principal. Each grant is a tuple (level, object..., privilege)."""
    grants = set()
    where = f"User = {sqlstr(user)} AND Host = {sqlstr(host)}"
    cols = [r[0] for r in oracle.rows("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = "
                                      "'mysql' AND TABLE_NAME = 'user' AND COLUMN_NAME LIKE '%\\_priv' "
                                      "ORDER BY ORDINAL_POSITION")]
    row = oracle.rows(f"SELECT {', '.join(q(c) for c in cols)} FROM mysql.user WHERE {where}")
    if row:
        for col, val in zip(cols, row[0]):
            if val == "Y":
                if col in voc["user"]:
                    grants.add(("global", voc["user"][col]))
                else:
                    unknown.append(f"{user}@{host}: global column {col}=Y")
    for priv, grantable in oracle.rows(f"SELECT PRIV, WITH_GRANT_OPTION FROM mysql.global_grants WHERE {where}"):
        if priv not in voc["dynamic"]:
            unknown.append(f"{user}@{host}: dynamic privilege {priv}")
        grants.add(("global", priv))
        if grantable == "Y":
            grants.add(("global_dynamic_grant", priv))
    dcols = [r[0] for r in oracle.rows("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = "
                                       "'mysql' AND TABLE_NAME = 'db' AND COLUMN_NAME LIKE '%\\_priv' "
                                       "ORDER BY ORDINAL_POSITION")]
    for row in oracle.rows(f"SELECT Db, {', '.join(q(c) for c in dcols)} FROM mysql.db WHERE {where}"):
        db = row[0]
        if _has_wildcard(db):
            unknown.append(f"{user}@{host}: schema grant on wildcard pattern {db!r}")
        for col, val in zip(dcols, row[1:]):
            if val == "Y":
                if col in voc["db"]:
                    grants.add(("schema", _schema_name(db), voc["db"][col]))
                else:
                    unknown.append(f"{user}@{host}: schema column {col}=Y on {db}")
    for db, table, tpriv in oracle.rows(f"SELECT Db, Table_name, Table_priv FROM mysql.tables_priv WHERE {where}"):
        for p in filter(None, tpriv.split(",")):
            if p in voc["table"]:
                grants.add(("table", db, table, voc["table"][p]))
            else:
                unknown.append(f"{user}@{host}: table privilege {p!r} on {db}.{table}")
    for db, table, col, cpriv in oracle.rows(f"SELECT Db, Table_name, Column_name, Column_priv FROM "
                                             f"mysql.columns_priv WHERE {where}"):
        for p in filter(None, cpriv.split(",")):
            if p in voc["column"]:
                grants.add(("column", db, table, col, voc["column"][p]))
            else:
                unknown.append(f"{user}@{host}: column privilege {p!r} on {db}.{table}.{col}")
    for db, name, rtype, ppriv in oracle.rows(f"SELECT Db, Routine_name, Routine_type, Proc_priv FROM "
                                              f"mysql.procs_priv WHERE {where}"):
        if rtype not in ("PROCEDURE", "FUNCTION"):
            unknown.append(f"{user}@{host}: routine type {rtype!r}")
        for p in filter(None, ppriv.split(",")):
            if p in voc["proc"]:
                grants.add(("routine", db, rtype, name, voc["proc"][p]))
            else:
                unknown.append(f"{user}@{host}: routine privilege {p!r} on {db}.{name}")
    for puser, phost, grantable in oracle.rows(f"SELECT Proxied_user, Proxied_host, With_grant FROM "
                                               f"mysql.proxies_priv WHERE {where}"):
        grants.add(("proxy", puser, phost))
        if grantable == "1":
            grants.add(("proxy_grant", puser, phost))
    return grants


def _mandatory(oracle):
    raw = oracle.value("SELECT @@GLOBAL.mandatory_roles") or ""
    roles = []
    for item in filter(None, (x.strip() for x in raw.split(","))):
        m = re.fullmatch(r"`?([^`@]*)`?(?:@`?([^`]*)`?)?", item)
        if not m:
            roles.append(("?unparsed", item))
        else:
            roles.append((m.group(1), m.group(2) or "%"))
    return roles


def walk(oracle, user, host, voc=None):
    voc = voc or vocabulary()
    unknown, notes = [], []
    ident = identity(oracle, user, host)
    exists = oracle.rows(f"SELECT account_locked, password_expired, plugin, COALESCE(User_attributes, '') FROM "
                         f"mysql.user WHERE User = {sqlstr(user)} AND Host = {sqlstr(host)}")
    if not exists:
        return {"account": [user, host], "identity": ident, "unknown": ["declared account does not exist"],
                "states": {}, "roles": {}, "cycles": [], "unlocked_roles": [], "notes": notes}
    locked, expired, plugin, attrs = exists[0]
    if attrs:
        try:
            for key in json.loads(attrs):
                if key not in KNOWN_USER_ATTRIBUTES:
                    unknown.append(f"{user}@{host}: account attribute {key!r} (e.g. partial-revoke restrictions)")
        except ValueError:
            unknown.append(f"{user}@{host}: unparsed User_attributes")
    edges = {}
    for fh, fu, th, tu, admin in oracle.rows("SELECT FROM_HOST, FROM_USER, TO_HOST, TO_USER, WITH_ADMIN_OPTION "
                                             "FROM mysql.role_edges"):
        edges.setdefault((tu, th), []).append(((fu, fh), admin == "Y"))
    direct = edges.get((user, host), [])
    mandatory = _mandatory(oracle)
    for m in mandatory:
        if m[0] == "?unparsed":
            unknown.append(f"mandatory_roles entry {m[1]!r}")
    granted = sorted({r for r, _ in direct} | {m for m in mandatory if m[0] != "?unparsed"})
    defaults = sorted((u, h) for u, h in oracle.rows(
        f"SELECT DEFAULT_ROLE_USER, DEFAULT_ROLE_HOST FROM mysql.default_roles WHERE User = {sqlstr(user)} "
        f"AND Host = {sqlstr(host)}"))
    activate_all = oracle.value("SELECT @@GLOBAL.activate_all_roles_on_login") == "1"
    login = granted if activate_all else sorted(set(defaults) & set(granted))
    for d in defaults:
        if d not in granted:
            notes.append(f"default role {d} is not granted; the server does not activate it")

    # Recursive expansion with cycle detection. A cycle is reported once per back edge.
    cycles, closure_cache = [], {}

    def closure(start):
        seen, stack, order = set(), [], []

        def visit(node, path):
            if node in path:
                cyc = path[path.index(node):] + [node]
                if cyc not in cycles:
                    cycles.append(cyc)
                return
            if node in seen:
                return
            seen.add(node)
            order.append(node)
            for (child, _admin) in edges.get(node, []):
                visit(child, path + [node])

        for s in start:
            visit(s, stack)
        return order

    role_admin = set()
    for (r, admin) in direct:
        if admin:
            role_admin.add(("role_admin", r[0], r[1]))
    states = {}
    for name, start in (("login", login), ("all", granted), ("none", [])):
        roles = closure(start)
        grants = set(_principal_grants(oracle, voc, user, host, unknown))
        grants |= role_admin
        for r in roles:
            grants |= _principal_grants(oracle, voc, r[0], r[1], unknown)
            for (child, admin) in edges.get(r, []):
                if admin:
                    grants.add(("role_admin", child[0], child[1]))
        states[name] = {"active": [list(r) for r in start], "roles": [list(r) for r in roles],
                        "grants": sorted(grants)}
        closure_cache[name] = roles
    unknown = sorted(set(unknown))
    unlocked = []
    for r in closure_cache["all"]:
        row = oracle.rows(f"SELECT account_locked FROM mysql.user WHERE User = {sqlstr(r[0])} AND "
                          f"Host = {sqlstr(r[1])}")
        if not row:
            unknown.append(f"role {r} has no account row")
        elif row[0][0] != "Y":
            unlocked.append(list(r))
    definers = oracle.rows("SELECT ROUTINE_SCHEMA, ROUTINE_TYPE, ROUTINE_NAME, SECURITY_TYPE, DEFINER FROM "
                           "information_schema.ROUTINES WHERE ROUTINE_SCHEMA NOT IN ('sys', 'mysql')")
    exec_surfaces = []
    for g in states["all"]["grants"]:
        if g[0] == "routine" and g[4] == "EXECUTE":
            for db, rtype, name, sec, definer in definers:
                if (db, rtype, name.lower()) == (g[1], g[2], g[3].lower()) and sec == "DEFINER":
                    exec_surfaces.append([db, rtype, name, definer])
    return {"account": [user, host], "identity": ident, "locked": locked, "expired": expired, "plugin": plugin,
            "granted": [list(r) for r in granted], "defaults": [list(r) for r in defaults],
            "mandatory": [list(r) for r in mandatory], "activate_all_roles_on_login": activate_all,
            "states": states, "cycles": [[list(n) for n in c] for c in cycles], "unlocked_roles": unlocked,
            "definer_routines": exec_surfaces, "unknown": unknown, "notes": notes}


# ---- SHOW GRANTS cross-check -------------------------------------------------------------------------------------
def _ident(tok):
    return tok[1:-1].replace("``", "`") if tok.startswith("`") else tok


def _privilege_items(privs):
    """'SELECT, UPDATE (`a`, `b`)' or 'ROLE_ADMIN,XA_RECOVER_ADMIN' -> [(priv, cols)], or None."""
    items, depth, cur = [], 0, ""
    for ch in privs + ",":
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            m = re.fullmatch(r"\s*([A-Z_][A-Z_ ]*?)(?: \(([^)]*)\))?\s*", cur)
            if not m:
                return None
            items.append((m.group(1), m.group(2)))
            cur = ""
        else:
            cur += ch
    return items if depth == 0 and items else None


def _schema_name(raw):
    """Schema names in grants are patterns: keep a wildcard pattern raw, unescape a literal name."""
    return raw if _has_wildcard(raw) else _unescape(raw)


def parse_show_grants(lines, voc=None):
    """SHOW GRANTS text -> (grants, roles, unknown). Grants use the same tuples as walk()."""
    voc = voc or vocabulary()
    grants, roles, unknown = set(), set(), []
    all_db = set(voc["db"].values()) - {"GRANT OPTION"}
    all_global = set(voc["user"].values()) - {"GRANT OPTION"}
    for line in lines:
        m = re.fullmatch(r"GRANT (.+) ON (PROCEDURE |FUNCTION )?(\S+) TO (\S+)( WITH GRANT OPTION)?", line)
        mrole = re.fullmatch(r"GRANT ((?:`[^`]*`@`[^`]*`,?)+) TO (\S+)( WITH ADMIN OPTION)?", line)
        mproxy = re.fullmatch(r"GRANT PROXY ON `([^`]*)`@`([^`]*)` TO (\S+)( WITH GRANT OPTION)?", line)
        if mproxy:
            grants.add(("proxy", mproxy.group(1), mproxy.group(2)))
            if mproxy.group(4):
                grants.add(("proxy_grant", mproxy.group(1), mproxy.group(2)))
            continue
        if mrole and not m:
            for u, h in re.findall(r"`([^`]*)`@`([^`]*)`", mrole.group(1)):
                roles.add((u, h))
                if mrole.group(3):
                    grants.add(("role_admin", u, h))
            continue
        if not m:
            unknown.append(f"unparsed SHOW GRANTS line: {line}")
            continue
        privs, rtype, obj, _to, with_grant = m.groups()
        items = _privilege_items(privs)
        if items is None:
            unknown.append(f"unparsed privilege list: {privs}")
            continue
        objm = re.fullmatch(r"(\*|`(?:[^`]|``)*`)\.(\*|`(?:[^`]|``)*`)", obj)
        if not objm:
            unknown.append(f"unparsed object: {obj}")
            continue
        db, table = objm.group(1), objm.group(2)
        for priv, cols in items:
            if priv == "USAGE":
                continue
            if rtype:
                grants.add(("routine", _ident(db), rtype.strip(), _ident(table), priv))
            elif db == "*":
                expanded = all_global if priv == "ALL PRIVILEGES" else {priv}
                for p in expanded:
                    grants.add(("global", p))
            elif table == "*":
                expanded = all_db if priv == "ALL PRIVILEGES" else {priv}
                for p in expanded:
                    grants.add(("schema", _schema_name(_ident(db)), p))
            elif cols:
                for c in re.findall(r"`((?:[^`]|``)*)`", cols):
                    grants.add(("column", _ident(db), _ident(table), c.replace("``", "`"), priv))
            else:
                grants.add(("table", _ident(db), _ident(table), priv))
        if with_grant:
            if rtype:
                grants.add(("routine", _ident(db), rtype.strip(), _ident(table), "GRANT OPTION"))
            elif db == "*":
                # Static global grant option and per-dynamic grant option share one line form.
                dyn = [p for p, _ in items if p in voc["dynamic"]]
                if dyn:
                    for p in dyn:
                        grants.add(("global_dynamic_grant", p))
                else:
                    grants.add(("global", "GRANT OPTION"))
            elif table == "*":
                grants.add(("schema", _schema_name(_ident(db)), "GRANT OPTION"))
            else:
                grants.add(("table", _ident(db), _ident(table), "GRANT OPTION"))
    return grants, roles, unknown


def show_grants_check(oracle, report, voc=None):
    """Compare the walk with the server's SHOW GRANTS ... USING for every state that has active roles."""
    user, host = report["account"]
    out = {}
    for name, state in report["states"].items():
        using = ", ".join(acct(u, h) for u, h in state["active"])
        stmt = f"SHOW GRANTS FOR {acct(user, host)}" + (f" USING {using}" if using else "")
        try:
            lines = [r[0] for r in oracle.rows(stmt)]
        except RuntimeError as e:
            out[name] = {"ok": False, "detail": str(e)}
            continue
        grants, _roles, unknown = parse_show_grants(lines, voc)
        walked = {tuple(g) for g in state["grants"]}
        out[name] = {"ok": not unknown and grants == walked, "missing_from_server": sorted(walked - grants),
                     "missing_from_walk": sorted(grants - walked), "unknown": unknown, "lines": lines}
    return out


# ---- allow-list ------------------------------------------------------------------------------------------------
def verdict(report, allow, show=None, probes=None):
    """allow: {"account": [u, h], "grants": [[level, ...], ...]}. Returns (accept, reasons)."""
    reasons = []
    if [*allow.get("account", [])] != report["account"]:
        reasons.append("allow-list names a different account")
    if not report["identity"]["exact"]:
        reasons.append(f"identity: a socket login resolves to {report['identity']['predicted']}, not "
                       f"{report['account']}")
    if report["unknown"]:
        reasons.append("unknown observations: " + "; ".join(report["unknown"]))
    if report.get("cycles"):
        reasons.append(f"role graph has cycles: {report['cycles']}")
    if report.get("unlocked_roles"):
        reasons.append(f"reachable roles that can log in: {report['unlocked_roles']}")
    allowed = {tuple(g) for g in allow.get("grants", [])}
    for name, state in report.get("states", {}).items():
        extra = sorted({tuple(g) for g in state["grants"]} - allowed)
        if extra:
            reasons.append(f"state {name}: privileges outside the allow-list: {extra}")
    if show is not None:
        for name, res in show.items():
            if not res["ok"]:
                reasons.append(f"SHOW GRANTS disagrees in state {name}: {res}")
    if probes is not None:
        for p in probes:
            if not p["agree"]:
                reasons.append(f"probe disagrees: {p['state']} {p['probe']} expected {p['expected']} observed "
                               f"{p['observed']} {p['error'][:120]}")
    return not reasons, reasons


# ---- worker probes -----------------------------------------------------------------------------------------------
def _has(grants, level, *obj_priv):
    return (level, *obj_priv) in grants


def _table_priv(grants, db, table, priv):
    return (_has(grants, "global", priv) or _has(grants, "schema", db, priv)
            or _has(grants, "table", db, table, priv))


def _column_priv(grants, db, table, col, priv):
    return _table_priv(grants, db, table, priv) or _has(grants, "column", db, table, col, priv)


def probe_plan(objects, roles, grants):
    """objects: {"tables": {db: {table: [cols]}}, "routines": [(db, type, name, safe_call)]}.
    Each probe: (name, statement, expected_allowed, allowed_codes). Expected comes from the walked grants only."""
    g = {tuple(x) for x in grants}
    plan = []
    for db, tables in sorted(objects["tables"].items()):
        for table, cols in sorted(tables.items()):
            t = f"{q(db)}.{q(table)}"
            for col in cols:
                c = q(col)
                plan.append((f"select {db}.{table}.{col}", f"SELECT {c} FROM {t} WHERE FALSE",
                             _column_priv(g, db, table, col, "SELECT"), set()))
                plan.append((f"insert {db}.{table}.{col}", f"INSERT INTO {t} ({c}) SELECT NULL FROM DUAL WHERE FALSE",
                             _column_priv(g, db, table, col, "INSERT"), set()))
                plan.append((f"update {db}.{table}.{col}", f"UPDATE {t} SET {c} = NULL WHERE FALSE",
                             _column_priv(g, db, table, col, "UPDATE"), set()))
            plan.append((f"delete {db}.{table}", f"DELETE FROM {t} WHERE FALSE",
                         _table_priv(g, db, table, "DELETE"), set()))
            plan.append((f"drop {db}.{table}", f"DROP VIEW {t}", _table_priv(g, db, table, "DROP"), {1347}))
            plan.append((f"create {db}.{table}", f"CREATE TABLE IF NOT EXISTS {t} (pb59_probe INT)",
                         _table_priv(g, db, table, "CREATE"), set()))
            plan.append((f"alter {db}.{table}", f"ALTER TABLE {t} RENAME COLUMN pb59_absent TO pb59_absent2",
                         _table_priv(g, db, table, "ALTER"), {1054}))
            plan.append((f"index {db}.{table}", f"CREATE INDEX pb59_probe ON {t} (pb59_absent)",
                         _table_priv(g, db, table, "INDEX"), {1072}))
            plan.append((f"create_view {db}.{table}", f"CREATE VIEW {t} AS SELECT 1",
                         _table_priv(g, db, table, "CREATE VIEW"), {1050}))
            lock_ok = (_has(g, "global", "LOCK TABLES") or _has(g, "schema", db, "LOCK TABLES")) and \
                _table_priv(g, db, table, "SELECT")
            plan.append((f"lock {db}.{table}", f"LOCK TABLES {t} READ", lock_ok, set()))
            plan.append((f"unlock after {db}.{table}", "UNLOCK TABLES", True, set()))
            # GRANT to an account that does not exist: allowed -> 1410, never creates anything.
            gopt = _table_priv(g, db, table, "GRANT OPTION") and _table_priv(g, db, table, "SELECT")
            plan.append((f"grant_option {db}.{table}", f"GRANT SELECT ON {t} TO 'pb59_absent'@'localhost'", gopt,
                         {1410}))
    for db, rtype, name, safe in objects["routines"]:
        r = f"{q(db)}.{q(name)}"
        allowed = _has(g, "global", "EXECUTE") or _has(g, "schema", db, "EXECUTE") or \
            _has(g, "routine", db, rtype, name, "EXECUTE")
        if safe:
            stmt = f"CALL {r}()" if rtype == "PROCEDURE" else f"SELECT {r}()"
            plan.append((f"execute {db}.{name}", stmt, allowed, set()))
        create_ok = _has(g, "global", "CREATE ROUTINE") or _has(g, "schema", db, "CREATE ROUTINE")
        plan.append((f"create_routine {db}.{name}",
                     f"CREATE {rtype} {r}() " + ("SELECT 1" if rtype == "PROCEDURE" else "RETURNS INT RETURN 1"),
                     create_ok, {1304}))
    for (u, h) in roles:
        admin = _has(g, "global", "ROLE_ADMIN") or _has(g, "role_admin", u, h)
        plan.append((f"role_admin {u}@{h}", f"GRANT {acct(u, h)} TO 'pb59_absent'@'localhost'", admin, {3523}))
    plan += [
        ("global PROCESS", "SHOW ENGINE INNODB MUTEX", _has(g, "global", "PROCESS"), set()),
        ("global FILE", "SELECT 1 INTO OUTFILE '/proc/pb59-absent/probe'", _has(g, "global", "FILE"),
         {1290, 1, 1086}),
        ("global SYSTEM_VARIABLES_ADMIN", "SET GLOBAL max_connections = @@GLOBAL.max_connections",
         _has(g, "global", "SUPER") or _has(g, "global", "SYSTEM_VARIABLES_ADMIN"), set()),
        ("global CREATE USER", "CREATE USER IF NOT EXISTS 'root'@'localhost'", _has(g, "global", "CREATE USER"),
         set()),
        ("performance_schema.threads", "SELECT COUNT(*) FROM performance_schema.threads WHERE FALSE",
         _table_priv(g, "performance_schema", "threads", "SELECT"), set()),
        ("mysql.user", "SELECT COUNT(*) FROM mysql.user WHERE FALSE", _table_priv(g, "mysql", "user", "SELECT"),
         set()),
    ]
    return plan


def run_probes(session, state, plan):
    results = []
    for name, stmt, expected, allowed_codes in plan:
        ok, _rows, error = session.q(stmt)
        code = error_code(error) if not ok else None
        if ok or code in allowed_codes:
            observed = True
        elif code in DENIED_CODES:
            observed = False
        else:
            observed = None  # unknown observation: neither a recognised allow nor a recognised denial
        results.append({"state": state, "probe": name, "statement": stmt, "expected": expected,
                        "observed": observed, "code": code, "error": error,
                        "agree": observed is not None and observed == expected})
    return results


def current_roles(session):
    raw = session.one("SELECT CURRENT_ROLE()")
    if raw == "NONE":
        return []
    return sorted([u, h] for u, h in re.findall(r"`([^`]*)`@`([^`]*)`", raw))
