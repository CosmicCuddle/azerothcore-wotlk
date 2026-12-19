// CosmicCuddle: forward trust occurrence persistence candidate.
// No gameplay caller, authority grant or general-purpose SQL execution API.
// Requires trusted canonical start/completion proof from DEV-04, audited
// allocation domain, exact current scope and a protected publication boundary.
#pragma once
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace Acore::AltProgressionTrustedSave
{
    using U64=std::uint64_t;
    using U32=std::uint32_t;
    using U8=std::uint8_t;

    struct OccurrenceStart
    {
        U64 domain=0, realmRevision=0, startedAt=0;
        U32 policyVersion=0, eventId=0, route=0;
        U8 stage=0, kind=0; // schema kind: boss 0, quest 1
        std::string requestKey, canonicalStart;
    };
    struct OccurrenceCompletion
    {
        OccurrenceStart start;
        U64 sequence=0, completedAt=0;
        std::string exactProof;
    };
    struct Step
    {
        std::string precondition, statement, committedProof;
    };

    inline std::string Number(U64 n) { return std::to_string(n); }
    inline std::string Binary(std::string_view value)
    {
        static constexpr char digits[]="0123456789ABCDEF";
        std::string out="X'";
        out.reserve(3+value.size()*2);
        for (unsigned char c:value)
        {
            out.push_back(digits[c>>4]); out.push_back(digits[c&15]);
        }
        out.push_back('\'');
        return out;
    }
    inline bool Valid(OccurrenceStart const& s)
    {
        // Shape only. Does NOT establish canonical mapping or fresh start.
        return s.domain && s.realmRevision && s.startedAt && s.policyVersion &&
            s.eventId && s.route && s.stage>=1 && s.stage<=18 && s.kind<=1 &&
            !s.requestKey.empty() && s.requestKey.size()<=128 &&
            !s.canonicalStart.empty() && s.canonicalStart.size()<=1024;
    }
    inline std::string Realm(OccurrenceStart const& s)
    {
        return "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=0 AND scope_id=1"
            " AND account_id=0 AND state=1 AND allocation_domain="+Number(s.domain)+
            " AND revision="+Number(s.realmRevision)+")";
    }
    inline std::string ExactStart(OccurrenceStart const& s)
    {
        // Unqualified columns deliberately refer only to the occurrence row.
        return "allocation_domain="+Number(s.domain)+
            " AND BINARY request_key="+Binary(s.requestKey)+
            " AND policy_version="+Number(s.policyVersion)+
            " AND stage="+Number(s.stage)+" AND event_kind="+Number(s.kind)+
            " AND event_id="+Number(s.eventId)+" AND canonical_route="+Number(s.route)+
            " AND BINARY canonical_start="+Binary(s.canonicalStart)+
            " AND realm_revision="+Number(s.realmRevision)+
            " AND started_at="+Number(s.startedAt);
    }
    inline std::string Started()
    {
        return " AND state=0 AND revision=1 AND terminal_at IS NULL"
            " AND completion_proof IS NULL AND invalidate_audit IS NULL";
    }
    inline std::string Exists(std::string const& where)
    {
        return "EXISTS (SELECT 1 FROM ip_alt_trusted_occurrence WHERE "+where+")";
    }
    inline std::string Collision(OccurrenceStart const& s)
    {
        return "NOT "+Exists("allocation_domain="+Number(s.domain)+
            " AND (BINARY request_key="+Binary(s.requestKey)+
            " OR (policy_version="+Number(s.policyVersion)+
            " AND stage="+Number(s.stage)+" AND event_kind="+Number(s.kind)+
            " AND event_id="+Number(s.eventId)+" AND canonical_route="+Number(s.route)+
            " AND BINARY canonical_start="+Binary(s.canonicalStart)+"))");
    }

    // Database allocates sequence once. Request key is an exact durable
    // allocation lookup identity supplied by a future trusted producer, not
    // a client nonce, timestamp or GUID. No sequence is chosen in memory.
    // A failed/uncertain acknowledgement must stop; inspect exact existing
    // identity using the lookup below, never issue another allocation.
    inline std::optional<Step> BuildOccurrenceAllocation(OccurrenceStart const& s)
    {
        if (!Valid(s)) return std::nullopt;
        auto pre=Realm(s)+" AND "+Collision(s);
        // Force CHECK violation on a stale in-transaction gate/preimage,
        // rather than silently doing nothing and allowing a partial effect.
        auto statement="INSERT INTO ip_alt_trusted_occurrence"
            "(allocation_domain,request_key,policy_version,stage,event_kind,event_id,canonical_route,"
            "canonical_start,realm_revision,started_at,state,revision)"
            " SELECT CASE WHEN ("+pre+") THEN "+Number(s.domain)+" ELSE 0 END,"+
            Binary(s.requestKey)+","+Number(s.policyVersion)+","+Number(s.stage)+","+
            Number(s.kind)+","+Number(s.eventId)+","+Number(s.route)+","+
            Binary(s.canonicalStart)+","+Number(s.realmRevision)+","+Number(s.startedAt)+",0,1";
        return Step{pre,statement,Realm(s)+" AND "+Exists(ExactStart(s)+Started()+" AND sequence_id>0")};
    }
    inline std::optional<std::string> LookupAllocatedOccurrence(OccurrenceStart const& s)
    {
        if (!Valid(s)) return std::nullopt;
        // Caller must require exactly one positive ID and verify proof under
        // the submission gate before use; lookup is not authorization.
        return "SELECT sequence_id FROM ip_alt_trusted_occurrence WHERE "+
            ExactStart(s)+Started()+" AND sequence_id>0 AND "+Realm(s);
    }

    // Completed occurrence still grants NO individual earned authority.
    // Recipient credit/settlement and marker/source proof are a separate
    // atomic transaction. No proof may be fabricated from acceptance facts.
    inline std::optional<Step> BuildOccurrenceCompletion(OccurrenceCompletion const& c)
    {
        auto const& s=c.start;
        if (!Valid(s) || !c.sequence || c.completedAt<s.startedAt ||
            c.exactProof.empty() || c.exactProof.size()>2048) return std::nullopt;
        auto where="sequence_id="+Number(c.sequence)+" AND "+ExactStart(s);
        auto pre=Realm(s)+" AND "+Exists(where+Started());
        // One conditional mutation. No other effects in this transaction.
        // On stale preimage no row can change, including when outer check is
        // deliberately bypassed by the isolated failure-injection test.
        auto statement="UPDATE ip_alt_trusted_occurrence SET state=1,revision=2,terminal_at="+
            Number(c.completedAt)+",completion_proof="+Binary(c.exactProof)+
            " WHERE "+where+Started()+" AND "+Realm(s);
        auto post=Realm(s)+" AND "+Exists(where+" AND state=1 AND revision=2 AND terminal_at="+
            Number(c.completedAt)+" AND BINARY completion_proof="+Binary(c.exactProof)+
            " AND invalidate_audit IS NULL");
        return Step{pre,statement,post};
    }

    struct RecipientStart
    {
        OccurrenceStart occurrence;
        U64 sequence=0, generation=0, generationRevision=0, commissionedAt=0;
        U64 epoch=0, accountRevision=0, characterRevision=0, startedAt=0;
        U32 guid=0, account=0, baselineVersion=0;
        std::string baseline, commissionAudit, freshStart;
    };
    struct RecipientCredit
    {
        RecipientStart start;
        OccurrenceCompletion completed;
        U64 attempt=0, creditedAt=0;
        std::string exactCredit;
    };
    inline bool Valid(RecipientStart const& s)
    {
        return Valid(s.occurrence) && s.sequence && s.generation && s.generationRevision &&
            s.commissionedAt && s.epoch && s.accountRevision && s.characterRevision &&
            s.startedAt>=s.commissionedAt && s.startedAt>=s.occurrence.startedAt &&
            s.guid && s.account && s.baselineVersion &&
            !s.baseline.empty() && s.baseline.size()<=2048 &&
            !s.commissionAudit.empty() && s.commissionAudit.size()<=128 &&
            !s.freshStart.empty() && s.freshStart.size()<=2048;
    }
    inline std::string RecipientGate(RecipientStart const& s)
    {
        return Realm(s.occurrence)+
            " AND EXISTS (SELECT 1 FROM characters WHERE guid="+Number(s.guid)+
            " AND account="+Number(s.account)+" AND deleteDate IS NULL)"+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=1 AND scope_id="+
            Number(s.account)+" AND account_id="+Number(s.account)+" AND state=1 AND revision="+
            Number(s.accountRevision)+")"+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id="+
            Number(s.guid)+" AND account_id="+Number(s.account)+" AND state=1 AND revision="+
            Number(s.characterRevision)+")"+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE generation="+Number(s.generation)+
            " AND character_guid="+Number(s.guid)+" AND account_id="+Number(s.account)+
            " AND policy_version="+Number(s.occurrence.policyVersion)+" AND baseline_version="+
            Number(s.baselineVersion)+" AND BINARY baseline="+Binary(s.baseline)+
            " AND BINARY commission_audit="+Binary(s.commissionAudit)+" AND commissioned_at="+
            Number(s.commissionedAt)+" AND state=1 AND revision="+Number(s.generationRevision)+
            " AND suspended_at IS NULL AND suspend_audit IS NULL AND closed_at IS NULL AND close_audit IS NULL)";
    }
    inline std::string RecipientIdentity(RecipientStart const& s)
    {
        return "allocation_domain="+Number(s.occurrence.domain)+" AND occurrence_sequence="+
            Number(s.sequence)+" AND character_guid="+Number(s.guid);
    }
    inline std::string ExactRecipientStart(RecipientStart const& s)
    {
        auto const& o=s.occurrence;
        return RecipientIdentity(s)+" AND account_id="+Number(s.account)+
            " AND generation="+Number(s.generation)+" AND policy_version="+Number(o.policyVersion)+
            " AND stage="+Number(o.stage)+" AND event_kind="+Number(o.kind)+" AND event_id="+Number(o.eventId)+
            " AND preparation_epoch="+Number(s.epoch)+" AND generation_revision="+Number(s.generationRevision)+
            " AND realm_revision="+Number(o.realmRevision)+" AND account_revision="+Number(s.accountRevision)+
            " AND character_revision="+Number(s.characterRevision)+" AND BINARY fresh_start="+Binary(s.freshStart)+
            " AND started_at="+Number(s.startedAt);
    }
    inline std::string RecipientStarted()
    {
        return " AND state=0 AND revision=1 AND credit_proof IS NULL AND credited_at IS NULL"
            " AND terminal_at IS NULL AND invalidate_audit IS NULL";
    }
    inline std::string AttemptExists(std::string const& where)
    {
        return "EXISTS (SELECT 1 FROM ip_alt_trusted_attempt WHERE "+where+")";
    }
    inline std::optional<Step> BuildRecipientAllocation(RecipientStart const& s)
    {
        if (!Valid(s)) return std::nullopt;
        auto const& o=s.occurrence;
        auto gate=RecipientGate(s)+" AND "+Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(o)+Started());
        auto pre=gate+" AND NOT "+AttemptExists(RecipientIdentity(s));
        // The CHECK on preparation_epoch forces a stale in-transaction
        // insert to fail. Still only a pending attempt, never authority.
        auto statement="INSERT INTO ip_alt_trusted_attempt"
            "(character_guid,account_id,generation,policy_version,allocation_domain,occurrence_sequence,"
            "stage,event_kind,event_id,preparation_epoch,generation_revision,realm_revision,"
            "account_revision,character_revision,fresh_start,started_at,state,revision) SELECT "+
            Number(s.guid)+","+Number(s.account)+","+Number(s.generation)+","+Number(o.policyVersion)+","+
            Number(o.domain)+","+Number(s.sequence)+","+Number(o.stage)+","+Number(o.kind)+","+Number(o.eventId)+
            ",CASE WHEN ("+pre+") THEN "+Number(s.epoch)+" ELSE 0 END,"+Number(s.generationRevision)+","+
            Number(o.realmRevision)+","+Number(s.accountRevision)+","+Number(s.characterRevision)+","+
            Binary(s.freshStart)+","+Number(s.startedAt)+",0,1";
        return Step{pre,statement,gate+" AND "+AttemptExists(ExactRecipientStart(s)+RecipientStarted()+" AND attempt_id>0")};
    }
    inline std::optional<std::string> LookupAllocatedRecipient(RecipientStart const& s)
    {
        if (!Valid(s)) return std::nullopt;
        return "SELECT attempt_id FROM ip_alt_trusted_attempt WHERE "+ExactRecipientStart(s)+RecipientStarted()+
            " AND attempt_id>0 AND "+RecipientGate(s)+" AND "+
            Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(s.occurrence)+Started());
    }
    inline std::optional<Step> BuildRecipientCredit(RecipientCredit const& c)
    {
        auto const& s=c.start; auto const& o=c.completed;
        if (!Valid(s) || !Valid(o.start) || s.sequence!=o.sequence || !c.attempt ||
            ExactStart(s.occurrence)!=ExactStart(o.start) || o.completedAt<s.startedAt ||
            c.creditedAt<o.completedAt || o.exactProof.empty() || o.exactProof.size()>2048 ||
            c.exactCredit.empty() || c.exactCredit.size()>2048) return std::nullopt;
        auto gate=RecipientGate(s)+" AND "+Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(o.start)+
            " AND state=1 AND revision=2 AND terminal_at="+Number(o.completedAt)+
            " AND BINARY completion_proof="+Binary(o.exactProof)+" AND invalidate_audit IS NULL");
        auto where="attempt_id="+Number(c.attempt)+" AND "+ExactRecipientStart(s);
        auto pre=gate+" AND "+AttemptExists(where+RecipientStarted());
        auto statement="UPDATE ip_alt_trusted_attempt SET state=1,revision=2,credit_proof="+Binary(c.exactCredit)+
            ",credited_at="+Number(c.creditedAt)+" WHERE "+where+RecipientStarted()+" AND "+gate;
        auto post=gate+" AND "+AttemptExists(where+" AND state=1 AND revision=2 AND BINARY credit_proof="+
            Binary(c.exactCredit)+" AND credited_at="+Number(c.creditedAt)+
            " AND terminal_at IS NULL AND invalidate_audit IS NULL");
        return Step{pre,statement,post};
    }
    // The live caller must additionally prove the current in-memory
    // preparation token under the submission gate; matching the persisted
    // epoch field alone is not ownership. These builders are not wired to
    // gameplay and cannot settle or certify an event.
}
