// CosmicCuddle: read-only pending settlement inventory for operator review.
// Structural observations, NOT original COMMIT acknowledgement or proof
// of entitlement. Never authorizes clearing an intent, retry, or activation.
#pragma once
#include "AltProgressionTrustedSaveSql.h"
#include <vector>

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
}
