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
        uint8 requestedMode; // automatic or unlinked, never manual here
    };

    inline bool Valid(Plan const& p)
    {
        return p.guid && p.account && (p.requestedMode==0 || p.requestedMode==2) &&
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

    inline std::string Prior(Plan const& p)
    {
        return Acore::StringFormat("buyer_guid={} AND mode={} AND revision={} AND reference_guid {}",
            p.guid,p.priorMode,p.priorRevision,p.priorReference?
                Acore::StringFormat("={}",p.priorReference):std::string("IS NULL"));
    }

    inline std::string Fresh(Plan const& p)
    {
        return Owner(p)+" AND "+(p.priorRevision?
            "EXISTS (SELECT 1 FROM ip_alt_reference WHERE "+Prior(p)+")":
            Acore::StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={})",p.guid));
    }

    inline std::string Saved(Plan const& p)
    {
        return Owner(p)+Acore::StringFormat(
            " AND EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={} AND mode={} AND reference_guid IS NULL AND revision={})",
            p.guid,p.requestedMode,p.priorRevision+1);
    }

    inline std::optional<Plan> Decode(uint32 guid,uint32 account,uint8 requestedMode,QueryResult const& row)
    {
        if (!row || row->GetRowCount()!=1) return std::nullopt;
        auto* f=row->Fetch();
        bool absent=f[0].IsNull() && f[1].IsNull() && f[2].IsNull();
        if (!absent && (f[0].IsNull() || f[2].IsNull() || !f[2].Get<uint64>() ||
            (f[0].Get<uint8>()==1 ? f[1].IsNull() : !f[1].IsNull()))) return std::nullopt;
        Plan p{guid,account,absent?uint8(0):f[0].Get<uint8>(),f[1].IsNull()?0:f[1].Get<uint32>(),
            absent?0:f[2].Get<uint64>(),requestedMode};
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
                "UPDATE ip_alt_reference SET mode={},reference_guid=NULL,revision={} WHERE {} AND {}",
                p.requestedMode,p.priorRevision+1,Prior(p),Owner(p)));
        else
            tx->Append(Acore::StringFormat(
                "INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision)"
                " SELECT {},{},NULL,1 FROM DUAL WHERE {}",
                p.guid,p.requestedMode,Fresh(p)));
        return CharacterDatabase.TryExclusiveIdleTransactionOnce(Fresh(p),tx,Saved(p));
    }
}
