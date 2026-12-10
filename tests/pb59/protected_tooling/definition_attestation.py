"""TEST-ONLY: stored-program definition attestation for the PB59 protected schemas (tooling task D).

An extension of the privilege walker's read-only oracle. It reads, through the server's own information_schema, every
stored procedure and function (with parameters), trigger and event in the declared schemas, plus the definer accounts
and the global event scheduler, and compares them field by field with a manifest.

Rules:
- The manifest comes from an independent authority and is pinned by its sha256, passed separately. A manifest whose
  bytes do not match the pin refuses before anything is read.
- The oracle must be the manifest's authority account and must hold the privileges that make every definition
  visible: global SELECT, TRIGGER and EVENT, and SHOW_ROUTINE. Without them, rows can be hidden or definitions NULL.
- Every definition text is read as HEX, so the comparison is on exact bytes. Creation and alteration timestamps are
  not part of the manifest; everything that changes behaviour or identity is.
- Any unknown object, missing object, changed field, unreadable (NULL) definition, missing definer account or changed
  event scheduler state refuses.
- Digests offered by anyone else (for example the worker's own claim) are recorded and never consulted. The tool
  computes every digest itself from the oracle's reads.

This is metadata attestation at one instant. It does not prove a runtime fence: a definition can change after the
read unless something else serializes those changes against the protected transaction.
"""
import hashlib
import json

import privilege_walker as pw

FORMAT = "pb59-definition-manifest-1"
VISIBILITY = (("global", "SELECT"), ("global", "TRIGGER"), ("global", "EVENT"), ("global", "SHOW_ROUTINE"))

ROUTINE_FIELDS = ("ROUTINE_SCHEMA", "ROUTINE_NAME", "ROUTINE_TYPE", "DTD_IDENTIFIER", "ROUTINE_BODY",
                  "ROUTINE_DEFINITION", "EXTERNAL_LANGUAGE", "PARAMETER_STYLE", "IS_DETERMINISTIC",
                  "SQL_DATA_ACCESS", "SECURITY_TYPE", "SQL_MODE", "ROUTINE_COMMENT", "DEFINER",
                  "CHARACTER_SET_CLIENT", "COLLATION_CONNECTION", "DATABASE_COLLATION")
PARAMETER_FIELDS = ("ORDINAL_POSITION", "PARAMETER_MODE", "PARAMETER_NAME", "DTD_IDENTIFIER", "CHARACTER_SET_NAME",
                    "COLLATION_NAME")
TRIGGER_FIELDS = ("TRIGGER_SCHEMA", "TRIGGER_NAME", "EVENT_MANIPULATION", "EVENT_OBJECT_SCHEMA",
                  "EVENT_OBJECT_TABLE", "ACTION_ORDER", "ACTION_CONDITION", "ACTION_STATEMENT", "ACTION_ORIENTATION",
                  "ACTION_TIMING", "SQL_MODE", "DEFINER", "CHARACTER_SET_CLIENT", "COLLATION_CONNECTION",
                  "DATABASE_COLLATION")
EVENT_FIELDS = ("EVENT_SCHEMA", "EVENT_NAME", "DEFINER", "TIME_ZONE", "EVENT_BODY", "EVENT_DEFINITION", "EVENT_TYPE",
                "EXECUTE_AT", "INTERVAL_VALUE", "INTERVAL_FIELD", "SQL_MODE", "STARTS", "ENDS", "STATUS",
                "ON_COMPLETION", "EVENT_COMMENT", "ORIGINATOR", "CHARACTER_SET_CLIENT", "COLLATION_CONNECTION",
                "DATABASE_COLLATION")
# Free text is read as HEX so bytes compare exactly and tabs or newlines cannot break the row format.
TEXT = {"ROUTINE_DEFINITION", "ROUTINE_COMMENT", "DTD_IDENTIFIER", "ACTION_STATEMENT", "ACTION_CONDITION",
        "EVENT_DEFINITION", "EVENT_COMMENT", "PARAMETER_NAME"}
NULL = "<NULL>"


def _select(fields):
    cols = []
    for f in fields:
        if f in TEXT:
            cols.append(f"IF({f} IS NULL, '{NULL}', HEX({f}))")
        else:
            cols.append(f"IFNULL(CAST({f} AS CHAR), '{NULL}')")
    return ", ".join(cols)


def _in(schemas):
    return ", ".join(pw.sqlstr(s) for s in schemas)


def canonical(data):
    return json.dumps(data, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()


def digest(data):
    return hashlib.sha256(canonical(data)).hexdigest()


def observe(oracle, schemas):
    """Everything the manifest covers, as the oracle reads it now."""
    objects = {}
    for row in oracle.rows(f"SELECT {_select(ROUTINE_FIELDS)} FROM information_schema.ROUTINES "
                           f"WHERE ROUTINE_SCHEMA IN ({_in(schemas)}) ORDER BY 1, 3, 2"):
        rec = dict(zip(ROUTINE_FIELDS, row))
        rec["PARAMETERS"] = []
        objects[f"routine:{rec['ROUTINE_SCHEMA']}.{rec['ROUTINE_TYPE']}.{rec['ROUTINE_NAME']}"] = rec
    for row in oracle.rows(f"SELECT SPECIFIC_SCHEMA, ROUTINE_TYPE, SPECIFIC_NAME, {_select(PARAMETER_FIELDS)} "
                           f"FROM information_schema.PARAMETERS WHERE SPECIFIC_SCHEMA IN ({_in(schemas)}) "
                           "ORDER BY 1, 2, 3, ORDINAL_POSITION"):
        key = f"routine:{row[0]}.{row[1]}.{row[2]}"
        param = dict(zip(PARAMETER_FIELDS, row[3:]))
        if key in objects:
            objects[key]["PARAMETERS"].append(param)
        else:
            objects.setdefault(f"orphan_parameters:{row[0]}.{row[1]}.{row[2]}", {"PARAMETERS": []})[
                "PARAMETERS"].append(param)
    for row in oracle.rows(f"SELECT {_select(TRIGGER_FIELDS)} FROM information_schema.TRIGGERS "
                           f"WHERE TRIGGER_SCHEMA IN ({_in(schemas)}) OR EVENT_OBJECT_SCHEMA IN ({_in(schemas)}) "
                           "ORDER BY 1, 2"):
        rec = dict(zip(TRIGGER_FIELDS, row))
        objects[f"trigger:{rec['TRIGGER_SCHEMA']}.{rec['TRIGGER_NAME']}"] = rec
    for row in oracle.rows(f"SELECT {_select(EVENT_FIELDS)} FROM information_schema.EVENTS "
                           f"WHERE EVENT_SCHEMA IN ({_in(schemas)}) ORDER BY 1, 2"):
        rec = dict(zip(EVENT_FIELDS, row))
        objects[f"event:{rec['EVENT_SCHEMA']}.{rec['EVENT_NAME']}"] = rec
    return {"objects": objects, "event_scheduler": oracle.value("SELECT @@GLOBAL.event_scheduler")}


def snapshot(oracle, schemas, authority):
    """The authority's manifest: taken by the authority account at an approved point, never by the worker."""
    state = observe(oracle, schemas)
    return {"format": FORMAT, "schemas": sorted(schemas), "authority": authority,
            "event_scheduler": state["event_scheduler"], "objects": state["objects"]}


def _definer_exists(oracle, definer):
    """True or False, or None when the oracle cannot read the account table."""
    if "@" not in definer:
        return False
    user, host = definer.rsplit("@", 1)
    try:
        return oracle.value(f"SELECT COUNT(*) FROM mysql.user WHERE User = {pw.sqlstr(user)} AND "
                            f"Host = {pw.sqlstr(host)}") == "1"
    except RuntimeError:
        return None


def attest(oracle, manifest_bytes, pinned_digest, claimed=None, check_visibility=True):
    """Returns a report whose 'accept' is True only when the server matches the pinned manifest exactly."""
    report = {"accept": False, "reasons": [], "claimed_ignored": claimed, "pinned_digest": pinned_digest}
    reasons = report["reasons"]
    actual = hashlib.sha256(manifest_bytes).hexdigest()
    report["manifest_digest"] = actual
    if actual != pinned_digest:
        reasons.append(f"manifest digest {actual} does not match the authority pin {pinned_digest}")
        return report
    manifest = json.loads(manifest_bytes)
    if manifest.get("format") != FORMAT:
        reasons.append(f"unknown manifest format {manifest.get('format')}")
        return report
    schemas, authority = manifest["schemas"], manifest["authority"]

    current = oracle.value("SELECT CURRENT_USER()")
    report["oracle"] = current
    if current != authority:
        reasons.append(f"oracle is {current}, not the manifest authority {authority}")
    if check_visibility:
        grants, _roles, unknown = pw.parse_show_grants([r[0] for r in oracle.rows("SHOW GRANTS")])
        missing = [p for p in VISIBILITY if p not in grants]
        if missing or unknown:
            reasons.append(f"oracle cannot see every definition: missing {missing}, unparsed {unknown}")
    if reasons:
        return report

    state = observe(oracle, schemas)
    report["observed_digest"] = digest(state["objects"])
    report["manifest_objects_digest"] = digest(manifest["objects"])
    seen, want = state["objects"], manifest["objects"]
    for key in sorted(set(seen) - set(want)):
        reasons.append(f"unknown {key}")
    for key in sorted(set(want) - set(seen)):
        reasons.append(f"missing {key}")
    for key in sorted(set(want) & set(seen)):
        for field in sorted(set(want[key]) | set(seen[key])):
            if want[key].get(field) != seen[key].get(field):
                reasons.append(f"changed {key} {field}")
    for key, rec in sorted(seen.items()):
        for field, value in rec.items():
            if value == NULL and field in ("ROUTINE_DEFINITION", "ACTION_STATEMENT", "EVENT_DEFINITION"):
                reasons.append(f"unreadable {key} {field}")
        definer = rec.get("DEFINER")
        exists = _definer_exists(oracle, definer) if definer else True
        if exists is None:
            reasons.append(f"definer account unreadable for {key}: {definer}")
        elif not exists:
            reasons.append(f"definer account missing for {key}: {definer}")
    if state["event_scheduler"] != manifest["event_scheduler"]:
        reasons.append(f"event_scheduler is {state['event_scheduler']}, manifest {manifest['event_scheduler']}")
    report["accept"] = not reasons
    return report
