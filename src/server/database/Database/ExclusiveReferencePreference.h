// CosmicCuddle — free reference preference; no paid service or progression effect.
#pragma once
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryResult.h"
#include <limits>
#include <optional>

namespace Acore::CharacterWriteOrdering::ExclusiveReferencePreference
{
    using Result=decltype(CharacterDatabase)::ExclusiveIdleResult;
    struct Plan
    {
        uint32 guid,account;
        uint8 priorMode;
        uint32 priorReference;
        uint64 priorRevision; // zero means no row
        uint8 requestedMode; // automatic, audited manual, or unlinked
        uint32 requestedReference=0;
        uint64 authorizationRevision=0;
    };

    inline bool Valid(Plan const& p)
    {
        return p.guid && p.account &&
            ((p.requestedMode==1 && p.requestedReference && p.requestedReference!=p.guid && p.authorizationRevision) ||
             ((p.requestedMode==0 || p.requestedMode==2) && !p.requestedReference && !p.authorizationRevision)) &&
            p.priorRevision<std::numeric_limits<uint64>::max() &&
            (p.priorRevision==0 ? p.priorMode==0 && !p.priorReference :
                (p.priorMode==1 ? p.priorReference && p.priorReference!=p.guid :
                    (p.priorMode==0 || p.priorMode==2) && !p.priorReference));
    }

    inline std::string Owner(Plan const& p)
    {
        return Acore::StringFormat(
            "EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL)"
            " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid={})"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",
            p.guid,p.account,p.guid,p.guid);
    }

    inline std::string ReferenceProof(Plan const& p)
    {
        if (p.requestedMode!=1) return "";
        return Acore::StringFormat(
            " AND EXISTS (SELECT 1 FROM ip_alt_legacy_authorization a"
            " JOIN characters c ON c.guid=a.character_guid AND c.account=a.account_id"
            " WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL"
            " AND a.revision={} AND a.revoked=0 AND a.approved_at>0"
            " AND a.ceiling BETWEEN 1 AND 18 AND a.earned_final_mask BETWEEN 0 AND 3"
            " AND OCTET_LENGTH(a.audit_reference) BETWEEN 1 AND 128"
            " AND EXISTS (SELECT 1 FROM character_queststatus_rewarded q WHERE q.guid=c.guid"
            " AND q.quest=66000+a.ceiling AND q.active=1)"
            " AND ((a.earned_final_mask & 1)=0 OR (a.ceiling>=7 AND EXISTS"
            " (SELECT 1 FROM character_queststatus_rewarded q WHERE q.guid=c.guid AND q.quest=66007 AND q.active=1)))"
            " AND ((a.earned_final_mask & 2)=0 OR (a.ceiling>=13 AND EXISTS"
            " (SELECT 1 FROM character_queststatus_rewarded q WHERE q.guid=c.guid AND q.quest=66013 AND q.active=1)))"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation x WHERE x.buyer_guid=c.guid))",
            p.requestedReference,p.account,p.authorizationRevision);
    }

    inline std::string ReferenceValue(Plan const& p)
    {
        return p.requestedReference?std::to_string(p.requestedReference):"NULL";
    }

    inline std::string Prior(Plan const& p)
    {
        return Acore::StringFormat("buyer_guid={} AND mode={} AND revision={} AND reference_guid {}",
            p.guid,p.priorMode,p.priorRevision,p.priorReference?
                Acore::StringFormat("={}",p.priorReference):std::string("IS NULL"));
    }

    inline std::string Fresh(Plan const& p)
    {
        return Owner(p)+ReferenceProof(p)+" AND "+(p.priorRevision?
            "EXISTS (SELECT 1 FROM ip_alt_reference WHERE "+Prior(p)+")":
            Acore::StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={})",p.guid));
    }

    inline std::string Saved(Plan const& p)
    {
        return Owner(p)+ReferenceProof(p)+Acore::StringFormat(
            " AND EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={} AND mode={} AND reference_guid <=> {} AND revision={})",
            p.guid,p.requestedMode,ReferenceValue(p),p.priorRevision+1);
    }

    inline std::optional<Plan> Decode(uint32 guid,uint32 account,uint8 requestedMode,QueryResult const& row,
        uint32 requestedReference=0,uint64 authorizationRevision=0)
    {
        if (!row || row->GetRowCount()!=1) return std::nullopt;
        auto* f=row->Fetch();
        bool absent=f[0].IsNull() && f[1].IsNull() && f[2].IsNull();
        if (!absent && (f[0].IsNull() || f[2].IsNull() || !f[2].Get<uint64>() ||
            (f[0].Get<uint8>()==1 ? f[1].IsNull() : !f[1].IsNull()))) return std::nullopt;
        Plan p{guid,account,absent?uint8(0):f[0].Get<uint8>(),f[1].IsNull()?0:f[1].Get<uint32>(),
            absent?0:f[2].Get<uint64>(),requestedMode,requestedReference,authorizationRevision};
        if (!Valid(p)) return std::nullopt;
        return p;
    }

    inline std::string ReadSql(uint32 guid,uint32 account)
    {
        Plan p{guid,account,0,0,0,0};
        return Acore::StringFormat(
            "SELECT r.mode,r.reference_guid,r.revision FROM characters c"
            " LEFT JOIN ip_alt_reference r ON r.buyer_guid=c.guid WHERE c.guid={} AND c.account={} AND {}",
            guid,account,Owner(p));
    }

    // Atomic CAS on the independent preference row. No Player state,
    // receipts, gold, quest grants, entitlement changes or save calls.
    // No automatic retry after an uncertain result.
    inline Result Submit(Plan const& p)
    {
        if (!Valid(p)) return Result::PreconditionRejected;
        auto tx=CharacterDatabase.BeginTransaction();
        if (p.priorRevision)
            tx->Append(Acore::StringFormat(
                "UPDATE ip_alt_reference SET mode={},reference_guid={},revision={} WHERE {} AND {}",
                p.requestedMode,ReferenceValue(p),p.priorRevision+1,Prior(p),Owner(p)+ReferenceProof(p)));
        else
            tx->Append(Acore::StringFormat(
                "INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision)"
                " SELECT {},{},{},1 FROM DUAL WHERE {}",
                p.guid,p.requestedMode,ReferenceValue(p),Owner(p)+ReferenceProof(p)));
        return CharacterDatabase.TryExclusiveIdleTransactionOnce(Fresh(p),tx,Saved(p));
    }

    // Initialization is not a preference change. Only a positively
    // decoded absent row may enter the existing insert-only CAS.
    inline Result InitializeDefault(Plan const& p)
    {
        if (p.priorRevision || p.requestedMode!=0 || !Valid(p))
            return Result::PreconditionRejected;
        return Submit(p);
    }
}
