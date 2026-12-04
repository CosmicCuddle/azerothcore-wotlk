#!/usr/bin/env python3
"""Grant-evidence record emitter, format 2 (#80 7311796204, 7313543529). It is pure: no SQL, no grants, no
database and no clock.

It turns the checker's two verdicts (grant_isolation_policy.evaluate) into the one format-2 record that
PB59GrantEvidence.h::Decide consumes (GRANT_EVIDENCE_HANDOFF.md on the handoff branch). The field names and
validation rules match the C++ Record. Any invalid field means no record (None), which Core reads as Unverified.

Checker identity: load_checker() reads the checker file's bytes once, computes their git blob id, and executes
exactly those bytes as a fresh module. The record's `checker_blob` therefore names the code that actually judged,
even if the file changes on disk afterwards. It is an identity, not authentication: the record is self-reported and
unsigned, and authenticity must come from the record's storage path or an owner-approved signing scheme.

Binding: `principal` must be the attestation's single bound writer (the account the startup session connects as;
Core compares it with CURRENT_USER()). `startup_nonce` is issued by the startup session, so this record is valid
only for that startup. `attestation_digest` is the SHA-256 of the canonical JSON attestation that was judged.
"""
import hashlib
import json
import re
import types
from pathlib import Path

FORMAT = 2
UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
SCHEMA = re.compile(r"[A-Za-z0-9_$]{1,64}")
PRINTABLE = re.compile(r"[!-~]+")          # printable ASCII, no space
EPOCH = re.compile(r"[0-9a-f]{32}")
NONCE = re.compile(r"[0-9a-f]{32}")
PRINCIPAL = re.compile(r"'[A-Za-z0-9_-]{1,32}'@'[a-z0-9.:-]{1,255}'")
DEFAULT_CHECKER = Path(__file__).resolve().parent / "grant_isolation_policy.py"
FIELDS = ("format", "installation", "realm", "restore_epoch", "product", "version", "server_uuid", "endpoint",
          "custody_schema", "character_schema", "checker_blob", "partial_revokes", "lower_case_table_names",
          "principal", "startup_nonce", "attestation_digest", "collected_at", "security", "readiness")


class Checker:
    """The checker as executed: its git blob id and the module built from exactly those bytes."""

    def __init__(self, blob, module):
        self.blob, self.module = blob, module


def git_blob(data):
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def load_checker(path=DEFAULT_CHECKER):
    data = Path(path).read_bytes()                       # read once; hash and execute the same bytes
    module = types.ModuleType("pb59_grant_checker_" + git_blob(data)[:12])
    exec(compile(data, str(path), "exec"), module.__dict__)  # noqa: S102 - the reviewed checker, by its blob id
    return Checker(git_blob(data), module)


def attestation_digest(attestation):
    """SHA-256 of the canonical JSON attestation, or None if it is not plain JSON data."""
    try:
        text = json.dumps(attestation, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False)
    except (TypeError, ValueError):
        return None
    return hashlib.sha256(text.encode("ascii")).hexdigest()


def _uint(value, bits):
    return type(value) is int and 0 < value < 2 ** bits


def _endpoint(path):
    if type(path) is not str or not PRINTABLE.fullmatch(path) or len(path) > 107:
        return False
    if not path.startswith("/") or path.endswith("/"):
        return False
    return all(part not in ("", ".", "..") for part in path[1:].split("/"))


def emit(attestation, checker, *, installation, realm, restore_epoch, server_uuid, endpoint, character_schema,
         principal, startup_nonce, collected_at):
    """The format-2 record dict, or None if any field is invalid. The verdicts come only from checker.evaluate()."""
    if not isinstance(checker, Checker) or not isinstance(attestation, dict):
        return None
    profile, bindings = attestation.get("profile"), attestation.get("bindings")
    if not isinstance(profile, dict) or not isinstance(bindings, dict):
        return None
    product, version = profile.get("flavor"), profile.get("version")
    partial_revokes, lctn = profile.get("partial_revokes"), profile.get("lower_case_table_names")
    if not (_uint(installation, 64) and _uint(realm, 32) and realm <= 255 and _uint(collected_at, 64)):
        return None
    if not (type(restore_epoch) is str and EPOCH.fullmatch(restore_epoch) and restore_epoch != "0" * 32):
        return None
    if not (type(product) is str and PRINTABLE.fullmatch(product) and len(product) <= 32 and
            type(version) is str and PRINTABLE.fullmatch(version) and len(version) <= 64):
        return None
    if partial_revokes is not False or type(lctn) is not int or lctn not in (0, 1, 2):
        return None
    if not (type(server_uuid) is str and UUID.fullmatch(server_uuid) and _endpoint(endpoint)):
        return None
    custody_schema = checker.module.CUSTODY_SCHEMA
    if not (type(character_schema) is str and SCHEMA.fullmatch(character_schema) and
            character_schema != custody_schema):
        return None
    if attestation.get("character_schema") != character_schema:
        return None                       # the policy must judge exactly the bound character schema (CS01 §4)
    if not (type(principal) is str and PRINCIPAL.fullmatch(principal) and bindings.get("writer") == [principal]):
        return None
    if not (type(startup_nonce) is str and NONCE.fullmatch(startup_nonce) and startup_nonce != "0" * 32):
        return None
    digest = attestation_digest(attestation)
    if digest is None:
        return None
    result = checker.module.evaluate(attestation)
    return {"format": FORMAT, "installation": installation, "realm": realm, "restore_epoch": restore_epoch,
            "product": product, "version": version, "server_uuid": server_uuid, "endpoint": endpoint,
            "custody_schema": custody_schema, "character_schema": character_schema, "checker_blob": checker.blob,
            "partial_revokes": False, "lower_case_table_names": lctn, "principal": principal,
            "startup_nonce": startup_nonce, "attestation_digest": digest, "collected_at": collected_at,
            "security": result["security"][0], "readiness": result["readiness"][0]}
