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
}
