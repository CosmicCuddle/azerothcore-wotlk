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
    re-read the context on the same connection
    record = challenge.accept(delivery, reobserved) ◄─ (delivery: immutable canonical record bytes)

Request identity: only Challenge.request() can create an AuditRequest (direct construction is refused), it does so
once, and the challenge seals only for that exact object, not for any request naming the same challenge.

Serialization: request(), the seal and accept() each take the challenge's lock, so under contention exactly one of
each wins. The native session must keep the same single-owner order (issue -> request -> seal -> accept).

Frozen vs fresh context: the challenge freezes the context the session observed at issue. accept() takes the
session's FRESH re-read of that context on its authenticated connection, taken just before the snapshot, and
rejects any difference. Equal reads do not prove nothing changed in between.

accept() succeeds at most once per challenge. It rejects a delivery for another challenge, bytes that don't match the
sealed hash (mutation), a second delivery or a second accept (replay), and any record whose bindings differ from the
challenge's own scope and observed context. The record it returns is the format-2 dict that the session turns into
PB59GrantEvidence.h::Record and passes to Decide together with its Expectation (which the same challenge provides).

Trust boundary (reference-model contract hardening, not a claim of hostile in-process security):
- this is in-process capability discipline, not cryptography; there is no signing and no key;
- code in the same process can still reach private members (for example _ISSUE); the model documents the contract the
  native session must keep, it does not defend against hostile code inside the process;
- whoever holds an AuditRequest can seal one record for that challenge, so the audit code that receives it is
  trusted as much as the startup session itself;
- the facts are as trustworthy as the authenticated connection (U1-U5) the audit read them on;
- across a process or storage boundary none of this holds, and authenticity would need an owner-approved mechanism.

Grant-change window: grants can change between the audit's reads and the startup snapshot. This protocol bounds that
window to one startup (one nonce, at most 15 minutes) but does not close it, and using the same connection does not
close it either: a concurrent administrative GRANT, REVOKE or role change by another account is invisible to it.
NATIVE ACCEPTANCE PRECONDITION: no administrative grant or role change between issue and the snapshot. Closing
the window requires either running the audit and the snapshot synchronized on the same connection with no admin
change in between, or exclusive control of grant changes (no account able to GRANT, REVOKE or alter roles while
custody is live). Both are deployment decisions.
"""
import hashlib
import json
import secrets
import threading

import grant_evidence_record as rec

MAX_AGE_SECONDS = 15 * 60


class Rejected(Exception):
    """A typed refusal. The message is fixed text; it never echoes input values."""


def _canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False).encode("ascii")


_ISSUE = object()   # module-private: only Challenge.request() can construct an AuditRequest


class AuditRequest:
    """The one-shot capability the startup hands to the isolated audit. Only Challenge.request() creates one, and a
    challenge seals only for the exact request object it issued."""

    def __init__(self, challenge, token=None):
        if token is not _ISSUE:
            raise Rejected("audit requests are issued only by Challenge.request()")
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
        self._issued = None          # the one AuditRequest object this challenge issued
        self._sealed = None
        self._accepted = False
        # Serialization: issuance, sealing and consumption each take this lock, so concurrent callers see exactly one
        # request, at most one seal and at most one accept. The native session must keep the same ordering
        # (request -> seal -> accept) under its own single-owner discipline; this lock models it, it is not a claim
        # of safety against hostile code in the same process.
        self._lock = threading.Lock()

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
        with self._lock:
            if self._issued is not None:
                raise Rejected("audit request already issued for this startup")
            self._issued = AuditRequest(self, _ISSUE)
            return self._issued

    def _seal(self, request, record_bytes):
        with self._lock:
            if self._issued is None or request is not self._issued or self._sealed is not None or self._accepted:
                raise Rejected("seal refused: not this challenge's issued request, or already sealed")
            self._sealed = hashlib.sha256(record_bytes).digest()

    @property
    def observed_context(self):
        """A copy of the context frozen at issue (never the live connection)."""
        return dict(self._observed)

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

    def accept(self, delivery, reobserved):
        """The record dict, at most once. Any failure consumes the challenge as well.

        `reobserved` is the session's FRESH re-read of the same context on its authenticated connection, taken just
        before the snapshot. The challenge's context is frozen at issue; any difference between the two (a changed
        server, build, profile, CURRENT_USER or an active role) rejects. Matching values do not prove nothing
        changed in between: a concurrent administrative grant change is invisible to both reads, so native
        acceptance additionally requires the documented no-admin-change precondition."""
        with self._lock:
            if self._accepted:
                raise Rejected("challenge already consumed")
            self._accepted = True
            sealed = self._sealed
        if not (isinstance(reobserved, dict) and set(reobserved) == set(self.OBSERVED)):
            raise Rejected("fresh re-observation incomplete")
        if any(reobserved[k] != self._observed[k] for k in self.OBSERVED):
            raise Rejected("connection context changed since the challenge was issued")
        if not isinstance(delivery, Delivery) or delivery.nonce != self.nonce:
            raise Rejected("delivery is not for this challenge")
        if sealed is None or hashlib.sha256(delivery.record_bytes).digest() != sealed:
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
