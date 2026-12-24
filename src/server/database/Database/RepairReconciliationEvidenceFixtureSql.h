#pragma once
#include "FrozenRepairQuoteFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    // Disposable candidate only. A matching database postimage is NOT
    // evidence of local reconciliation. Only the original coordinator's
    // successful one-shot owner callback may eventually invoke this builder.
    // No caller, publication, terminal transition or release is provided.
    class RepairReconciliationEvidenceFixtureSql
    {
    private:
        friend class ManagedCharacterCoordinator;
        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            auto proof=FrozenRepairQuoteFixtureSql::EffectProof(q,attempt);
            auto const& f=q.preimage.fence;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(Acore::StringFormat(
                "INSERT INTO repair_fixture_reconciliation"
                " (attempt_id,guid,account_id,epoch,settled_revision,request_id)"
                " VALUES (IF(({}),{},NULL),{},{},{},{},{})",
                proof,attempt,f.key.guid,f.key.account,f.epoch,f.revision+1,q.request));
            return tx;
        }

    public:
        static std::string Proof(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            auto proof=FrozenRepairQuoteFixtureSql::EffectProof(q,attempt);
            auto const& f=q.preimage.fence;
            return proof+Acore::StringFormat(
                " AND EXISTS (SELECT 1 FROM repair_fixture_reconciliation"
                " WHERE attempt_id={} AND guid={} AND account_id={} AND epoch={}"
                " AND settled_revision={} AND request_id={})",
                attempt,f.key.guid,f.key.account,f.epoch,f.revision+1,q.request);
        }
    };
}
