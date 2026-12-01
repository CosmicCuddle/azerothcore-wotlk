#!/usr/bin/env python3
"""Trusted current-startup grant-audit handoff, producer side (#80 7315402908). Pure: no SQL, no grants, no database.

It is a reference model of the protocol the startup session and the isolated grant audit follow inside one
process, so that Core never accepts arbitrary stored JSON:

    startup session                              isolated grant audit
    ---------------                              --------------------
    challenge = Challenge.issue(scope, observed)
    request = challenge.request()  ───────────►  delivery = audit(request, attestation, checker, collected_at)
                                                   1. freeze the attestation to canonical bytes, then evaluate only a
                                                      copy parsed back from those bytes (later caller mutation can't
                                                      reach the verdict or the digest);
                                                   2. require the attested profile and writer to equal what the session
                                                      observed on its authenticated connection;
                                                   3. run the exact checker bytes (grant_evidence_record.load_checker);
                                                   4. refuse to deliver UNKNOWN facts;
                                                   5. seal the record's hash into the challenge, at most once.
    record = challenge.accept(delivery)  ◄──────  (delivery: immutable canonical record bytes)

accept() succeeds at most once per challenge. It rejects a delivery for another challenge, bytes that don't match the
sealed hash (mutation), a second delivery or a second accept (replay), and any record whose bindings differ from the
challenge's own scope and observed context. The record it returns is the format-2 dict that the session turns into
PB59GrantEvidence.h::Record and passes to Decide together with its Expectation (which the same challenge provides).

Trust boundary:
- this is in-process capability discipline, not cryptography; there is no signing and no key;
- whoever holds an AuditRequest can seal one record for that challenge, so the audit code that receives it is
  trusted as much as the startup session itself;
- the facts are as trustworthy as the authenticated connection (U1-U5) the audit read them on;
- across a process or storage boundary none of this holds, and authenticity would need an owner-approved mechanism.

Grant-change window: grants can change between the audit's reads and the startup snapshot. This protocol bounds that
window to one startup (one nonce, at most 15 minutes) but does not close it. Closing it requires either running the
audit and the snapshot synchronized on the same connection with no admin change in between, or exclusive control of
grant changes (no account able to GRANT, REVOKE or alter roles while custody is live). Both are deployment decisions.
"""
import hashlib
import json
import secrets

import grant_evidence_record as rec

MAX_AGE_SECONDS = 15 * 60


class Rejected(Exception):
    """A typed refusal. The message is fixed text; it never echoes input values."""


def _canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False).encode("ascii")


class AuditRequest:
    """The one-shot capability the startup hands to the isolated audit."""

    def __init__(self, challenge):
        self._challenge = challenge
        self.nonce = challenge.nonce
        self.binding = dict(challenge._binding)
        self.observed = dict(challenge._observed)

    def seal(self, record_bytes):
        self._challenge._seal(self, record_bytes)


class Delivery:
    """Immutable canonical record bytes, addressed to one challenge nonce."""

    __slots__ = ("nonce", "record_bytes")

    def __init__(self, nonce, record_bytes):
        object.__setattr__(self, "nonce", nonce)
        object.__setattr__(self, "record_bytes", bytes(record_bytes))

    def __setattr__(self, name, value):
        raise AttributeError("Delivery is immutable")


class Challenge:
    OBSERVED = ("product", "version", "server_uuid", "partial_revokes", "lower_case_table_names", "current_user",
                "current_role")
    BINDING = ("installation", "realm", "restore_epoch", "endpoint", "character_schema")

    def __init__(self, binding, observed, nonce):
        self._binding, self._observed, self.nonce = binding, observed, nonce
        self._request_issued = False
        self._sealed = None
        self._accepted = False

    @classmethod
    def issue(cls, *, binding, observed, nonce=None):
        """`binding`: scope, endpoint and character schema. `observed`: what the session read on its authenticated
        connection: VERSION() (as product/version), @@server_uuid, @@partial_revokes, @@lower_case_table_names,
        normalized CURRENT_USER(), CURRENT_ROLE()."""
        if not (isinstance(binding, dict) and set(binding) == set(cls.BINDING)):
            raise Rejected("challenge binding incomplete")
        if not (isinstance(observed, dict) and set(observed) == set(cls.OBSERVED)):
            raise Rejected("observed context incomplete")
        nonce = secrets.token_hex(16) if nonce is None else nonce
        if not (type(nonce) is str and rec.NONCE.fullmatch(nonce) and nonce != "0" * 32):
            raise Rejected("invalid nonce")
        return cls(dict(binding), dict(observed), nonce)

    def request(self):
        if self._request_issued:
            raise Rejected("audit request already issued for this startup")
        self._request_issued = True
        return AuditRequest(self)

    def _seal(self, request, record_bytes):
        if request._challenge is not self or self._sealed is not None or self._accepted:
            raise Rejected("seal refused: wrong challenge or already sealed")
        self._sealed = hashlib.sha256(record_bytes).digest()

    def expectation(self, *, checker_blob, custody_schema, now, max_age_seconds=MAX_AGE_SECONDS):
        """The values the session passes to Decide as its Expectation: this challenge's binding and observed
        context, plus the session's configured reviewed checker blob and custody schema."""
        o, b = self._observed, self._binding
        return {"installation": b["installation"], "realm": b["realm"], "restore_epoch": b["restore_epoch"],
                "product": o["product"], "version": o["version"], "server_uuid": o["server_uuid"],
                "endpoint": b["endpoint"], "custody_schema": custody_schema, "character_schema": b["character_schema"],
                "checker_blob": checker_blob, "partial_revokes": o["partial_revokes"],
                "lower_case_table_names": o["lower_case_table_names"], "principal": o["current_user"],
                "active_role_none": o["current_role"] == "NONE", "startup_nonce": self.nonce, "now": now,
                "max_age_seconds": max_age_seconds}

    def accept(self, delivery):
        """The record dict, at most once. Any failure consumes the challenge as well."""
        if self._accepted:
            raise Rejected("challenge already consumed")
        self._accepted = True
        if not isinstance(delivery, Delivery) or delivery.nonce != self.nonce:
            raise Rejected("delivery is not for this challenge")
        if self._sealed is None or hashlib.sha256(delivery.record_bytes).digest() != self._sealed:
            raise Rejected("delivery does not match the sealed record")
        record = json.loads(delivery.record_bytes)
        if _canonical(record) != delivery.record_bytes:
            raise Rejected("delivery is not canonical")
        o, b = self._observed, self._binding
        expected = {"installation": b["installation"], "realm": b["realm"], "restore_epoch": b["restore_epoch"],
                    "endpoint": b["endpoint"], "character_schema": b["character_schema"], "product": o["product"],
                    "version": o["version"], "server_uuid": o["server_uuid"],
                    "partial_revokes": o["partial_revokes"], "lower_case_table_names": o["lower_case_table_names"],
                    "principal": o["current_user"], "startup_nonce": self.nonce}
        if any(record.get(k) != v for k, v in expected.items()) or o["current_role"] != "NONE":
            raise Rejected("record binding differs from this startup")
        return record


def audit(request, attestation, checker, *, collected_at):
    """Run the isolated audit for one request. Returns a Delivery, or raises Rejected."""
    if not isinstance(request, AuditRequest):
        raise Rejected("not an audit request")
    try:
        frozen = _canonical(attestation)                      # 1. freeze before anything reads it
    except (TypeError, ValueError):
        raise Rejected("attestation is not plain JSON data") from None
    facts = json.loads(frozen)
    o = request.observed
    profile = facts.get("profile") if isinstance(facts, dict) else None
    if not isinstance(profile, dict):
        raise Rejected("attestation profile missing")
    attested = {"product": profile.get("flavor"), "version": profile.get("version"),
                "partial_revokes": profile.get("partial_revokes"),
                "lower_case_table_names": profile.get("lower_case_table_names")}
    if any(attested[k] != o[k] for k in attested):            # 2. attested profile == observed profile
        raise Rejected("attested profile differs from the observed connection")
    if o["current_role"] != "NONE":
        raise Rejected("an active role is set on the audited connection")
    record = rec.emit(facts, checker, principal=o["current_user"], startup_nonce=request.nonce,
                      server_uuid=o["server_uuid"], collected_at=collected_at, **request.binding)
    if record is None:
        raise Rejected("record fields invalid (principal, profile, binding or attestation)")
    if record["security"] == "UNKNOWN":                       # 4. never deliver incomplete or unknown facts
        raise Rejected("grant facts incomplete or unknown")
    if record["attestation_digest"] != hashlib.sha256(frozen).hexdigest():
        raise Rejected("evaluated facts differ from the frozen attestation")
    record_bytes = _canonical(record)
    request.seal(record_bytes)                                # 5. once per challenge
    return Delivery(request.nonce, record_bytes)
