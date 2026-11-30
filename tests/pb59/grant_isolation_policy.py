#!/usr/bin/env python3
"""PB59 custody grant-isolation policy (#80 7281538815; F1 of #68 7278742784). Pure: no SQL, no grants, no DB.

It judges normalized privilege facts (one row per grant, accounts already normalized as in PB59ReadbackIdentity.h)
for a whole server against the minimum separated roles below. It returns violations; an empty list with complete
facts means the policy holds *for those facts*. It never retrieves grants and never authorizes anything.

Why a separate schema: MySQL and MariaDB have no per-table exclusion from a schema-level or global grant. The
stock AzerothCore account holds ALL on acore_characters, so custody tables placed there are writable by every
ordinary worldserver, GM, module and updater path. The custody tables therefore live in their own schema
(CUSTODY_SCHEMA), on which only the two custody roles hold anything.

Roles (account -> role is supplied by the operator; the mapping itself is an attestation, not proof):
  world      worldserver, GM commands, modules: nothing on CUSTODY_SCHEMA
  updater    DB updater / dbimport: nothing on CUSTODY_SCHEMA
  writer     custody writer: SELECT and INSERT on the five tables; UPDATE only (last_generation) on the store.
             No DELETE, no other UPDATE, no DDL.
  resolver   operator-only clearance: SELECT; UPDATE only (cleared_at, resolved_by, resolution_code,
             evidence_digest) on attempts; DELETE only on the two active_* tables. Never configured in worldserver.
  readback   the U6 account: exactly SELECT on the three readback tables (judged by EvaluatePrivileges, not here)
  dba        provisioning account; must not be used by any service. Only this role may hold global privileges.
For every role except dba: no global privilege beyond USAGE, no GRANT OPTION, no role, and no PROXY.
"""
from dataclasses import dataclass

CUSTODY_SCHEMA = "acore_pb59_custody"
TABLES = ("pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member", "pb59_custody_active_owner",
          "pb59_custody_active_item")
ACTIVE = ("pb59_custody_active_owner", "pb59_custody_active_item")
CLEARANCE_COLUMNS = ("cleared_at", "resolved_by", "resolution_code", "evidence_digest")
ROLES = ("world", "updater", "writer", "resolver", "readback", "dba")


@dataclass(frozen=True)
class Grant:
    account: str          # normalized 'user'@'host'
    privilege: str        # upper case PRIVILEGE_TYPE
    schema: str = ""      # "" = global
    table: str = ""       # "" = schema-level (or global)
    column: str = ""      # column privileges only
    grantable: bool = False


@dataclass(frozen=True)
class AccountFacts:
    role: str
    any_role: bool        # any role granted or active
    any_proxy: bool       # PROXY in either direction


def _allowed(role, g):
    """Is this single custody-schema grant permitted for the role?"""
    if g.schema != CUSTODY_SCHEMA or not g.table or g.table not in TABLES:
        return False
    if role == "writer":
        if g.privilege in ("SELECT", "INSERT") and not g.column:
            return True
        return g.privilege == "UPDATE" and g.table == "pb59_custody_store" and g.column == "last_generation"
    if role == "resolver":
        if g.privilege == "SELECT" and not g.column:
            return True
        if g.privilege == "UPDATE" and g.table == "pb59_custody_attempt" and g.column in CLEARANCE_COLUMNS:
            return True
        return g.privilege == "DELETE" and g.table in ACTIVE and not g.column
    return False


def evaluate(accounts, grants):
    """`accounts`: {account: AccountFacts}; `grants`: [Grant] for EVERY account on the server. -> [violation]."""
    violations = []
    if not isinstance(accounts, dict) or not accounts:
        return ["no account facts: policy unknown"]
    for account, facts in accounts.items():
        if facts.role not in ROLES:
            violations.append(f"{account}: unknown role")
        elif facts.role != "dba" and (facts.any_role or facts.any_proxy):
            violations.append(f"{account}: role or proxy present (inherited privileges unknown)")
    for role in ("writer", "resolver"):
        holders = [a for a, f in accounts.items() if f.role == role]
        if len(holders) > 1:
            violations.append(f"more than one {role} account")
    seen = set()
    for g in grants:
        facts = accounts.get(g.account)
        if facts is None:
            violations.append(f"{g.account}: grant for an account with no attested role")
            continue
        if (g.account, g.privilege, g.schema, g.table, g.column) in seen:
            violations.append(f"{g.account}: duplicate grant fact")
        seen.add((g.account, g.privilege, g.schema, g.table, g.column))
        role = facts.role
        if role == "dba":
            continue
        if g.grantable:
            violations.append(f"{g.account}: GRANT OPTION")
        if not g.schema:
            if g.privilege != "USAGE":
                violations.append(f"{g.account}: global {g.privilege} reaches the custody schema")
            continue
        if g.schema != CUSTODY_SCHEMA:
            continue
        if not _allowed(role, g):
            scope = ".".join(p for p in (g.schema, g.table or "*", g.column) if p)
            violations.append(f"{g.account} ({role}): {g.privilege} on {scope} not allowed")
    for role, required in (("writer", {("SELECT", t) for t in TABLES} | {("INSERT", t) for t in TABLES}),
                           ("resolver", {("SELECT", t) for t in TABLES})):
        for account in (a for a, f in accounts.items() if f.role == role):
            have = {(g.privilege, g.table) for g in grants if g.account == account and g.schema == CUSTODY_SCHEMA
                    and not g.column}
            if not required <= have:
                violations.append(f"{account} ({role}): required privileges missing")
    return violations
