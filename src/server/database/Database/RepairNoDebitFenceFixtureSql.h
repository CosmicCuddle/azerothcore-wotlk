// CosmicCuddle - disposable no-debit fence candidate, not terminal settlement.
// Explicit isolated coordinator continuation only; no migration, activation, takeover or release.
#pragma once
#include "FrozenRepairQuoteFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    class RepairNoDebitFenceFixtureSql
    {
        using Q=FrozenRepairQuoteFixtureSql;
        using S=ManagedRepairFixtureSql;
        using A=ManagedCharacterAdmissionSql;
        friend class ManagedCharacterCoordinator;
        friend class RepairNoDebitTerminalFixtureSql;
        friend struct RepairNoDebitFenceFixtureAccess;

        // Only the original revision and unchanged, online persisted
        // preimage are supported. Current pricing need not match the
        // frozen quote. No inference from missing rows or price changes.
        static std::string Candidate(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            auto p=Q::BoundPlan(q,attempt);
            return StringFormat("{} IN ({})",attempt,Q::HistoricalOpenQuery(q))+
                " AND "+S::ClearPurchase(p)+" AND "+S::ExactImage(p,false)+
                StringFormat(" AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})"
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_reconciliation WHERE attempt_id={})"
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_terminal WHERE attempt_id={})",
                    attempt,attempt,attempt);
        }

        // The canonical effect CAS and this fence CAS compete for the same
        // exact owner revision. An effect that committed first defeats
        // this fence; a fence that commits first defeats the old effect.
        // No journal state is changed, no money/item writes, no staff
        // outcome overwritten, no release. Original lane/drain/strict
        // schema and positive acknowledged/readback authority still
        // required at a future caller; this builder supplies none.
        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation)
        {
            if (!operation) throw std::invalid_argument("missing original repair operation");
            auto p=Q::BoundPlan(q,attempt);
            auto const& f=p.fence; auto const& k=f.key;
            auto const guard=Candidate(q,attempt);
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,guard));
            // Immediately consume the original CAS row count. A failed
            // CAS must roll back the entire transaction, not return an
            // empty successful insert. FK binds the original intent.
            tx->Append(StringFormat("INSERT INTO repair_fixture_no_debit_fence"
                " (attempt_id,guid,account_id,epoch,prior_revision,fenced_revision,request_id,attachment_generation,operation_id)"
                " VALUES ({},{},{},{},{},IF(ROW_COUNT()=1,{},NULL),{},{},{})",
                attempt,k.guid,k.account,f.epoch,f.revision,f.revision+1,q.request,q.attachmentGeneration,operation));
            // Recheck exact post-fence image before commit. Do not select
            // from the target fence table within this UPDATE.
            auto const post=A::Current(S::Next(p))+" AND "+guard;
            tx->Append(StringFormat("UPDATE repair_fixture_no_debit_fence"
                " SET fenced_revision=IF(({}),fenced_revision,NULL) WHERE attempt_id={}",post,attempt));
            return tx;
        }

        static std::string Evidence(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation)
        {
            if (!operation) throw std::invalid_argument("missing original repair operation");
            auto p=Q::BoundPlan(q,attempt);
            auto const& f=p.fence; auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM repair_fixture_no_debit_fence"
                " WHERE attempt_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND fenced_revision={} AND request_id={} AND attachment_generation={} AND operation_id={})",
                attempt,k.guid,k.account,f.epoch,f.revision,f.revision+1,q.request,q.attachmentGeneration,operation);
        }

    public:
        // Fresh observation only. Later mutation or staff resolution may
        // invalidate it. A false/failed read is not proof of absence;
        // a true read is not a terminal outcome or local reconciliation.
        static std::string Proof(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation)
        {
            if (!operation) throw std::invalid_argument("missing original repair operation");
            auto p=Q::BoundPlan(q,attempt);
            return A::Current(S::Next(p))+" AND "+Candidate(q,attempt)+" AND "+Evidence(q,attempt,operation);
        }
    };
}
