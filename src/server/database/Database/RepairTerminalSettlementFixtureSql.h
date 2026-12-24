#pragma once
#include "RepairReconciliationEvidenceFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    // Disposable design only. Requires jointly reviewed fixture schema.
    // No runtime caller, release authority or migration.
    class RepairTerminalSettlementFixtureSql
    {
        friend class ManagedCharacterCoordinator;
        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 resolvedAt)
        {
            auto const& p=q.preimage;
            if (!attempt || resolvedAt<p.prepared)
                throw std::invalid_argument("invalid terminal settlement identity");
            auto proof=RepairReconciliationEvidenceFixtureSql::Proof(q,attempt);
            auto tx=CharacterDatabase.BeginTransaction();
            // Insert exact evidence reference first; a false proof fails NOT NULL.
            tx->Append(Acore::StringFormat(
                "INSERT INTO repair_fixture_terminal (attempt_id,evidence_attempt,resolved_at)"
                " VALUES ({},IF(({}),{},NULL),{})",attempt,proof,attempt,resolvedAt));
            // CAS original journal; never overwrite human resolution.
            tx->Append(Acore::StringFormat(
                "UPDATE naxx_challenge_payment_attempt SET resolution=4,resolved_at={}"
                " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={}"
                " AND offer_id=0 AND quantity=1 AND copper={} AND balance_before={}"
                " AND prepared_at={} AND resolution=0 AND open_guid={}"
                " AND reviewer_guid IS NULL AND review_note IS NULL AND resolved_at IS NULL",
                resolvedAt,attempt,p.fence.key.guid,p.npc,p.cost,p.beforeMoney,p.prepared,p.fence.key.guid));
            // Assert exactly one changed row immediately; rollback reference
            // as well if a competing human resolution won the CAS.
            tx->Append(Acore::StringFormat(
                "UPDATE repair_fixture_terminal SET evidence_attempt=IF(ROW_COUNT()=1,evidence_attempt,NULL)"
                " WHERE attempt_id={}",attempt));
            return tx;
        }

    public:
        static std::string Proof(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 resolvedAt)
        {
            auto const& f=q.preimage.fence;
            return FrozenRepairQuoteFixtureSql::TerminalEffectProof(q,attempt,resolvedAt)+
                Acore::StringFormat(
                    " AND EXISTS (SELECT 1 FROM repair_fixture_terminal t"
                    " JOIN repair_fixture_reconciliation e ON e.attempt_id=t.evidence_attempt"
                    " WHERE t.attempt_id={} AND t.evidence_attempt={} AND t.resolved_at={}"
                    " AND e.guid={} AND e.account_id={} AND e.epoch={}"
                    " AND e.settled_revision={} AND e.request_id={})",
                    attempt,attempt,resolvedAt,f.key.guid,f.key.account,f.epoch,f.revision+1,q.request);
        }
    };
}
