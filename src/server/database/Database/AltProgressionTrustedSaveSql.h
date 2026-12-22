// CosmicCuddle: forward trust occurrence persistence candidate.
// No gameplay caller, authority grant or general-purpose SQL execution API.
// Requires trusted canonical start/completion proof from DEV-04, audited
// allocation domain, exact current scope and a protected publication boundary.
#pragma once
#include "AltProgressionNokhorRouteRead.h"
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
        // Present on the native candidate only. Existing synthetic SQL
        // fixtures intentionally test persistence without source attestation.
        std::optional<IndividualProgressionNokhorRouteRead::GiverBinding> nokhorGiver{};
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
    inline std::string RecipientIdentity(RecipientStart const& s,std::string const& sequence)
    {
        return "allocation_domain="+Number(s.occurrence.domain)+" AND occurrence_sequence="+
            sequence+" AND character_guid="+Number(s.guid);
    }
    inline std::string RecipientIdentity(RecipientStart const& s)
    {
        return RecipientIdentity(s,Number(s.sequence));
    }
    inline std::string ExactRecipientStart(RecipientStart const& s,std::string const& sequence)
    {
        auto const& o=s.occurrence;
        return RecipientIdentity(s,sequence)+" AND account_id="+Number(s.account)+
            " AND generation="+Number(s.generation)+" AND policy_version="+Number(o.policyVersion)+
            " AND stage="+Number(o.stage)+" AND event_kind="+Number(o.kind)+" AND event_id="+Number(o.eventId)+
            " AND preparation_epoch="+Number(s.epoch)+" AND generation_revision="+Number(s.generationRevision)+
            " AND realm_revision="+Number(o.realmRevision)+" AND account_revision="+Number(s.accountRevision)+
            " AND character_revision="+Number(s.characterRevision)+" AND BINARY fresh_start="+Binary(s.freshStart)+
            " AND started_at="+Number(s.startedAt);
    }
    inline std::string ExactRecipientStart(RecipientStart const& s)
    {
        return ExactRecipientStart(s,Number(s.sequence));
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
    inline std::optional<Step> BuildRecipientAllocation(RecipientStart const& s,bool attachedRegistration=false)
    {
        if (!Valid(s)) return std::nullopt;
        auto const& o=s.occurrence;
        auto gate=RecipientGate(s)+" AND "+Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(o)+Started());
        if (attachedRegistration)
            gate+=" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(s.guid)+")";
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
    struct RegisteredCompletionRecipient
    {
        RecipientStart start;
        U64 attempt=0;
    };
    struct RegisteredOccurrenceCompletion
    {
        OccurrenceCompletion completed;
        std::vector<RegisteredCompletionRecipient> recipients;
    };
    // Exact durable registration partition, NOT native participation or
    // completion attestation. Include all original recipients, including
    // those who left; individual terminal credit is determined separately.
    inline std::optional<Step> BuildRegisteredOccurrenceCompletion(RegisteredOccurrenceCompletion const& x)
    {
        auto const& c=x.completed; auto const& s=c.start;
        if (!BuildOccurrenceCompletion(c) || x.recipients.empty() ||
            x.recipients.size()>40 || (s.kind==1 && x.recipients.size()!=1)) return std::nullopt;
        auto scope="allocation_domain="+Number(s.domain)+" AND occurrence_sequence="+Number(c.sequence);
        auto gate=Realm(s)+" AND (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+
            scope+")="+Number(x.recipients.size());
        std::vector<U64> attempts;
        std::vector<U32> owners;
        for (auto const& r:x.recipients)
        {
            auto const& p=r.start;
            if (!Valid(p) || !r.attempt || p.sequence!=c.sequence ||
                ExactStart(p.occurrence)!=ExactStart(s) || c.completedAt<p.startedAt) return std::nullopt;
            for (auto id:attempts) if (id==r.attempt) return std::nullopt;
            for (auto id:owners) if (id==p.guid) return std::nullopt;
            attempts.push_back(r.attempt); owners.push_back(p.guid);
            gate+=" AND "+RecipientGate(p)+" AND "+AttemptExists("attempt_id="+Number(r.attempt)+
                " AND "+ExactRecipientStart(p)+RecipientStarted())+
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(p.guid)+")";
        }
        auto identity="sequence_id="+Number(c.sequence)+" AND "+ExactStart(s);
        auto pre=gate+" AND "+Exists(identity+Started());
        auto statement="UPDATE ip_alt_trusted_occurrence SET state=1,revision=2,terminal_at="+
            Number(c.completedAt)+",completion_proof="+Binary(c.exactProof)+
            " WHERE "+identity+Started()+" AND "+gate;
        auto post=gate+" AND "+Exists(identity+" AND state=1 AND revision=2 AND terminal_at="+
            Number(c.completedAt)+" AND BINARY completion_proof="+Binary(c.exactProof)+" AND invalidate_audit IS NULL");
        return Step{pre,statement,post};
    }

    // Read-only inspection of the ORIGINAL registration identity after
    // a lost acknowledgement. No result authorises retry, credit, a new
    // allocation, admission, clearing a hold, or renewed trust.
    enum class RegistrationInspection : U8
    {
        Unavailable, Missing, Conflicting, ExactPending, ExactNonCurrent
    };
    struct RegistrationReadback
    {
        RegistrationInspection state=RegistrationInspection::Unavailable;
        U64 attempt=0;
    };

    inline std::optional<std::string> InspectRecipientRegistrationSql(RecipientStart const& s)
    {
        if (!Valid(s)) return std::nullopt;
        auto const& o=s.occurrence;
        auto occurrence="sequence_id="+Number(s.sequence)+" AND "+ExactStart(o);
        // Baseline and commission audit are immutable generation inputs,
        // not stored again in the attempt. Verify them even after closure.
        auto generation="EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE generation="+
            Number(s.generation)+" AND character_guid="+Number(s.guid)+" AND account_id="+
            Number(s.account)+" AND policy_version="+Number(o.policyVersion)+" AND baseline_version="+
            Number(s.baselineVersion)+" AND BINARY baseline="+Binary(s.baseline)+
            " AND BINARY commission_audit="+Binary(s.commissionAudit)+" AND commissioned_at="+
            Number(s.commissionedAt)+")";
        auto exact="("+ExactRecipientStart(s)+" AND "+Exists(occurrence)+" AND "+generation+")";
        auto pending="("+exact+RecipientStarted()+" AND "+Exists(occurrence+Started())+
            " AND "+RecipientGate(s)+
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(s.guid)+"))";
        return "SELECT COUNT(*),COALESCE(MAX(CASE WHEN "+exact+" THEN attempt_id ELSE 0 END),0),"
            "COALESCE(MAX(CASE WHEN "+pending+" THEN attempt_id ELSE 0 END),0)"
            " FROM ip_alt_trusted_attempt WHERE "+RecipientIdentity(s);
    }

    // One statement distinguishes an unavailable read from a verified
    // missing identity. ExactPending describes persisted rows only; it
    // does not attest to an attached owner or an eligible native event.
    template<class Query> RegistrationReadback InspectRecipientRegistration(Query&& query,RecipientStart const& s)
    {
        auto sql=InspectRecipientRegistrationSql(s);
        if (!sql) return {};
        auto row=query(*sql);
        if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=3) return {};
        auto* fields=row->Fetch();
        if (!fields || fields[0].IsNull() || fields[1].IsNull() || fields[2].IsNull()) return {};
        auto count=fields[0].template Get<U64>(), exact=fields[1].template Get<U64>(),
            pending=fields[2].template Get<U64>();
        if (count>1 || (pending && pending!=exact) || (!count && (exact || pending))) return {};
        if (!count) return {RegistrationInspection::Missing,0};
        if (!exact) return {RegistrationInspection::Conflicting,0};
        return {pending?RegistrationInspection::ExactPending:RegistrationInspection::ExactNonCurrent,exact};
    }

    inline std::optional<Step> BuildRecipientCredit(RecipientCredit const& c,bool attachedCredit=false)
    {
        auto const& s=c.start; auto const& o=c.completed;
        if (!Valid(s) || !Valid(o.start) || s.sequence!=o.sequence || !c.attempt ||
            ExactStart(s.occurrence)!=ExactStart(o.start) || o.completedAt<s.startedAt ||
            c.creditedAt<o.completedAt || o.exactProof.empty() || o.exactProof.size()>2048 ||
            c.exactCredit.empty() || c.exactCredit.size()>2048) return std::nullopt;
        auto gate=RecipientGate(s)+" AND "+Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(o.start)+
            " AND state=1 AND revision=2 AND terminal_at="+Number(o.completedAt)+
            " AND BINARY completion_proof="+Binary(o.exactProof)+" AND invalidate_audit IS NULL");
        if (attachedCredit)
            gate+=" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(s.guid)+")";
        auto where="attempt_id="+Number(c.attempt)+" AND "+ExactRecipientStart(s);
        auto pre=gate+" AND "+AttemptExists(where+RecipientStarted());
        auto statement="UPDATE ip_alt_trusted_attempt SET state=1,revision=2,credit_proof="+Binary(c.exactCredit)+
            ",credited_at="+Number(c.creditedAt)+" WHERE "+where+RecipientStarted()+" AND "+gate;
        auto post=gate+" AND "+AttemptExists(where+" AND state=1 AND revision=2 AND BINARY credit_proof="+
            Binary(c.exactCredit)+" AND credited_at="+Number(c.creditedAt)+
            " AND terminal_at IS NULL AND invalidate_audit IS NULL");
        return Step{pre,statement,post};
    }

    struct Settlement
    {
        RecipientCredit credit;
        U64 naturalRevision=0, previousHeadRevision=0, settledAt=0;
        U8 previousEvents=0; // 0 with no head, otherwise exact contiguous count
    };
    struct SettlementPlan
    {
        std::string precondition, committedProof;
        std::vector<std::string> statements;
    };

    // A quest starts with exactly one attached original recipient. Allocate
    // both rows atomically; no ownerless occurrence or later registration.
    // sequence==0 means the server has not yet allocated a sequence.
    // No native provenance attestation is inferred from these SQL shapes.
    // One exact typed payload/identity is used by intent preparation,
    // the mandatory in-transaction effect assertion, and finalization.
    inline std::optional<std::string> NokhorIntentPayload(RecipientStart const& s)
    {
        auto const& o=s.occurrence;
        std::string payload="IPAI1";
        auto field=[&](std::string_view bytes)
        { payload+=Number(bytes.size()); payload+=':'; payload.append(bytes); };
        auto number=[&](U64 n){field(Number(n));};
        for (auto n:{o.domain,o.realmRevision,o.startedAt,U64(o.policyVersion),U64(o.eventId),
            U64(o.route),U64(o.stage),U64(o.kind)}) number(n);
        field(o.requestKey); field(o.canonicalStart);
        for (auto n:{s.generation,s.generationRevision,s.commissionedAt,s.epoch,s.accountRevision,
            s.characterRevision,s.startedAt,U64(s.guid),U64(s.account),U64(s.baselineVersion)}) number(n);
        field(s.baseline); field(s.commissionAudit); field(s.freshStart);
        if (payload.size()>16384) return std::nullopt;
        return payload;
    }
    inline std::optional<std::string> NokhorIntentIdentity(RecipientStart const& s)
    {
        auto payload=NokhorIntentPayload(s);
        if (!payload) return std::nullopt;
        auto const& o=s.occurrence;
        auto key="allocation_domain="+Number(o.domain)+" AND BINARY request_key="+Binary(o.requestKey);
        auto exact=key+" AND character_guid="+Number(s.guid)+" AND account_id="+Number(s.account)+
            " AND preparation_epoch="+Number(s.epoch)+" AND BINARY canonical_start="+Binary(o.canonicalStart)+
            " AND BINARY intent_payload="+Binary(*payload);
        return exact;
    }
    inline std::optional<std::string> NokhorPendingIntent(RecipientStart const& s)
    {
        auto exact=NokhorIntentIdentity(s);
        if (!exact) return std::nullopt;
        return "EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE "+*exact+
            " AND state=0 AND occurrence_sequence IS NULL AND attempt_id IS NULL)";
    }

    // Prospective retry identity, not a native acceptance or authority proof.
    // A new key requires a newly observed acceptance AND exact uncredited
    // terminal predecessor history. No time, GUID or process-local nonce.
     inline bool Valid(NokhorRetryCursor const& c)
    {
        return c.domain && c.generation && c.guid && c.account &&
            ((c.count==0)==(c.lastSequence==0)) && ((c.count==0)==(c.lastTerminal==0)) && c.count<=c.lastSequence;
    }
    inline bool MatchesNokhorPreAcceptCursor(IndividualProgressionNokhorRouteRead::PreAccept const& p)
    {
        if (!p.retryCursor || !Valid(*p.retryCursor)) return false;
        auto const& c=*p.retryCursor;
        return c.domain==p.domain && c.generation==p.route.generation &&
            c.guid==p.route.guid && c.account==p.route.account;
    }
    inline std::string NokhorHistoryFrom(NokhorRetryCursor const& c)
    {
        return " FROM ip_alt_trusted_attempt a"
            " LEFT JOIN ip_alt_trusted_occurrence o ON o.allocation_domain=a.allocation_domain"
            " AND o.sequence_id=a.occurrence_sequence"
            " LEFT JOIN ip_alt_allocation_intent i ON i.allocation_domain=o.allocation_domain"
            " AND BINARY i.request_key=BINARY o.request_key"
            " WHERE a.character_guid="+Number(c.guid)+" AND a.generation="+Number(c.generation)+
            " AND a.event_kind=1 AND a.event_id=108744";
    }
    inline std::string NokhorHistorySafe(NokhorRetryCursor const& c)
    {
        return "a.account_id="+Number(c.account)+" AND a.allocation_domain="+Number(c.domain)+
            " AND a.policy_version=1 AND a.stage=5 AND a.state=3 AND a.revision=2"
            " AND a.credit_proof IS NULL AND a.credited_at IS NULL"
            " AND a.terminal_at IS NOT NULL AND a.invalidate_audit IS NOT NULL"
            " AND o.policy_version=1 AND o.stage=5 AND o.event_kind=1 AND o.event_id=108744 AND o.canonical_route=108744"
            " AND o.state=2 AND o.revision=2 AND o.completion_proof IS NULL"
            " AND o.terminal_at=a.terminal_at AND BINARY o.invalidate_audit=BINARY a.invalidate_audit"
            " AND o.realm_revision=a.realm_revision AND o.started_at<=a.started_at"
            " AND (SELECT COUNT(*) FROM ip_alt_trusted_attempt sole WHERE sole.allocation_domain=a.allocation_domain"
            " AND sole.occurrence_sequence=a.occurrence_sequence)=1"
            " AND i.state=1 AND i.occurrence_sequence=a.occurrence_sequence AND i.attempt_id=a.attempt_id"
            " AND i.character_guid=a.character_guid AND i.account_id=a.account_id"
            " AND i.preparation_epoch=a.preparation_epoch AND BINARY i.canonical_start=BINARY o.canonical_start";
    }
    inline std::string NokhorSafeCount(NokhorRetryCursor const& c)
    {
        return "COALESCE(SUM(CASE WHEN ("+NokhorHistorySafe(c)+") THEN 1 ELSE 0 END),0)";
    }
    template<class Query> std::optional<NokhorRetryCursor> CaptureNokhorRetryCursor(
        Query&& query,U64 domain,U64 generation,U32 guid,U32 account)
    {
        NokhorRetryCursor c{domain,generation,0,0,0,guid,account};
        if (!Valid(c)) return std::nullopt;
        auto row=query("SELECT COUNT(*),COALESCE(MAX(a.occurrence_sequence),0),COALESCE(MAX(a.terminal_at),0),"+
            NokhorSafeCount(c)+NokhorHistoryFrom(c));
        if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=4) return std::nullopt;
        auto* f=row->Fetch();
        if (!f || f[0].IsNull() || f[1].IsNull() || f[2].IsNull() || f[3].IsNull()) return std::nullopt;
        c.count=f[0].template Get<U64>(); c.lastSequence=f[1].template Get<U64>();
        c.lastTerminal=f[2].template Get<U64>();
        if (!Valid(c) || c.count!=f[3].template Get<U64>()) return std::nullopt;
        return c;
    }
    inline std::optional<std::string> ExactNokhorRetryCursor(NokhorRetryCursor const& c)
    {
        if (!Valid(c)) return std::nullopt;
        return "EXISTS (SELECT COUNT(*)"+NokhorHistoryFrom(c)+" HAVING COUNT(*)="+Number(c.count)+
            " AND COALESCE(MAX(a.occurrence_sequence),0)="+Number(c.lastSequence)+
            " AND COALESCE(MAX(a.terminal_at),0)="+Number(c.lastTerminal)+
            " AND "+NokhorSafeCount(c)+"="+Number(c.count)+")";
    }
    inline constexpr std::string_view NokhorRequestPrefix="IPNQ1:";
    inline std::optional<std::string> NokhorRequestKey(NokhorRetryCursor const& c)
    {
        if (!Valid(c)) return std::nullopt;
        return std::string(NokhorRequestPrefix)+Number(c.domain)+":"+Number(c.generation)+":"+Number(c.lastSequence);
    }
    inline bool BindNokhorRetryIdentity(RecipientStart& s,NokhorRetryCursor const& c)
    {
        auto key=NokhorRequestKey(c);
        if (!key || s.sequence || s.occurrence.domain!=c.domain || s.generation!=c.generation ||
            s.guid!=c.guid || s.account!=c.account || s.occurrence.policyVersion!=1 ||
            s.occurrence.eventId!=108744 || s.occurrence.stage!=5 || s.occurrence.kind!=1 ||
            s.occurrence.startedAt<c.lastTerminal || s.startedAt<s.occurrence.startedAt ||
            s.freshStart.empty() || s.freshStart.size()>900)
            return false;
        // Candidate versioned quest-template route discriminator, not an
        // installed-world manifest or permission to enable certification.
        s.occurrence.route=108744;
        s.occurrence.requestKey=*key;
        s.occurrence.canonicalStart=*key+":"+s.freshStart;
        if (s.nokhorGiver)
        {
            auto const& g=*s.nokhorGiver;
            if (!IndividualProgressionNokhorRouteRead::ValidGiver(g)) return false;
            // Length-bind the binary route prefix; giver facts are exact
            // numeric fields, not an alternative request identity.
            s.occurrence.canonicalStart=*key+":"+Number(s.freshStart.size())+":"+s.freshStart+
                ":IPNG1:"+Number(g.runtimeGuid)+":"+Number(g.spawn)+":"+Number(g.entry)+":"+
                Number(g.originalEntry)+":"+Number(g.dataEntry)+":"+Number(g.map)+":"+
                Number(g.zone)+":"+Number(g.phase)+":"+Number(g.spawnMask)+":1:0";
        }
        return s.occurrence.canonicalStart.size()<=1024;
    }
    inline bool MatchesNokhorRetryIdentity(RecipientStart const& s,NokhorRetryCursor const& c)
    {
        auto expected=s;
        return BindNokhorRetryIdentity(expected,c) && expected.occurrence.route==s.occurrence.route &&
            expected.occurrence.requestKey==s.occurrence.requestKey &&
            expected.occurrence.canonicalStart==s.occurrence.canonicalStart;
    }

    inline std::optional<SettlementPlan> BuildQuestAllocation(RecipientStart const& request,
        IndividualProgressionNokhorRouteRead::Preimage const* nokhor=nullptr,bool requirePending=false,
        NokhorRetryCursor const* cursor=nullptr)
    {
        if (request.sequence || request.occurrence.kind!=1) return std::nullopt;
        // No unbound allocation of this route through the generic entry.
        // The existing fresh_start field stores the exact typed preimage.
        // No free-form SQL or separate authority store.
        namespace N=IndividualProgressionNokhorRouteRead;
        bool const isNokhor=request.occurrence.eventId==108744;
        if (isNokhor!=(nokhor!=nullptr) || (requirePending && !nokhor)) return std::nullopt;
        bool const reserved=request.occurrence.requestKey.compare(0,NokhorRequestPrefix.size(),NokhorRequestPrefix)==0;
        if (isNokhor!=(cursor!=nullptr) || reserved!=(cursor!=nullptr) ||
            (cursor && (!nokhor || !MatchesNokhorRetryIdentity(request,*cursor))))
            return std::nullopt;
        std::string retryGate;
        if (cursor)
        {
            auto exact=ExactNokhorRetryCursor(*cursor);
            if (!exact) return std::nullopt;
            retryGate=" AND "+*exact;
        }
        std::string routeGate;
        if (nokhor)
        {
            auto encoded=N::Encode(*nokhor);
            auto exact=N::Exact(*nokhor);
            if (request.occurrence.stage!=5 || nokhor->guid!=request.guid ||
                nokhor->account!=request.account || nokhor->generation!=request.generation ||
                !encoded || !exact || request.freshStart!=*encoded)
                return std::nullopt;
            routeGate=" AND "+*exact;
            if (requirePending)
            {
                auto pending=NokhorPendingIntent(request);
                if (!pending) return std::nullopt;
                routeGate+=" AND "+*pending;
            }
        }
        auto shape=request; shape.sequence=1; // validate shape, never persist this placeholder
        if (!Valid(shape)) return std::nullopt;
        auto const& o=request.occurrence;
        auto allocation=BuildOccurrenceAllocation(o);
        if (!allocation) return std::nullopt;
        auto gate=RecipientGate(request)+
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(request.guid)+")"+routeGate;
        auto occurrence=ExactStart(o)+Started()+" AND sequence_id>0";
        auto sequence="(SELECT sequence_id FROM ip_alt_trusted_occurrence WHERE "+occurrence+")";
        auto partition="allocation_domain="+Number(o.domain)+" AND occurrence_sequence="+sequence;
        auto before=gate+retryGate+" AND "+allocation->committedProof+
            " AND NOT "+AttemptExists(partition);
        auto insert="INSERT INTO ip_alt_trusted_attempt"
            "(character_guid,account_id,generation,policy_version,allocation_domain,occurrence_sequence,"
            "stage,event_kind,event_id,preparation_epoch,generation_revision,realm_revision,"
            "account_revision,character_revision,fresh_start,started_at,state,revision) SELECT "+
            Number(request.guid)+","+Number(request.account)+","+Number(request.generation)+","+Number(o.policyVersion)+","+
            Number(o.domain)+","+sequence+","+Number(o.stage)+","+Number(o.kind)+","+Number(o.eventId)+
            ",CASE WHEN ("+before+") THEN "+Number(request.epoch)+" ELSE 0 END,"+Number(request.generationRevision)+","+
            Number(o.realmRevision)+","+Number(request.accountRevision)+","+Number(request.characterRevision)+","+
            Binary(request.freshStart)+","+Number(request.startedAt)+",0,1";
        auto post=gate+" AND "+allocation->committedProof+
            " AND (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+partition+")=1 AND "+
            AttemptExists(ExactRecipientStart(request,sequence)+RecipientStarted()+" AND attempt_id>0");
        // The successful INSERT changes history, so cursor belongs in
        // the original precondition and mandatory effect guard, not postproof.
        return SettlementPlan{gate+retryGate+" AND "+allocation->precondition,post,{allocation->statement,insert}};
    }

    // Returned only from the original acknowledged allocation execution,
    // never reconstructed from an earlier lookup or successor attachment.
    struct QuestAllocationIdentity
    {
        U64 sequence=0,attempt=0;
    };
    inline std::optional<std::string> NokhorAllocationIdentitySql(RecipientStart const& request,
        IndividualProgressionNokhorRouteRead::Preimage const& route,NokhorRetryCursor const* cursor=nullptr)
    {
        auto plan=BuildQuestAllocation(request,&route,false,cursor);
        if (!plan) return std::nullopt;
        auto sequence="(SELECT sequence_id FROM ip_alt_trusted_occurrence WHERE "+
            ExactStart(request.occurrence)+Started()+" AND sequence_id>0)";
        auto attempt="(SELECT attempt_id FROM ip_alt_trusted_attempt WHERE "+
            ExactRecipientStart(request,sequence)+RecipientStarted()+" AND attempt_id>0)";
        return "SELECT "+sequence+","+attempt+" WHERE "+plan->committedProof;
    }

    // Exact encoding of the allocated shared occurrence, not recipient ID.
    // Canonical route/mapping still requires the reviewed producer.
    inline std::string EventKey(RecipientStart const& s)
    {
        std::string key="IPN1";
        auto append=[&](U64 n,unsigned bytes)
        {
            for (;bytes;--bytes)
                key.push_back(static_cast<char>((n>>(8*(bytes-1)))&255u));
        };
        append(s.occurrence.domain,8); append(s.sequence,8);
        append(s.occurrence.kind,1); append(s.occurrence.stage,1);
        append(s.occurrence.eventId,4);
        return key;
    }
    inline std::string ScopeNatural(RecipientStart const& s,U64 revision)
    {
        return "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id="+
            Number(s.guid)+" AND account_id="+Number(s.account)+" AND state=1 AND revision="+
            Number(s.characterRevision)+" AND natural_revision="+Number(revision)+")";
    }
    inline std::string PersistedSource(RecipientStart const& s)
    {
        auto reward=[&](U32 quest)
        {
            return "EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid="+
                Number(s.guid)+" AND quest="+Number(quest)+" AND active=1)";
        };
        auto proof=reward(66000u+s.occurrence.stage);
        if (s.occurrence.kind==1) proof+=" AND "+reward(s.occurrence.eventId);
        return proof;
    }

    // Isolated candidate for the exact ALREADY persisted source/marker path.
    // This does not write marker/source rows or infer origin from them.
    // An actual live caller must prove current preparation ownership under
    // the submission gate, verified canonical producer and writer exclusion.
    // All statements must execute in ONE checked transaction, never separately.
    // No automatic retry on an uncertain outcome.
    // Typed candidate input for the exact native rewarded-row mutations.
    // Marker must be a new dirty reward; quest source can be an actual new
    // reward or an independently verified earlier active source. Neither
    // flag establishes native provenance or attests to actual dirty state.
    struct NativeSourceMarkerSave
    {
        Settlement settlement;
        bool sourceAlreadyPersisted=false;
    };
    inline std::optional<SettlementPlan> BuildRecipientSettlementImpl(Settlement const& x,
        bool nativeRewardRows,bool sourceAlreadyPersisted,std::string* durableDataProof=nullptr)
    {
        auto const& c=x.credit; auto const& s=c.start; auto const& o=s.occurrence;
        auto pending=BuildRecipientCredit(c);
        if (!pending || !x.naturalRevision || x.naturalRevision==std::numeric_limits<U64>::max() ||
            x.settledAt<c.creditedAt || x.previousEvents>=18 ||
            (x.previousEvents==0)!=(x.previousHeadRevision==0) ||
            x.previousHeadRevision>x.naturalRevision || x.previousHeadRevision<x.previousEvents)
            return std::nullopt;
        U64 const next=x.naturalRevision+1;
        U32 const ordinal=static_cast<U32>(x.previousEvents)+1;
        auto identity="character_guid="+Number(s.guid)+" AND generation="+Number(s.generation);
        auto owner=identity+" AND account_id="+Number(s.account);
        auto head=[&](U64 revision)
        {
            return "EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE "+owner+
                " AND revision="+Number(revision)+" AND revoked=0 AND revoked_at IS NULL AND revoke_audit IS NULL)";
        };
        auto events=[&](U32 count)
        {
            // PK and CHECK ordinal >=1 make count=max sufficient for
            // contiguous ordinals within this generation.
            return "(SELECT COUNT(*) FROM ip_alt_natural_event WHERE "+identity+")="+Number(count)+
                " AND (SELECT COALESCE(MAX(ordinal),0) FROM ip_alt_natural_event WHERE "+identity+")="+Number(count);
        };
        auto key=Binary(EventKey(s));
        auto absent="NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE character_guid="+Number(s.guid)+
            " AND ((origin_version=1 AND BINARY origin_key="+key+") OR (generation="+
            Number(s.generation)+" AND stage="+Number(o.stage)+" AND event_kind="+Number(o.kind)+
            " AND event_id="+Number(o.eventId)+") OR attempt_id="+Number(c.attempt)+"))";
        auto beforeHead=x.previousEvents?head(x.previousHeadRevision):
            "NOT EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE "+identity+")";
        auto sourceBefore=PersistedSource(s);
        std::vector<std::string> rewardWrites;
        if (nativeRewardRows)
        {
            auto marker=66000u+o.stage;
            if ((o.kind==0 && sourceAlreadyPersisted) || (o.kind==1 && o.eventId==marker))
                return std::nullopt;
            auto rewardRow=[&](U32 quest)
            {
                return "character_queststatus_rewarded WHERE guid="+Number(s.guid)+" AND quest="+Number(quest);
            };
            auto writeReward=[&](U32 quest)
            {
                rewardWrites.push_back("INSERT IGNORE INTO character_queststatus_rewarded(guid,quest,active) VALUES ("+
                    Number(s.guid)+","+Number(quest)+",1)");
            };
            // Native INSERT IGNORE cannot reactivate an inactive row.
            // A new marker or source must be absent, not merely inactive.
            sourceBefore="NOT EXISTS (SELECT 1 FROM "+rewardRow(marker)+")";
            if (o.kind==1)
            {
                if (sourceAlreadyPersisted)
                    sourceBefore+=" AND EXISTS (SELECT 1 FROM "+rewardRow(o.eventId)+" AND active=1)";
                else
                {
                    sourceBefore+=" AND NOT EXISTS (SELECT 1 FROM "+rewardRow(o.eventId)+")";
                    writeReward(o.eventId);
                }
            }
            writeReward(marker);
            sourceBefore+=" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(s.guid)+")";
        }
        auto pre=pending->committedProof+" AND "+sourceBefore+" AND "+
            ScopeNatural(s,x.naturalRevision)+" AND "+beforeHead+" AND "+events(x.previousEvents)+" AND "+absent;
        // First mandatory assertion: invalid revision=0 forces CHECK failure
        // inside this transaction if any captured preimage has changed.
        // INSERT SELECT reads the same table safely; only append to the exact
        // existing unrevoked head. The exclusive lane excludes other writers.
        auto writeHead="INSERT INTO ip_alt_natural_authority(character_guid,account_id,generation,revision,revoked)"
            " SELECT "+Number(s.guid)+","+Number(s.account)+","+Number(s.generation)+
            ",CASE WHEN ("+pre+") THEN "+Number(next)+" ELSE 0 END,0";
        if (x.previousEvents) writeHead+=" ON DUPLICATE KEY UPDATE revision=VALUES(revision)";
        auto attemptWhere="attempt_id="+Number(c.attempt)+" AND "+ExactRecipientStart(s);
        auto exactCredit=" AND BINARY credit_proof="+Binary(c.exactCredit)+" AND credited_at="+Number(c.creditedAt)+
            " AND invalidate_audit IS NULL";
        auto settle="UPDATE ip_alt_trusted_attempt SET state=2,revision=3,terminal_at="+Number(x.settledAt)+
            " WHERE "+attemptWhere+" AND state=1 AND revision=2 AND terminal_at IS NULL"+exactCredit;
        auto advance="UPDATE ip_alt_trust_scope SET natural_revision="+Number(next)+
            " WHERE scope_kind=2 AND scope_id="+Number(s.guid)+" AND account_id="+Number(s.account)+
            " AND state=1 AND revision="+Number(s.characterRevision)+" AND natural_revision="+Number(x.naturalRevision);
        auto settled=AttemptExists(attemptWhere+" AND state=2 AND revision=3 AND terminal_at="+
            Number(x.settledAt)+exactCredit);
        auto completed=Exists("sequence_id="+Number(s.sequence)+" AND "+ExactStart(o)+
            " AND state=1 AND revision=2 AND terminal_at="+Number(c.completed.completedAt)+
            " AND BINARY completion_proof="+Binary(c.completed.exactProof)+" AND invalidate_audit IS NULL");
        auto intermediate=RecipientGate(s)+" AND "+PersistedSource(s)+" AND "+completed+" AND "+
            ScopeNatural(s,next)+" AND "+head(next)+" AND "+settled+" AND "+events(x.previousEvents)+" AND "+absent;
        // Final mandatory assertion: force invalid ordinal on any missed
        // intermediate CAS, so no partial head/attempt/revision can commit.
        auto insertEvent="INSERT INTO ip_alt_natural_event"
            "(character_guid,account_id,generation,ordinal,stage,event_kind,event_id,origin_version,origin_key,"
            "observed_at,attempt_id,allocation_domain,occurrence_sequence) SELECT "+
            Number(s.guid)+","+Number(s.account)+","+Number(s.generation)+",CASE WHEN ("+intermediate+
            ") THEN "+Number(ordinal)+" ELSE 0 END,"+Number(o.stage)+","+Number(o.kind)+","+Number(o.eventId)+
            ",1,"+key+","+Number(c.creditedAt)+","+Number(c.attempt)+","+Number(o.domain)+","+Number(s.sequence);
        auto exactEvent="EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE "+owner+" AND ordinal="+
            Number(ordinal)+" AND stage="+Number(o.stage)+" AND event_kind="+Number(o.kind)+" AND event_id="+
            Number(o.eventId)+" AND origin_version=1 AND BINARY origin_key="+key+" AND observed_at="+
            Number(c.creditedAt)+" AND attempt_id="+Number(c.attempt)+" AND allocation_domain="+
            Number(o.domain)+" AND occurrence_sequence="+Number(s.sequence)+")";
        // Immutable effect evidence is reused for offline reconciliation;
        // the active-gate proof remains mandatory for live acknowledgement.
        auto dataProof=PersistedSource(s)+" AND "+completed+" AND "+head(next)+" AND "+
            settled+" AND "+events(ordinal)+" AND "+exactEvent;
        if (durableDataProof) *durableDataProof=dataProof;
        auto post=RecipientGate(s)+" AND "+ScopeNatural(s,next)+" AND "+dataProof;
        if (nativeRewardRows)
        {
            auto noPurchase=" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(s.guid)+")";
            // First CHECK-backed assertion guards original absence before
            // any native row is inserted. Final event CHECK proves the
            // new active source/marker and every intermediate transition.
            post+=noPurchase;
            std::vector<std::string> writes{writeHead};
            writes.insert(writes.end(),rewardWrites.begin(),rewardWrites.end());
            writes.push_back(settle); writes.push_back(advance); writes.push_back(insertEvent);
            return SettlementPlan{pre,post,std::move(writes)};
        }
        return SettlementPlan{pre,post,{writeHead,settle,advance,insertEvent}};
    }

    inline std::optional<SettlementPlan> BuildRecipientSettlement(Settlement const& x)
    {
        return BuildRecipientSettlementImpl(x,false,false);
    }

    // Isolated typed DML candidate; no actual native save/dirty-state
    // capture, producer attestation, gate-bound executor or reconciliation.
    inline std::optional<SettlementPlan> BuildNativeSourceMarkerSettlement(NativeSourceMarkerSave const& x)
    {
        return BuildRecipientSettlementImpl(x.settlement,true,x.sourceAlreadyPersisted);
    }

    // A retained write-ahead record for one terminal settlement. The payload
    // is a versioned, length-delimited encoding of typed inputs, never SQL.
    // No entitlement is stored here. No restart or readback may finalize it.
    struct DurableSettlementIntentPlan
    {
        Step prepare, finish;
    };
    inline std::optional<std::string> SettlementIntentPayload(NativeSourceMarkerSave const& x)
    {
        auto const& v=x.settlement; auto const& c=v.credit;
        auto const& s=c.start; auto const& o=s.occurrence;
        std::string payload="IPSI1";
        auto field=[&](std::string_view bytes)
        {
            payload+=Number(bytes.size()); payload+=':'; payload.append(bytes);
        };
        auto number=[&](U64 n) {field(Number(n));};
        for (auto n: {o.domain,o.realmRevision,o.startedAt,U64(o.policyVersion),U64(o.eventId),U64(o.route),
            U64(o.stage),U64(o.kind)}) number(n);
        field(o.requestKey); field(o.canonicalStart);
        for (auto n: {s.sequence,s.generation,s.generationRevision,s.commissionedAt,s.epoch,s.accountRevision,
            s.characterRevision,s.startedAt,U64(s.guid),U64(s.account),U64(s.baselineVersion)}) number(n);
        field(s.baseline); field(s.commissionAudit); field(s.freshStart);
        number(c.completed.completedAt); field(c.completed.exactProof);
        number(c.attempt); number(c.creditedAt); field(c.exactCredit);
        number(v.naturalRevision); number(v.previousHeadRevision); number(v.settledAt);
        number(v.previousEvents); number(x.sourceAlreadyPersisted?1:0);
        if (payload.size()>16384) return std::nullopt;
        return payload;
    }
    inline std::optional<DurableSettlementIntentPlan> BuildDurableSettlementIntent(NativeSourceMarkerSave const& x)
    {
        auto effect=BuildNativeSourceMarkerSettlement(x);
        auto payload=SettlementIntentPayload(x);
        if (!effect || !payload) return std::nullopt;
        auto const& c=x.settlement.credit; auto const& s=c.start; auto const& o=s.occurrence;
        auto table=std::string("ip_alt_settlement_intent");
        auto key="allocation_domain="+Number(o.domain)+" AND attempt_id="+Number(c.attempt);
        auto exact=key+" AND occurrence_sequence="+Number(s.sequence)+" AND character_guid="+Number(s.guid)+
            " AND account_id="+Number(s.account)+" AND preparation_epoch="+Number(s.epoch)+
            " AND BINARY request_key="+Binary(o.requestKey)+" AND BINARY canonical_start="+Binary(o.canonicalStart)+
            " AND BINARY intent_payload="+Binary(*payload);
        auto exists=[&](std::string const& where){return "EXISTS (SELECT 1 FROM "+table+" WHERE "+where+")";};
        auto before=effect->precondition+" AND NOT "+exists(key);
        auto pending=exists(exact+" AND state=0");
        auto verified=exists(exact+" AND state=1");
        auto insert="INSERT INTO "+table+
            "(allocation_domain,attempt_id,occurrence_sequence,character_guid,account_id,preparation_epoch,"
            "request_key,canonical_start,intent_payload,state) SELECT CASE WHEN ("+before+") THEN "+
            Number(o.domain)+" ELSE 0 END,"+Number(c.attempt)+","+Number(s.sequence)+","+Number(s.guid)+","+
            Number(s.account)+","+Number(s.epoch)+","+Binary(o.requestKey)+","+Binary(o.canonicalStart)+","+
            Binary(*payload)+",0";
        auto finish=effect->committedProof+" AND "+pending;
        auto update="UPDATE "+table+" SET state=1 WHERE "+exact+" AND state=0 AND "+effect->committedProof;
        return DurableSettlementIntentPlan{{before,insert,pending},
            {finish,update,verified+" AND "+effect->committedProof}};
    }

    // Retained pre-allocation identity, before either auto-generated ID exists.
    // A pending intent blocks a replacement request for the original owner.
    // Only original acknowledged execution may finish; no recovery retry.
    inline std::optional<DurableSettlementIntentPlan> BuildDurableNokhorAllocation(
        RecipientStart const& s,IndividualProgressionNokhorRouteRead::Preimage const& route,
        NokhorRetryCursor const* cursor=nullptr)
    {
        auto effect=BuildQuestAllocation(s,&route,false,cursor);
        if (!effect) return std::nullopt;
        auto const& o=s.occurrence;
        auto payload=NokhorIntentPayload(s);
        auto exactIdentity=NokhorIntentIdentity(s);
        auto pendingIdentity=NokhorPendingIntent(s);
        if (!payload || !exactIdentity || !pendingIdentity) return std::nullopt;
        auto table=std::string("ip_alt_allocation_intent");
        auto const& exact=*exactIdentity;
        auto exists=[&](std::string const& where){return "EXISTS (SELECT 1 FROM "+table+" WHERE "+where+")";};
        auto collision="(allocation_domain="+Number(o.domain)+" AND (BINARY request_key="+Binary(o.requestKey)+
            " OR BINARY canonical_start="+Binary(o.canonicalStart)+")) OR (state=0 AND (character_guid="+
            Number(s.guid)+" OR account_id="+Number(s.account)+
            " OR character_guid IN (SELECT guid FROM characters WHERE account="+Number(s.account)+")))";
        auto before=effect->precondition+" AND NOT "+exists(collision);
        auto const& pending=*pendingIdentity;
        auto sequence="(SELECT sequence_id FROM ip_alt_trusted_occurrence WHERE "+ExactStart(o)+Started()+" AND sequence_id>0)";
        auto attempt="(SELECT attempt_id FROM ip_alt_trusted_attempt WHERE "+ExactRecipientStart(s,sequence)+RecipientStarted()+" AND attempt_id>0)";
        auto verified=exists(exact+" AND state=1 AND occurrence_sequence="+sequence+" AND attempt_id="+attempt);
        auto insert="INSERT INTO "+table+
            "(allocation_domain,request_key,canonical_start,character_guid,account_id,preparation_epoch,intent_payload,state)"
            " SELECT CASE WHEN ("+before+") THEN "+Number(o.domain)+" ELSE 0 END,"+
            Binary(o.requestKey)+","+Binary(o.canonicalStart)+","+Number(s.guid)+","+Number(s.account)+","+
            Number(s.epoch)+","+Binary(*payload)+",0";
        auto finish=effect->committedProof+" AND "+pending;
        auto update="UPDATE "+table+" SET state=1,occurrence_sequence="+sequence+",attempt_id="+attempt+
            " WHERE "+exact+" AND state=0 AND occurrence_sequence IS NULL AND attempt_id IS NULL AND "+effect->committedProof;
        return DurableSettlementIntentPlan{{before,insert,pending},{finish,update,verified+" AND "+effect->committedProof}};
    }

    struct ScopeSnapshot
    {
        U8 kind=0,state=0;
        U32 id=0,account=0;
        U64 revision=0,naturalRevision=0,changedAt=0;
        std::optional<U64> domain;
        std::string audit,reason;
    };
    inline bool Valid(ScopeSnapshot const& s)
    {
        return s.state<=1 && s.revision && s.changedAt &&
            !s.audit.empty() && s.audit.size()<=128 && !s.reason.empty() && s.reason.size()<=256 &&
            ((s.kind==0 && s.id==1 && !s.account && s.domain && *s.domain && !s.naturalRevision) ||
             (s.kind==1 && s.id && s.account==s.id && !s.domain && !s.naturalRevision) ||
             (s.kind==2 && s.id && s.account && !s.domain));
    }
    inline std::string ExactScope(ScopeSnapshot const& s)
    {
        return "scope_kind="+Number(s.kind)+" AND scope_id="+Number(s.id)+" AND account_id="+Number(s.account)+
            " AND state="+Number(s.state)+" AND revision="+Number(s.revision)+" AND natural_revision="+
            Number(s.naturalRevision)+" AND changed_at="+Number(s.changedAt)+
            (s.domain?" AND allocation_domain="+Number(*s.domain):" AND allocation_domain IS NULL")+
            " AND BINARY audit_id="+Binary(s.audit)+" AND BINARY reason="+Binary(s.reason);
    }
    inline std::string ScopeExists(ScopeSnapshot const& s)
    {
        return "EXISTS (SELECT 1 FROM ip_alt_trust_scope WHERE "+ExactScope(s)+")";
    }
    struct ScopeSuspension
    {
        ScopeSnapshot before;
        U64 at=0;
        std::string audit,reason;
    };
    // Persist the audited gate BEFORE any affected intervention. Unknown
    // scope must be handled by the operator as realm-wide suspension.
    // Does not resume, revoke other sources or erase pending/history rows.
    inline std::optional<Step> BuildScopeSuspension(ScopeSuspension const& x)
    {
        auto const& s=x.before;
        if (!Valid(s) || s.state!=1 || s.revision==std::numeric_limits<U64>::max() ||
            x.at<s.changedAt || x.audit.empty() || x.audit.size()>128 ||
            x.reason.empty() || x.reason.size()>256) return std::nullopt;
        auto after=s; after.state=0; ++after.revision; after.changedAt=x.at;
        after.audit=x.audit; after.reason=x.reason;
        auto statement="UPDATE ip_alt_trust_scope SET state=0,revision="+Number(after.revision)+
            ",changed_at="+Number(x.at)+",audit_id="+Binary(x.audit)+",reason="+Binary(x.reason)+
            " WHERE "+ExactScope(s);
        return Step{ScopeExists(s),statement,ScopeExists(after)};
    }
    struct OccurrenceInvalidation
    {
        ScopeSnapshot realm;
        OccurrenceStart start;
        U64 sequence=0,at=0;
        std::string audit;
    };
    // Stopped-realm recovery candidate. Never convert an unfinished
    // occurrence to a completion or alter a completed occurrence. Resolve
    // every recipient first, then invalidate the exact abandoned start.
    // External exclusive writer control and operator authorization are
    // separate obligations; a suspended database gate is not proof of them.
    inline std::optional<Step> BuildOccurrenceInvalidation(OccurrenceInvalidation const& x)
    {
        auto const& r=x.realm; auto const& s=x.start;
        if (!Valid(r) || r.kind!=0 || r.state!=0 || !Valid(s) || !x.sequence ||
            !r.domain || *r.domain!=s.domain || r.revision<=s.realmRevision ||
            x.at<r.changedAt || x.at<s.startedAt || x.audit.empty() || x.audit.size()>128)
            return std::nullopt;
        auto identity="sequence_id="+Number(x.sequence)+" AND "+ExactStart(s);
        // No pending, credited or settled recipient can be silently lost.
        // All recipients of an abandoned start must already be invalidated.
        auto drained="NOT EXISTS (SELECT 1 FROM ip_alt_trusted_attempt WHERE allocation_domain="+
            Number(s.domain)+" AND occurrence_sequence="+Number(x.sequence)+" AND state<>3)";
        auto gate=ScopeExists(r)+" AND "+drained;
        auto pre=gate+" AND "+Exists(identity+Started());
        auto sql="UPDATE ip_alt_trusted_occurrence SET state=2,revision=2,terminal_at="+
            Number(x.at)+",invalidate_audit="+Binary(x.audit)+" WHERE "+identity+Started()+" AND "+gate;
        auto post=gate+" AND "+Exists(identity+" AND state=2 AND revision=2 AND terminal_at="+Number(x.at)+
            " AND completion_proof IS NULL AND BINARY invalidate_audit="+Binary(x.audit));
        return Step{pre,sql,post};
    }

    struct NormalAbortRecipient
    {
        RecipientStart start;
        U64 attempt=0;
    };
    struct NormalOccurrenceAbort
    {
        OccurrenceStart start;
        U64 sequence=0,at=0;
        std::string resetAudit;
        std::vector<NormalAbortRecipient> recipients;
    };
    // Ordinary, positively observed native reset/abandon only. This is
    // a SQL candidate, not attestation of a real reset or writer ownership.
    // No realm suspension, source revocation or gameplay restriction.
    // Unknown interventions must use the separate administrative path.
    inline std::optional<SettlementPlan> BuildNormalOccurrenceAbort(NormalOccurrenceAbort const& x,bool protectedBoss=false)
    {
        auto const& s=x.start;
        if (!Valid(s) || !x.sequence || x.at<s.startedAt || x.resetAudit.empty() ||
            x.resetAudit.size()>128 || x.recipients.size()>40 || (protectedBoss && s.kind!=0)) return std::nullopt;
        auto identity="sequence_id="+Number(x.sequence)+" AND "+ExactStart(s);
        auto occurrence=Exists(identity+Started());
        auto scope="allocation_domain="+Number(s.domain)+" AND occurrence_sequence="+Number(x.sequence);
        auto count="(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+scope+")="+Number(x.recipients.size());
        auto before=Realm(s)+" AND "+occurrence+" AND "+count;
        auto ready=Realm(s)+" AND "+count;
        std::vector<std::string> writes;
        std::vector<U64> attempts;
        std::vector<U32> owners;
        for (auto const& r:x.recipients)
        {
            auto const& p=r.start;
            if (!Valid(p) || !r.attempt || p.sequence!=x.sequence ||
                ExactStart(p.occurrence)!=ExactStart(s) || x.at<p.startedAt) return std::nullopt;
            for (auto id:attempts) if (id==r.attempt) return std::nullopt;
            for (auto id:owners) if (id==p.guid) return std::nullopt;
            attempts.push_back(r.attempt); owners.push_back(p.guid);
            auto row="attempt_id="+Number(r.attempt)+" AND "+ExactRecipientStart(p);
            auto prior=row+RecipientStarted();
            auto terminal="state=3,revision=2,terminal_at="+Number(x.at)+",invalidate_audit="+Binary(x.resetAudit);
            auto after=row+" AND state=3 AND revision=2 AND terminal_at="+Number(x.at)+
                " AND BINARY invalidate_audit="+Binary(x.resetAudit)+" AND credit_proof IS NULL AND credited_at IS NULL";
            auto gate=RecipientGate(p);
            if (protectedBoss)
                gate+=" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+Number(p.guid)+")";
            before+=" AND "+gate+" AND "+AttemptExists(prior);
            ready+=" AND "+gate+" AND "+AttemptExists(after);
            // No subquery on this UPDATE's target table. The final checked
            // occurrence update verifies the complete recipient postimage.
            writes.push_back("UPDATE ip_alt_trusted_attempt SET "+terminal+" WHERE "+prior+
                " AND "+gate+" AND "+occurrence);
        }
        // Any missing/extra/stale recipient or gate forces CHECK revision>0
        // to fail and rolls back all preceding recipient mutations.
        writes.push_back("UPDATE ip_alt_trusted_occurrence SET state=2,revision=CASE WHEN ("+
            ready+") THEN 2 ELSE 0 END,terminal_at="+Number(x.at)+",invalidate_audit="+Binary(x.resetAudit)+
            " WHERE "+identity+Started());
        auto post=ready+" AND "+Exists(identity+" AND state=2 AND revision=2 AND terminal_at="+
            Number(x.at)+" AND completion_proof IS NULL AND BINARY invalidate_audit="+Binary(x.resetAudit));
        return SettlementPlan{before,post,std::move(writes)};
    }

    // Candidate complete terminal classification of ALL original registrations.
    // Unknown/missing native observations are never treated as noncredit.
    // DEV-04 must independently establish semantic completeness and bind
    // these classifications to the exact canonical completion proof.
    enum class TerminalRecipientDisposition : U8
    {
        Unknown, NotCredited, CreditedPending, CreditedRecorded, CreditedSettled
    };
    struct TerminalRecipient
    {
        RecipientStart start;
        U64 attempt=0;
        TerminalRecipientDisposition disposition=TerminalRecipientDisposition::Unknown;
        U64 creditedAt=0,settledAt=0;
        std::string exactCredit;
    };
    struct CompletedNoncreditDisposition
    {
        OccurrenceCompletion completed;
        U64 at=0;
        std::string audit;
        std::vector<TerminalRecipient> recipients;
    };
    // SQL candidate only: no positive native proof verification or
    // publication/uncertainty bypass. Completed occurrence remains intact.
    // Each known noncredited state0 attempt is terminally invalidated;
    // all positively credited recipients retain their exact existing state.
    inline std::optional<SettlementPlan> BuildCompletedNoncreditDisposition(CompletedNoncreditDisposition const& x)
    {
        using D=TerminalRecipientDisposition;
        auto const& c=x.completed; auto const& s=c.start;
        auto completion=BuildOccurrenceCompletion(c);
        if (!completion || s.kind!=0 || x.at<c.completedAt || x.audit.empty() ||
            x.audit.size()>128 || x.recipients.empty() || x.recipients.size()>40) return std::nullopt;
        auto identity="sequence_id="+Number(c.sequence)+" AND "+ExactStart(s)+
            " AND state=1 AND revision=2 AND terminal_at="+Number(c.completedAt)+
            " AND BINARY completion_proof="+Binary(c.exactProof)+" AND invalidate_audit IS NULL";
        auto scope="allocation_domain="+Number(s.domain)+" AND occurrence_sequence="+Number(c.sequence);
        auto count="(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+scope+")="+Number(x.recipients.size());
        auto before=completion->committedProof+" AND "+count;
        auto ready=Realm(s)+" AND "+count;
        std::vector<std::string> writes;
        std::vector<U64> attempts;
        std::vector<U32> owners;
        for (auto const& r:x.recipients)
        {
            auto const& p=r.start;
            if (!Valid(p) || !r.attempt || p.sequence!=c.sequence ||
                ExactStart(p.occurrence)!=ExactStart(s) || c.completedAt<p.startedAt) return std::nullopt;
            for (auto id:attempts) if (id==r.attempt) return std::nullopt;
            for (auto id:owners) if (id==p.guid) return std::nullopt;
            attempts.push_back(r.attempt); owners.push_back(p.guid);
            auto row="attempt_id="+Number(r.attempt)+" AND "+ExactRecipientStart(p);
            auto gate=RecipientGate(p)+" AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid="+
                Number(p.guid)+")";
            auto prior=row,after=row;
            switch (r.disposition)
            {
                case D::NotCredited:
                case D::CreditedPending:
                    if (r.creditedAt || r.settledAt || !r.exactCredit.empty()) return std::nullopt;
                    prior+=RecipientStarted();
                    after=prior;
                    if (r.disposition==D::NotCredited)
                    {
                        auto terminal="state=3,revision=2,terminal_at="+Number(x.at)+",invalidate_audit="+Binary(x.audit);
                        after=row+" AND state=3 AND revision=2 AND terminal_at="+Number(x.at)+
                            " AND BINARY invalidate_audit="+Binary(x.audit)+" AND credit_proof IS NULL AND credited_at IS NULL";
                        writes.push_back("UPDATE ip_alt_trusted_attempt SET "+terminal+" WHERE "+prior+
                            " AND "+gate+" AND "+Exists(identity));
                    }
                    break;
                case D::CreditedRecorded:
                case D::CreditedSettled:
                    if (r.creditedAt<c.completedAt || r.creditedAt>x.at || r.exactCredit.empty() ||
                        r.exactCredit.size()>2048) return std::nullopt;
                    prior+=" AND BINARY credit_proof="+Binary(r.exactCredit)+" AND credited_at="+Number(r.creditedAt)+
                        " AND invalidate_audit IS NULL";
                    if (r.disposition==D::CreditedRecorded)
                    {
                        if (r.settledAt) return std::nullopt;
                        prior+=" AND state=1 AND revision=2 AND terminal_at IS NULL";
                    }
                    else
                    {
                        if (r.settledAt<r.creditedAt || r.settledAt>x.at) return std::nullopt;
                        prior+=" AND state=2 AND revision=3 AND terminal_at="+Number(r.settledAt);
                    }
                    after=prior;
                    break;
                default: return std::nullopt;
            }
            before+=" AND "+gate+" AND "+AttemptExists(prior);
            ready+=" AND "+gate+" AND "+AttemptExists(after);
        }
        if (writes.empty()) return std::nullopt; // no new durable disposition
        // CHECK revision>0 is a mandatory assertion on the still-exact
        // completed occurrence. On success its revision remains 2 and
        // every original completion/audit byte remains unchanged.
        // No UPDATE reads its own target table through a subquery.
        writes.push_back("UPDATE ip_alt_trusted_occurrence SET revision=CASE WHEN ("+
            ready+") THEN 2 ELSE 0 END WHERE "+identity);
        return SettlementPlan{before,ready+" AND "+Exists(identity),std::move(writes)};
    }

    // Stopped-realm startup inventory. This is intentionally read-only:
    // even a drained suspended database does NOT authorize trust/sales,
    // clear a hold, reconstruct an epoch or attest external writer exclusion.
    enum class StartupRecoveryState : U8
    {
        Unavailable, ActiveRealmRequiresSuspension, SuspendedUnresolved, SuspendedDrained
    };
    struct StartupRecoveryReadback
    {
        StartupRecoveryState state=StartupRecoveryState::Unavailable;
        U64 domain=0,realmRevision=0,startedOccurrences=0,startedAttempts=0,
            creditedAttempts=0,activePurchases=0,onlineCharacters=0,pendingSettlementIntents=0,pendingAllocationIntents=0;
    };
    template<class Query> StartupRecoveryReadback InspectStartupRecovery(Query&& query)
    {
        auto row=query(std::string(
            "SELECT state,allocation_domain,revision,"
            "(SELECT COUNT(*) FROM ip_alt_trusted_occurrence WHERE state=0),"
            "(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=0),"
            "(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1),"
            "(SELECT COUNT(*) FROM ip_alt_active_operation),"
            "(SELECT COUNT(*) FROM characters WHERE online<>0),"
            "(SELECT COUNT(*) FROM ip_alt_settlement_intent WHERE state=0),"
            "(SELECT COUNT(*) FROM ip_alt_allocation_intent WHERE state=0)"
            " FROM ip_alt_trust_scope WHERE scope_kind=0 AND scope_id=1 AND account_id=0"
            " AND natural_revision=0 AND changed_at>0 AND OCTET_LENGTH(audit_id) BETWEEN 1 AND 128"
            " AND OCTET_LENGTH(reason) BETWEEN 1 AND 256"));
        if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=10) return {};
        auto* f=row->Fetch();
        if (!f) return {};
        for (unsigned i=0;i<10;++i) if (f[i].IsNull()) return {};
        auto state=f[0].template Get<U64>();
        StartupRecoveryReadback out;
        out.domain=f[1].template Get<U64>(); out.realmRevision=f[2].template Get<U64>();
        out.startedOccurrences=f[3].template Get<U64>(); out.startedAttempts=f[4].template Get<U64>();
        out.creditedAttempts=f[5].template Get<U64>(); out.activePurchases=f[6].template Get<U64>();
        out.onlineCharacters=f[7].template Get<U64>();
        out.pendingSettlementIntents=f[8].template Get<U64>();
        out.pendingAllocationIntents=f[9].template Get<U64>();
        if (state>1 || !out.domain || !out.realmRevision) return {};
        if (state==1) out.state=StartupRecoveryState::ActiveRealmRequiresSuspension;
        else if (out.startedOccurrences || out.startedAttempts || out.creditedAttempts ||
            out.activePurchases || out.onlineCharacters || out.pendingSettlementIntents || out.pendingAllocationIntents)
            out.state=StartupRecoveryState::SuspendedUnresolved;
        else out.state=StartupRecoveryState::SuspendedDrained;
        return out;
    }

    struct RestoreDomainRotation
    {
        ScopeSnapshot realm;
        U64 reservedDomain=0,at=0;
        std::string audit,reason;
    };
    // Candidate SQL transition only. reservedDomain must have been
    // durably reserved in the independent, non-restored operator registry
    // BEFORE submission. The builder cannot attest that external record,
    // operator authority or exclusive access. Never reuse a reservation
    // after uncertainty; never resume the realm here.
    inline std::optional<Step> BuildRestoreDomainRotation(RestoreDomainRotation const& x)
    {
        auto const& r=x.realm;
        if (!Valid(r) || r.kind!=0 || r.state!=0 || !r.domain ||
            x.reservedDomain<=*r.domain || r.revision==std::numeric_limits<U64>::max() ||
            x.at<r.changedAt || x.audit.empty() || x.audit.size()>128 ||
            x.audit==r.audit || x.reason.empty() || x.reason.size()>256)
            return std::nullopt;
        auto after=r; after.domain=x.reservedDomain; ++after.revision;
        after.changedAt=x.at; after.audit=x.audit; after.reason=x.reason;
        // Refuse any unresolved occurrence, recipient or purchase, including
        // other domains. This is intentionally conservative for stopped-realm
        // restore; do not dispose of any of these records implicitly.
        auto ready="NOT EXISTS (SELECT 1 FROM ip_alt_trusted_occurrence WHERE state=0 OR allocation_domain="+
            Number(x.reservedDomain)+") AND NOT EXISTS (SELECT 1 FROM ip_alt_trusted_attempt WHERE state IN (0,1))"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation)"
            " AND NOT EXISTS (SELECT 1 FROM characters WHERE online<>0)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE state=0 OR allocation_domain="+
            Number(x.reservedDomain)+")"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE state=0 OR allocation_domain="+
            Number(x.reservedDomain)+")";
        auto sql="UPDATE ip_alt_trust_scope SET allocation_domain="+Number(x.reservedDomain)+
            ",revision="+Number(after.revision)+",changed_at="+Number(x.at)+
            ",audit_id="+Binary(x.audit)+",reason="+Binary(x.reason)+
            " WHERE "+ExactScope(r)+" AND "+ready;
        return Step{ScopeExists(r)+" AND "+ready,sql,ScopeExists(after)+" AND "+ready};
    }

    struct NaturalRevocation
    {
        ScopeSnapshot character;
        U64 generation=0,headRevision=0,at=0;
        std::string audit;
    };
    // Source-specific terminal revocation of ONE natural head. Independent
    // legacy rows, other generations, settled purchases and events untouched.
    // Scope state is unchanged; separate audited suspension is required
    // before intervention. No reactivation or generation commissioning here.
    inline std::optional<SettlementPlan> BuildNaturalRevocation(NaturalRevocation const& x)
    {
        auto const& s=x.character;
        if (!Valid(s) || s.kind!=2 || !s.naturalRevision ||
            s.naturalRevision==std::numeric_limits<U64>::max() ||
            !x.generation || !x.headRevision || x.headRevision>s.naturalRevision ||
            x.at<s.changedAt || x.audit.empty() || x.audit.size()>128) return std::nullopt;
        auto after=s; ++after.naturalRevision;
        auto identity="character_guid="+Number(s.id)+" AND account_id="+Number(s.account)+
            " AND generation="+Number(x.generation);
        auto original=identity+" AND revision="+Number(x.headRevision)+
            " AND revoked=0 AND revoked_at IS NULL AND revoke_audit IS NULL";
        auto originalExists="EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE "+original+")";
        auto generationExists="EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+identity+
            " AND commissioned_at<="+Number(x.at)+")";
        auto pre=ScopeExists(s)+" AND "+originalExists+" AND "+generationExists;
        // Both writes in the exclusive checked lane. Advance only the
        // captured source revision; no scope state or legacy revision edit.
        auto advance="UPDATE ip_alt_trust_scope SET natural_revision="+Number(after.naturalRevision)+
            " WHERE "+ExactScope(s)+" AND "+originalExists+" AND "+generationExists;
        // CHECK revision>0 forces transaction rollback on missed scope CAS.
        auto revoke="UPDATE ip_alt_natural_authority SET revoked=1,revision=CASE WHEN ("+
            ScopeExists(after)+" AND "+generationExists+") THEN "+Number(after.naturalRevision)+
            " ELSE 0 END,revoked_at="+Number(x.at)+",revoke_audit="+Binary(x.audit)+" WHERE "+original;
        auto post=ScopeExists(after)+" AND "+generationExists+
            " AND EXISTS (SELECT 1 FROM ip_alt_natural_authority WHERE "+identity+
            " AND revision="+Number(after.naturalRevision)+" AND revoked=1 AND revoked_at="+Number(x.at)+
            " AND BINARY revoke_audit="+Binary(x.audit)+")";
        return SettlementPlan{pre,post,{advance,revoke}};
    }

    struct GenerationSnapshot
    {
        U64 id=0,revision=0,commissionedAt=0;
        U32 guid=0,account=0,policy=0,baselineVersion=0;
        U8 state=0;
        std::string baseline,commissionAudit;
        std::optional<U64> suspendedAt;
        std::optional<std::string> suspendAudit;
    };
    inline bool Valid(GenerationSnapshot const& g)
    {
        return g.id && g.revision && g.commissionedAt && g.guid && g.account &&
            g.policy && g.baselineVersion && !g.baseline.empty() && g.baseline.size()<=2048 &&
            !g.commissionAudit.empty() && g.commissionAudit.size()<=128 &&
            ((g.state==1 && !g.suspendedAt && !g.suspendAudit) ||
             (g.state==0 && g.suspendedAt && *g.suspendedAt>=g.commissionedAt &&
              g.suspendAudit && !g.suspendAudit->empty() && g.suspendAudit->size()<=128));
    }
    inline std::string GenerationIdentity(GenerationSnapshot const& g)
    {
        return "generation="+Number(g.id)+" AND character_guid="+Number(g.guid)+
            " AND account_id="+Number(g.account)+" AND scope_kind=2 AND policy_version="+Number(g.policy)+
            " AND baseline_version="+Number(g.baselineVersion)+" AND BINARY baseline="+Binary(g.baseline)+
            " AND BINARY commission_audit="+Binary(g.commissionAudit)+" AND commissioned_at="+Number(g.commissionedAt)+
            (g.suspendedAt?" AND suspended_at="+Number(*g.suspendedAt)+" AND BINARY suspend_audit="+Binary(*g.suspendAudit):
             " AND suspended_at IS NULL AND suspend_audit IS NULL");
    }
    inline std::string ExactOpenGeneration(GenerationSnapshot const& g)
    {
        return GenerationIdentity(g)+" AND state="+Number(g.state)+" AND revision="+Number(g.revision)+
            " AND closed_at IS NULL AND close_audit IS NULL";
    }
    // Unresolved writes are a durable obstacle to closing or replacing a
    // trust generation, even if the associated attempt is missing/terminal.
    // Include both the historical account and the affected GUID's current
    // account; unknown/failed reads must never authorize lifecycle changes.
    inline std::string NoPendingTrustIntents(U32 guid,U32 account)
    {
        if (!guid || !account) return "0";
        auto affected="state=0 AND (character_guid="+Number(guid)+" OR account_id="+Number(account)+
            " OR character_guid IN (SELECT guid FROM characters WHERE account="+Number(account)+"))";
        return "NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE "+affected+
            ") AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE "+affected+")";
    }

    inline bool SuspendedOwner(ScopeSnapshot const& s,GenerationSnapshot const& g)
    {
        return Valid(s) && Valid(g) && s.kind==2 && s.state==0 && s.id==g.guid &&
            s.account==g.account && s.naturalRevision;
    }
    struct AttemptInvalidation
    {
        ScopeSnapshot scope;
        GenerationSnapshot generation;
        RecipientStart start;
        U64 attempt=0,at=0;
        std::optional<RecipientCredit> credit;
        std::string audit;
    };
    // Invalidate a single exact unresolved recipient. Never modify a
    // shared occurrence or erase already-recorded credit or settled history.
    // The caller must have already established audited character suspension.
    inline std::optional<Step> BuildAttemptInvalidation(AttemptInvalidation const& x)
    {
        auto const& s=x.start; auto const& g=x.generation;
        if (!SuspendedOwner(x.scope,g) || !Valid(s) || !x.attempt || x.at<s.startedAt ||
            x.at<x.scope.changedAt || x.audit.empty() || x.audit.size()>128 ||
            s.guid!=g.guid || s.account!=g.account || s.generation!=g.id ||
            s.occurrence.policyVersion!=g.policy || s.baselineVersion!=g.baselineVersion ||
            s.baseline!=g.baseline || s.commissionAudit!=g.commissionAudit ||
            s.commissionedAt!=g.commissionedAt || s.generationRevision>g.revision)
            return std::nullopt;
        auto where="attempt_id="+Number(x.attempt)+" AND "+ExactRecipientStart(s);
        std::string evidence=" AND credit_proof IS NULL AND credited_at IS NULL";
        U64 revision=1;
        U8 state=0;
        if (x.credit)
        {
            auto const& c=*x.credit;
            if (!BuildRecipientCredit(c) || c.attempt!=x.attempt ||
                ExactRecipientStart(c.start)!=ExactRecipientStart(s) || x.at<c.creditedAt)
                return std::nullopt;
            evidence=" AND BINARY credit_proof="+Binary(c.exactCredit)+" AND credited_at="+Number(c.creditedAt);
            revision=2; state=1;
        }
        auto original=where+" AND state="+Number(state)+" AND revision="+Number(revision)+
            evidence+" AND terminal_at IS NULL AND invalidate_audit IS NULL";
        auto gate=ScopeExists(x.scope)+" AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+
            ExactOpenGeneration(g)+")";
        auto pre=gate+" AND "+AttemptExists(original);
        auto statement="UPDATE ip_alt_trusted_attempt SET state=3,revision="+Number(revision+1)+
            ",terminal_at="+Number(x.at)+",invalidate_audit="+Binary(x.audit)+" WHERE "+original+" AND "+gate;
        auto post=gate+" AND "+AttemptExists(where+" AND state=3 AND revision="+Number(revision+1)+
            evidence+" AND terminal_at="+Number(x.at)+" AND BINARY invalidate_audit="+Binary(x.audit));
        return Step{pre,statement,post};
    }
    struct GenerationClosure
    {
        ScopeSnapshot scope;
        GenerationSnapshot generation;
        U64 at=0;
        std::string audit;
    };
    // Terminal closure, not resumption or commissioning. Every unresolved
    // attempt must have a separate verified terminal disposition first.
    // Increment independent natural revision atomically to stale old quotes.
    inline std::optional<SettlementPlan> BuildGenerationClosure(GenerationClosure const& x)
    {
        auto const& s=x.scope; auto const& g=x.generation;
        if (!SuspendedOwner(s,g) || s.naturalRevision==std::numeric_limits<U64>::max() ||
            g.revision==std::numeric_limits<U64>::max() || x.at<s.changedAt || x.at<g.commissionedAt ||
            (g.suspendedAt && x.at<*g.suspendedAt) || x.audit.empty() || x.audit.size()>128)
            return std::nullopt;
        auto before=ExactOpenGeneration(g);
        auto original="EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+before+")";
        auto drained="NOT EXISTS (SELECT 1 FROM ip_alt_trusted_attempt WHERE generation="+
            Number(g.id)+" AND state IN (0,1)) AND "+NoPendingTrustIntents(g.guid,g.account);
        auto after=s; ++after.naturalRevision;
        auto pre=ScopeExists(s)+" AND "+original+" AND "+drained;
        auto advance="UPDATE ip_alt_trust_scope SET natural_revision="+Number(after.naturalRevision)+
            " WHERE "+ExactScope(s)+" AND "+original+" AND "+drained;
        auto close="UPDATE ip_alt_trust_generation SET state=2,revision=CASE WHEN ("+
            ScopeExists(after)+" AND "+drained+") THEN "+Number(g.revision+1)+" ELSE 0 END,closed_at="+
            Number(x.at)+",close_audit="+Binary(x.audit)+" WHERE "+before;
        auto post=ScopeExists(after)+" AND "+drained+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+GenerationIdentity(g)+
            " AND state=2 AND revision="+Number(g.revision+1)+" AND closed_at="+Number(x.at)+
            " AND BINARY close_audit="+Binary(x.audit)+")";
        return SettlementPlan{pre,post,{advance,close}};
    }
    // No live administrative hook, actual canonical proof, commissioning,
    // recovery/resumption procedure or gameplay integration here.
}
