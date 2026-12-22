// CosmicCuddle: read-only pending settlement inventory for operator review.
// Structural observations, NOT original COMMIT acknowledgement or proof
// of entitlement. Never authorizes clearing an intent, retry, or activation.
#pragma once
#include "AltProgressionTrustedSaveSql.h"
#include <vector>
#include <charconv>
#include <type_traits>

namespace Acore::AltProgressionTrustedSave
{
    enum class PendingObservation : U8 { Unverified, CreditedWithoutEvent, SettledWithEvent };
    struct PendingSettlementRow
    {
        U64 domain=0,attempt=0,sequence=0,epoch=0;
        U32 guid=0,account=0;
        PendingObservation observation=PendingObservation::Unverified;
    };
    struct PendingSettlementInventory
    {
        bool available=false;
        bool exceedsLimit=false;
        std::vector<PendingSettlementRow> rows;
    };

    // Single statement gives a coherent bounded snapshot even after
    // realm suspension. All domains included. Missing/mismatched attempt,
    // occurrence or event identity is unverified, never an absent intent.
    template<class Query>
    PendingSettlementInventory InspectPendingSettlements(Query&& query)
    {
        auto result=query(std::string(
            "SELECT i.allocation_domain,i.attempt_id,i.occurrence_sequence,i.preparation_epoch,"
            "i.character_guid,i.account_id,"
            "CASE WHEN a.state=1 AND a.revision=2 AND a.credit_proof IS NOT NULL"
            " AND a.credited_at IS NOT NULL AND a.terminal_at IS NULL AND a.invalidate_audit IS NULL"
            " AND o.sequence_id IS NOT NULL AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_event e WHERE e.attempt_id=i.attempt_id)"
            " THEN 1 WHEN a.state=2 AND a.revision=3 AND a.credit_proof IS NOT NULL"
            " AND a.credited_at IS NOT NULL AND a.terminal_at IS NOT NULL AND a.invalidate_audit IS NULL"
            " AND o.sequence_id IS NOT NULL AND (SELECT COUNT(*) FROM ip_alt_natural_event e WHERE e.attempt_id=i.attempt_id)=1"
            " AND EXISTS (SELECT 1 FROM ip_alt_natural_event e WHERE e.attempt_id=i.attempt_id"
            " AND e.allocation_domain=i.allocation_domain AND e.occurrence_sequence=i.occurrence_sequence"
            " AND e.character_guid=i.character_guid AND e.account_id=i.account_id AND e.generation=a.generation"
            " AND e.stage=a.stage AND e.event_kind=a.event_kind AND e.event_id=a.event_id"
            " AND e.observed_at=a.credited_at AND e.origin_version=1)"
            " THEN 2 ELSE 0 END"
            " FROM (SELECT 1 AS inventory_anchor) root"
            " LEFT JOIN ip_alt_settlement_intent i ON i.state=0"
            " LEFT JOIN ip_alt_trusted_attempt a ON a.attempt_id=i.attempt_id AND a.allocation_domain=i.allocation_domain"
            " AND a.occurrence_sequence=i.occurrence_sequence AND a.character_guid=i.character_guid"
            " AND a.account_id=i.account_id AND a.preparation_epoch=i.preparation_epoch"
            " LEFT JOIN ip_alt_trusted_occurrence o ON o.sequence_id=i.occurrence_sequence AND o.allocation_domain=i.allocation_domain"
            " AND BINARY o.request_key=BINARY i.request_key AND BINARY o.canonical_start=BINARY i.canonical_start"
            " AND o.stage=a.stage AND o.event_kind=a.event_kind AND o.event_id=a.event_id"
            " AND o.state=1 AND o.revision=2 AND o.completion_proof IS NOT NULL AND o.terminal_at IS NOT NULL"
            " AND o.invalidate_audit IS NULL"
            " ORDER BY i.allocation_domain,i.attempt_id LIMIT 257"));
        // The singleton anchor produces one all-null identity only when
        // no pending intents exist. A failed query still returns null.
        // This is a read-only observation, not startup authorization.
        if (!result || result->GetFieldCount()!=7) return {};
        PendingSettlementInventory out;
        if (result->GetRowCount()>256) {out.exceedsLimit=true; return out;}
        if (!result->GetRowCount()) return {};
        if (result->GetRowCount()==1)
        {
            auto* f=result->Fetch();
            if (!f) return {};
            if (f[0].IsNull())
            {
                for (unsigned i=1;i<6;++i) if (!f[i].IsNull()) return {};
                if (f[6].IsNull() || f[6].template Get<U64>()!=0) return {};
                out.available=true;
                return out;
            }
        }
        do
        {
            auto* f=result->Fetch();
            if (!f) return {};
            for (unsigned i=0;i<7;++i) if (f[i].IsNull()) return {};
            PendingSettlementRow row{f[0].template Get<U64>(),f[1].template Get<U64>(),
                f[2].template Get<U64>(),f[3].template Get<U64>(),
                f[4].template Get<U32>(),f[5].template Get<U32>(),PendingObservation::Unverified};
            auto state=f[6].template Get<U64>();
            if (!row.domain || !row.attempt || !row.sequence || !row.epoch || !row.guid || !row.account || state>2)
                return {};
            row.observation=static_cast<PendingObservation>(state);
            out.rows.push_back(row);
        } while (result->NextRow());
        if (out.rows.size()!=result->GetRowCount()) return {};
        out.available=true;
        return out;
    }

    // Decode the exact retained IPAI1 record, not a reconstructed native
    // observation. Numeric fields must be canonical and bounded; embedded
    // binary data is length-delimited. Giver bytes already live inside
    // canonicalStart. No successful decode can authorize a new attempt.
    inline std::optional<RecipientStart> DecodeAllocationIntent(std::string_view bytes)
    {
        if (bytes.size()>16384 || bytes.substr(0,5)!="IPAI1") return std::nullopt;
        auto original=bytes;
        bytes.remove_prefix(5);
        auto parse=[](std::string_view v,U64& n)
        {
            if (v.empty() || (v.size()>1 && v.front()=='0')) return false;
            auto r=std::from_chars(v.data(),v.data()+v.size(),n);
            return r.ec==std::errc{} && r.ptr==v.data()+v.size();
        };
        auto take=[&](std::string& value,std::size_t limit)
        {
            auto colon=bytes.find(':');
            U64 n=0;
            if (colon==std::string_view::npos || !parse(bytes.substr(0,colon),n) ||
                n>limit || n>bytes.size()-colon-1) return false;
            bytes.remove_prefix(colon+1);
            value=std::string(bytes.substr(0,static_cast<std::size_t>(n)));
            bytes.remove_prefix(static_cast<std::size_t>(n));
            return true;
        };
        auto number=[&](auto& n)
        {
            std::string raw; U64 value=0;
            using N=std::decay_t<decltype(n)>;
            if (!take(raw,20) || !parse(raw,value) || value>std::numeric_limits<N>::max()) return false;
            n=static_cast<N>(value); return true;
        };
        RecipientStart s;
        auto& o=s.occurrence;
        if (!number(o.domain) || !number(o.realmRevision) || !number(o.startedAt) ||
            !number(o.policyVersion) || !number(o.eventId) || !number(o.route) ||
            !number(o.stage) || !number(o.kind) || !take(o.requestKey,128) || !take(o.canonicalStart,1024) ||
            !number(s.generation) || !number(s.generationRevision) || !number(s.commissionedAt) ||
            !number(s.epoch) || !number(s.accountRevision) || !number(s.characterRevision) ||
            !number(s.startedAt) || !number(s.guid) || !number(s.account) || !number(s.baselineVersion) ||
            !take(s.baseline,2048) || !take(s.commissionAudit,128) || !take(s.freshStart,2048) || !bytes.empty())
            return std::nullopt;
        auto shape=s; shape.sequence=1;
        if (!Valid(shape) || o.policyVersion!=1 || o.kind!=1 || o.stage!=5 || o.eventId!=108744 ||
            o.route!=108744 || o.requestKey.compare(0,NokhorRequestPrefix.size(),NokhorRequestPrefix)!=0)
            return std::nullopt;
        auto encoded=NokhorIntentPayload(s);
        return encoded && *encoded==original?std::optional<RecipientStart>{std::move(s)}:std::nullopt;
    }

    enum class PendingAllocationObservation : U8
    {
        Unverified, NoMatchingOccurrence, ExactStartedPair
    };
    struct PendingAllocationRow
    {
        U64 domain=0,epoch=0,sequence=0,attempt=0;
        U32 guid=0,account=0,currentAccount=0;
        PendingAllocationObservation observation=PendingAllocationObservation::Unverified;
    };
    struct PendingAllocationInventory
    {
        bool available=false,exceedsLimit=false;
        std::vector<PendingAllocationRow> rows;
    };

    // A bounded first read identifies retained rows even if malformed or
    // transferred. For a valid payload, a second exact per-row read repeats
    // the entire original intent and compares the durable occurrence and
    // sole original attempt. Any drift/failed read stays unverified.
    // No-match is NOT proof of noncommit. Never authorizes clearance.
    template<class Query>
    PendingAllocationInventory InspectPendingAllocations(Query&& query)
    {
        auto result=query(std::string(
            "SELECT i.allocation_domain,i.preparation_epoch,i.character_guid,i.account_id,c.account,"
            "i.request_key,i.canonical_start,i.intent_payload,i.occurrence_sequence,i.attempt_id"
            " FROM (SELECT 1 AS inventory_anchor) root LEFT JOIN ip_alt_allocation_intent i ON i.state=0"
            " LEFT JOIN characters c ON c.guid=i.character_guid"
            " ORDER BY i.allocation_domain,i.request_key LIMIT 257"));
        if (!result || result->GetFieldCount()!=10 || !result->GetRowCount()) return {};
        PendingAllocationInventory out;
        if (result->GetRowCount()>256) {out.exceedsLimit=true;return out;}
        if (result->GetRowCount()==1)
        {
            auto* f=result->Fetch();
            if (!f) return {};
            if (f[0].IsNull())
            {
                for (unsigned i=1;i<10;++i) if (!f[i].IsNull()) return {};
                out.available=true;return out;
            }
        }
        do
        {
            auto* f=result->Fetch();
            if (!f) return {};
            for (unsigned i:{0u,1u,2u,3u,5u,6u,7u}) if (f[i].IsNull()) return {};
            PendingAllocationRow row;
            row.domain=f[0].template Get<U64>(); row.epoch=f[1].template Get<U64>();
            row.guid=f[2].template Get<U32>(); row.account=f[3].template Get<U32>();
            if (!f[4].IsNull()) row.currentAccount=f[4].template Get<U32>();
            if (!row.domain || !row.epoch || !row.guid || !row.account) return {};
            auto key=f[5].template Get<std::string>(),canonical=f[6].template Get<std::string>();
            auto payload=f[7].template Get<std::string>();
            auto s=DecodeAllocationIntent(payload);
            if (s && f[8].IsNull() && f[9].IsNull() &&
                s->occurrence.domain==row.domain && s->epoch==row.epoch &&
                s->guid==row.guid && s->account==row.account &&
                s->occurrence.requestKey==key && s->occurrence.canonicalStart==canonical)
            {
                auto const& o=s->occurrence;
                auto pending=NokhorPendingIntent(*s);
                auto seq="(SELECT sequence_id FROM ip_alt_trusted_occurrence WHERE "+ExactStart(o)+Started()+")";
                auto partition="allocation_domain="+Number(o.domain)+" AND occurrence_sequence="+seq;
                auto attempt="(SELECT attempt_id FROM ip_alt_trusted_attempt WHERE "+
                    ExactRecipientStart(*s,seq)+RecipientStarted()+")";
                auto pair=Exists(ExactStart(o)+Started())+" AND (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+
                    partition+")=1 AND "+AttemptExists(ExactRecipientStart(*s,seq)+RecipientStarted());
                if (pending)
                {
                    auto observation=query("SELECT CASE WHEN "+Collision(o)+" THEN 1 WHEN "+pair+
                        " THEN 2 ELSE 0 END,CASE WHEN "+pair+" THEN "+seq+" ELSE NULL END,CASE WHEN "+
                        pair+" THEN "+attempt+" ELSE NULL END WHERE "+*pending);
                    if (observation && observation->GetRowCount()==1 && observation->GetFieldCount()==3)
                    {
                        auto* v=observation->Fetch();
                        if (v && !v[0].IsNull())
                        {
                            auto status=v[0].template Get<U64>();
                            if (status==1 && v[1].IsNull() && v[2].IsNull())
                                row.observation=PendingAllocationObservation::NoMatchingOccurrence;
                            else if (status==2 && !v[1].IsNull() && !v[2].IsNull())
                            {
                                auto sequence=v[1].template Get<U64>(),id=v[2].template Get<U64>();
                                if (sequence && id)
                                {
                                    row.sequence=sequence;row.attempt=id;
                                    row.observation=PendingAllocationObservation::ExactStartedPair;
                                }
                            }
                        }
                    }
                }
            }
            out.rows.push_back(row);
        } while (result->NextRow());
        if (out.rows.size()!=result->GetRowCount()) return {};
        out.available=true;return out;
    }

    struct AllocationRecoveryAbort
    {
        ScopeSnapshot realm,character;
        GenerationSnapshot generation;
        std::string originalPayload;
        U64 sequence=0,attempt=0,at=0;
        std::string audit;
    };

    // Offline, explicitly audited recovery candidate ONLY. Requires external
    // writer exclusion and operator review BEFORE invocation; neither the
    // inventory nor this builder establishes those external prerequisites.
    // Refuse a missing/ambiguous pair, transfer, credit, event, or active
    // purchase. Do not acknowledge the original effect. Preserve all bytes,
    // invalidate both exact uncredited starts, and terminally mark intent
    // with a distinct recovery disposition in ONE checked transaction.
    inline std::optional<SettlementPlan> BuildAllocationRecoveryAbort(AllocationRecoveryAbort const& x)
    {
        auto original=DecodeAllocationIntent(x.originalPayload);
        if (!original || !x.sequence || !x.attempt || x.audit.empty() || x.audit.size()>128)
            return std::nullopt;
        auto s=*original; s.sequence=x.sequence;
        auto const& o=s.occurrence;
        auto const& r=x.realm; auto const& c=x.character; auto const& g=x.generation;
        if (!Valid(s) || !Valid(r) || r.kind!=0 || r.state!=0 || !r.domain ||
            *r.domain!=o.domain || r.revision<=o.realmRevision ||
            !SuspendedOwner(c,g) || c.revision<=s.characterRevision ||
            c.id!=s.guid || c.account!=s.account || g.id!=s.generation ||
            g.policy!=o.policyVersion || g.baselineVersion!=s.baselineVersion ||
            g.baseline!=s.baseline || g.commissionAudit!=s.commissionAudit ||
            g.commissionedAt!=s.commissionedAt || g.revision<s.generationRevision ||
            x.at<r.changedAt || x.at<c.changedAt || x.at<s.startedAt ||
            (g.suspendedAt && x.at<*g.suspendedAt)) return std::nullopt;
        auto exact=NokhorIntentIdentity(s);
        if (!exact) return std::nullopt;
        auto pendingWhere=*exact+" AND state=0 AND occurrence_sequence IS NULL AND attempt_id IS NULL"
            " AND recovery_at IS NULL AND recovery_audit IS NULL";
        auto intentExists=[](std::string const& w)
        { return "EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE "+w+")"; };
        auto pending=intentExists(pendingWhere);
        auto occurrence="sequence_id="+Number(x.sequence)+" AND "+ExactStart(o);
        auto recipient="attempt_id="+Number(x.attempt)+" AND "+ExactRecipientStart(s);
        auto partition="allocation_domain="+Number(o.domain)+" AND occurrence_sequence="+Number(x.sequence);
        auto gate=ScopeExists(r)+" AND "+ScopeExists(c)+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+ExactOpenGeneration(g)+")"+
            " AND EXISTS (SELECT 1 FROM characters WHERE guid="+Number(s.guid)+" AND account="+Number(s.account)+" AND deleteDate IS NULL)"+
            " AND NOT EXISTS (SELECT 1 FROM characters WHERE online<>0)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation)"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE allocation_domain="+Number(o.domain)+
            " AND (occurrence_sequence="+Number(x.sequence)+" OR attempt_id="+Number(x.attempt)+"))"+
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_natural_event WHERE (allocation_domain="+Number(o.domain)+
            " AND occurrence_sequence="+Number(x.sequence)+") OR attempt_id="+Number(x.attempt)+")"+
            " AND (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE "+partition+")=1";
        auto beforeA=recipient+RecipientStarted();
        auto beforeO=occurrence+Started();
        auto terminal=" AND terminal_at="+Number(x.at)+" AND BINARY invalidate_audit="+Binary(x.audit);
        auto afterA=recipient+" AND state=3 AND revision=2 AND credit_proof IS NULL AND credited_at IS NULL"+terminal;
        auto afterO=occurrence+" AND state=2 AND revision=2 AND completion_proof IS NULL"+terminal;
        auto pre=gate+" AND "+pending+" AND "+AttemptExists(beforeA)+" AND "+Exists(beforeO);
        auto invalidate="UPDATE ip_alt_trusted_attempt SET state=3,revision=2,terminal_at="+Number(x.at)+
            ",invalidate_audit="+Binary(x.audit)+" WHERE "+beforeA+" AND "+ScopeExists(r)+" AND "+ScopeExists(c)+
            " AND "+pending+" AND "+Exists(beforeO);
        // The mandatory occurrence update repeats the attempt postimage;
        // revision=0 forces rollback of any partial recipient mutation.
        auto abort="UPDATE ip_alt_trusted_occurrence SET state=2,revision=CASE WHEN ("+
            gate+" AND "+pending+" AND "+AttemptExists(afterA)+") THEN 2 ELSE 0 END,terminal_at="+
            Number(x.at)+",invalidate_audit="+Binary(x.audit)+" WHERE "+beforeO;
        auto both=gate+" AND "+AttemptExists(afterA)+" AND "+Exists(afterO);
        // Do not read this UPDATE's own target in a subquery. Its exact
        // pending WHERE is mandatory; state=255 forces CHECK rollback.
        auto finish="UPDATE ip_alt_allocation_intent SET state=CASE WHEN ("+both+
            ") THEN 2 ELSE 255 END,occurrence_sequence="+Number(x.sequence)+",attempt_id="+Number(x.attempt)+
            ",recovery_at="+Number(x.at)+",recovery_audit="+Binary(x.audit)+" WHERE "+pendingWhere;
        auto retained=*exact+" AND state=2 AND occurrence_sequence="+Number(x.sequence)+" AND attempt_id="+
            Number(x.attempt)+" AND recovery_at="+Number(x.at)+" AND BINARY recovery_audit="+Binary(x.audit);
        return SettlementPlan{pre,both+" AND "+intentExists(retained),{invalidate,abort,finish}};
    }

    // IPSI1 is the original immutable write-ahead payload, not a new
    // settlement request. Reject noncanonical, truncated, and trailing data.
    inline std::optional<NativeSourceMarkerSave> DecodeSettlementIntent(std::string_view bytes)
    {
        if (bytes.size()>16384 || bytes.substr(0,5)!="IPSI1") return std::nullopt;
        auto original=bytes; bytes.remove_prefix(5);
        auto parse=[](std::string_view v,U64& n)
        {
            if (v.empty() || (v.size()>1 && v.front()=='0')) return false;
            auto r=std::from_chars(v.data(),v.data()+v.size(),n);
            return r.ec==std::errc{} && r.ptr==v.data()+v.size();
        };
        auto take=[&](std::string& value,std::size_t limit)
        {
            auto colon=bytes.find(':'); U64 n=0;
            if (colon==std::string_view::npos || !parse(bytes.substr(0,colon),n) ||
                n>limit || n>bytes.size()-colon-1) return false;
            bytes.remove_prefix(colon+1);
            value=std::string(bytes.substr(0,static_cast<std::size_t>(n)));
            bytes.remove_prefix(static_cast<std::size_t>(n)); return true;
        };
        auto number=[&](auto& n)
        {
            std::string raw; U64 value=0;
            using N=std::decay_t<decltype(n)>;
            if (!take(raw,20) || !parse(raw,value) || value>std::numeric_limits<N>::max()) return false;
            n=static_cast<N>(value);return true;
        };
        NativeSourceMarkerSave x;
        auto& v=x.settlement; auto& c=v.credit;auto& s=c.start;auto& o=s.occurrence;
        U8 source=0;
        if (!number(o.domain) || !number(o.realmRevision) || !number(o.startedAt) ||
            !number(o.policyVersion) || !number(o.eventId) || !number(o.route) || !number(o.stage) ||
            !number(o.kind) || !take(o.requestKey,128) || !take(o.canonicalStart,1024) ||
            !number(s.sequence) || !number(s.generation) || !number(s.generationRevision) ||
            !number(s.commissionedAt) || !number(s.epoch) || !number(s.accountRevision) ||
            !number(s.characterRevision) || !number(s.startedAt) || !number(s.guid) || !number(s.account) ||
            !number(s.baselineVersion) || !take(s.baseline,2048) || !take(s.commissionAudit,128) ||
            !take(s.freshStart,2048) || !number(c.completed.completedAt) || !take(c.completed.exactProof,2048) ||
            !number(c.attempt) || !number(c.creditedAt) || !take(c.exactCredit,2048) ||
            !number(v.naturalRevision) || !number(v.previousHeadRevision) || !number(v.settledAt) ||
            !number(v.previousEvents) || !number(source) || source>1 || !bytes.empty()) return std::nullopt;
        c.completed.start=o;c.completed.sequence=s.sequence;x.sourceAlreadyPersisted=source==1;
        if (!BuildNativeSourceMarkerSettlement(x)) return std::nullopt;
        auto encoded=SettlementIntentPayload(x);
        return encoded && *encoded==original?std::optional<NativeSourceMarkerSave>{std::move(x)}:std::nullopt;
    }

    struct SettlementRecoveryConfirmed
    {
        ScopeSnapshot realm,account,character;
        GenerationSnapshot generation;
        std::string originalPayload;
        U64 at=0;
        std::string audit;
    };

    // Offline explicit audited disposition of an ALREADY committed effect.
    // It neither runs the settlement again nor reconstructs original ACK.
    // Exact current head/reward/event/attempt/completion evidence must match
    // the retained payload. Partial/missing/revoked/advanced/changed effects
    // remain blocked. External writer exclusion and operator authorization
    // are separate mandatory prerequisites; no live caller.
    inline std::optional<Step> BuildSettlementRecoveryConfirmed(SettlementRecoveryConfirmed const& x)
    {
        auto decoded=DecodeSettlementIntent(x.originalPayload);
        if (!decoded || x.audit.empty() || x.audit.size()>128) return std::nullopt;
        auto const& v=decoded->settlement;auto const& credit=v.credit;auto const& s=credit.start;auto const& o=s.occurrence;
        auto const& r=x.realm;auto const& a=x.account;auto const& c=x.character;auto const& g=x.generation;
        if (!Valid(r) || r.kind!=0 || r.state!=0 || !r.domain || *r.domain!=o.domain ||
            r.revision<=o.realmRevision || !Valid(a) || a.kind!=1 || a.id!=s.account ||
            a.state!=1 || a.revision!=s.accountRevision || !SuspendedOwner(c,g) ||
            c.id!=s.guid || c.account!=s.account || c.revision<=s.characterRevision ||
            c.naturalRevision!=v.naturalRevision+1 || g.id!=s.generation || g.state!=1 ||
            g.revision!=s.generationRevision || g.policy!=o.policyVersion ||
            g.baselineVersion!=s.baselineVersion || g.baseline!=s.baseline ||
            g.commissionAudit!=s.commissionAudit || g.commissionedAt!=s.commissionedAt ||
            x.at<r.changedAt || x.at<a.changedAt || x.at<c.changedAt || x.at<v.settledAt)
            return std::nullopt;
        std::string dataProof;
        if (!BuildRecipientSettlementImpl(v,true,decoded->sourceAlreadyPersisted,&dataProof) || dataProof.empty())
            return std::nullopt;
        auto exact="allocation_domain="+Number(o.domain)+" AND attempt_id="+Number(credit.attempt)+
            " AND occurrence_sequence="+Number(s.sequence)+" AND character_guid="+Number(s.guid)+
            " AND account_id="+Number(s.account)+" AND preparation_epoch="+Number(s.epoch)+
            " AND BINARY request_key="+Binary(o.requestKey)+" AND BINARY canonical_start="+Binary(o.canonicalStart)+
            " AND BINARY intent_payload="+Binary(x.originalPayload);
        auto exists=[](std::string const& w){return "EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE "+w+")";};
        auto gate=ScopeExists(r)+" AND "+ScopeExists(a)+" AND "+ScopeExists(c)+
            " AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE "+ExactOpenGeneration(g)+")"+
            " AND EXISTS (SELECT 1 FROM characters WHERE guid="+Number(s.guid)+" AND account="+Number(s.account)+" AND deleteDate IS NULL)"+
            " AND NOT EXISTS (SELECT 1 FROM characters WHERE online<>0)"+
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation) AND "+dataProof;
        auto pending=exact+" AND state=0 AND recovery_at IS NULL AND recovery_audit IS NULL";
        auto terminal=exact+" AND state=2 AND recovery_at="+Number(x.at)+" AND BINARY recovery_audit="+Binary(x.audit);
        auto sql="UPDATE ip_alt_settlement_intent SET state=2,recovery_at="+Number(x.at)+
            ",recovery_audit="+Binary(x.audit)+" WHERE "+pending+" AND "+gate;
        return Step{gate+" AND "+exists(pending),sql,gate+" AND "+exists(terminal)};
    }
}
