/*
 * CosmicCuddle - managed money-only save SQL candidate.
 * No runtime routing yet. NOT a replacement for an inventory, mail, trade,
 * quest reward or full/final save; splitting those transactions is unsafe.
 * Requires exclusive managed writer coverage and immutable captured intent.
 */
#pragma once
#include "ManagedCharacterAdmissionSql.h"
#include "CharacterSessionLeases.h"

namespace Acore::CharacterWriteOrdering
{
    struct ManagedMoneySave
    {
        DurableCharacterFence fence;
        uint64 saveId;
        uint32 before;
        uint32 requested;
    };

    class ManagedCharacterSaveSql
    {
    public:
        static bool Valid(ManagedMoneySave const& s)
        {
            return ManagedCharacterAdmissionSql::Valid(s.fence) && s.saveId &&
                s.fence.revision<std::numeric_limits<uint64>::max();
        }

        static std::string ExactMoney(ManagedMoneySave const& s,uint32 amount)
        {
            auto const& k=s.fence.key;
            return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND money={})",
                k.guid,k.account,amount);
        }

        static std::string ClearPurchase(ManagedMoneySave const& s)
        {
            return StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",s.fence.key.guid);
        }

        static DurableCharacterFence SettledFence(ManagedMoneySave const& s)
        {
            if (!Valid(s)) throw std::invalid_argument("invalid managed money save");
            auto next=s.fence;
            ++next.revision;
            return next;
        }

        // The effect and positive no-effect fence compete for the original
        // revision. A journal is inserted only if the CAS matched; strict
        // schema constraints cause the whole transaction to roll back on
        // failure. No automatic replay or refund.
        static CharacterDatabaseTransaction Build(ManagedMoneySave const& s,MutationOutcome outcome)
        {
            if (!Valid(s) || (outcome!=MutationOutcome::VerifiedCommit && outcome!=MutationOutcome::VerifiedNoEffect))
                throw std::invalid_argument("invalid managed money save");
            bool apply=outcome==MutationOutcome::VerifiedCommit;
            auto const& f=s.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,ClearPurchase(s),ExactMoney(s,s.before)));
            // Must immediately follow the CAS; zero rows is not success.
            tx->Append(StringFormat("INSERT INTO cosmic_character_money_save(save_id,guid,account_id,epoch,"
                "prior_revision,settled_revision,claim_token,outcome,before_money,requested_money)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),IF(ROW_COUNT()=1,{},NULL),{},{})",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,apply?1:2,s.before,s.requested));
            if (apply)
            {
                auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
                stmt->SetData(0,s.requested);
                stmt->SetData(1,k.guid);
                tx->Append(stmt);
            }
            tx->Append(StringFormat("INSERT INTO cosmic_character_money_save_check(save_id,ok)"
                " VALUES ({},IF(({}),1,0))",s.saveId,
                ManagedCharacterAdmissionSql::Current(SettledFence(s))+" AND "+ClearPurchase(s)+" AND "+
                    ExactMoney(s,apply?s.requested:s.before)));
            return tx;
        }

        // Positive exact proof is required even if the SQL future returned
        // success. Do not infer no effect from missing journal or query error.
        static std::string Proof(ManagedMoneySave const& s,MutationOutcome outcome)
        {
            if (!Valid(s) || (outcome!=MutationOutcome::VerifiedCommit && outcome!=MutationOutcome::VerifiedNoEffect))
                throw std::invalid_argument("invalid managed money save proof");
            bool apply=outcome==MutationOutcome::VerifiedCommit;
            auto const& f=s.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_money_save j"
                " JOIN cosmic_character_money_save_check c ON c.save_id=j.save_id AND c.ok=1"
                " WHERE j.save_id={} AND j.guid={} AND j.account_id={} AND j.epoch={}"
                " AND j.prior_revision={} AND j.settled_revision={} AND j.claim_token=UNHEX('{}')"
                " AND j.outcome={} AND j.before_money={} AND j.requested_money={})",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,apply?1:2,s.before,s.requested)+
                " AND "+ManagedCharacterAdmissionSql::Current(SettledFence(s))+" AND "+ClearPurchase(s)+
                " AND "+ExactMoney(s,apply?s.requested:s.before);
        }

        static QueryCallback ReadProof(ManagedMoneySave const& s,MutationOutcome outcome)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(s,outcome)));
        }

        static bool DecodeProof(QueryResult row)
        {
            return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
        }
    };
}
