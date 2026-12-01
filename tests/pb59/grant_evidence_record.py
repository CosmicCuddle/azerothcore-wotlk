#!/usr/bin/env python3
"""Grant-evidence record emitter (#80 7311796204). It is pure: no SQL, no grants, no database and no clock.

It turns the checker's two verdicts (grant_isolation_policy.evaluate) into the one format-1 record that
PB59GrantEvidence.h::Decide consumes (see GRANT_EVIDENCE_HANDOFF.md on the handoff branch). The field names and rules
match the C++ Record exactly.

`checker_blob` is the git blob id of the grant_isolation_policy.py that actually ran, computed from its bytes. The
record is therefore tied to the exact reviewed checker, and Core refuses one produced by any other version.

The emitter validates every binding field with the same rules as the C++ side and returns None when any is invalid,
so nothing is handed off. The scope, endpoint, server identity and collection time are supplied by the operator from
the audited connection. They are attestations for this run only; this module does not prove them.
"""
import hashlib
import re
from pathlib import Path

import grant_isolation_policy as policy

FORMAT = 1
UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
SCHEMA = re.compile(r"[A-Za-z0-9_$]{1,64}")
PRINTABLE = re.compile(r"[!-~]+")          # printable ASCII, no space
EPOCH = re.compile(r"[0-9a-f]{32}")
FIELDS = ("format", "installation", "realm", "restore_epoch", "product", "version", "server_uuid", "endpoint",
          "custody_schema", "character_schema", "checker_blob", "collected_at", "security", "readiness")


def checker_blob():
    """git hash-object of the checker module that is running."""
    data = Path(policy.__file__).read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def _uint(value, bits):
    return type(value) is int and 0 < value < 2 ** bits


def _endpoint(path):
    if type(path) is not str or not PRINTABLE.fullmatch(path) or len(path) > 107:
        return False
    if not path.startswith("/") or path.endswith("/"):
        return False
    return all(part not in ("", ".", "..") for part in path[1:].split("/"))


def emit(attestation, *, installation, realm, restore_epoch, server_uuid, endpoint, character_schema, collected_at):
    """The record dict, or None if any binding field is invalid. The verdicts come only from evaluate()."""
    profile = attestation.get("profile") if isinstance(attestation, dict) else None
    if not isinstance(profile, dict):
        return None
    product, version = profile.get("flavor"), profile.get("version")
    if not (_uint(installation, 64) and _uint(realm, 32) and realm <= 255 and _uint(collected_at, 64)):
        return None
    if not (type(restore_epoch) is str and EPOCH.fullmatch(restore_epoch) and restore_epoch != "0" * 32):
        return None
    if not (type(product) is str and PRINTABLE.fullmatch(product) and len(product) <= 32 and
            type(version) is str and PRINTABLE.fullmatch(version) and len(version) <= 64):
        return None
    if not (type(server_uuid) is str and UUID.fullmatch(server_uuid) and _endpoint(endpoint)):
        return None
    if not (type(character_schema) is str and SCHEMA.fullmatch(character_schema) and
            character_schema != policy.CUSTODY_SCHEMA):
        return None
    result = policy.evaluate(attestation)
    security, readiness = result["security"][0], result["readiness"][0]
    return {"format": FORMAT, "installation": installation, "realm": realm, "restore_epoch": restore_epoch,
            "product": product, "version": version, "server_uuid": server_uuid, "endpoint": endpoint,
            "custody_schema": policy.CUSTODY_SCHEMA, "character_schema": character_schema,
            "checker_blob": checker_blob(), "collected_at": collected_at, "security": security,
            "readiness": readiness}
