// CosmicCuddle - proposed disposable no-debit terminal, unchanged image only.
// Outcome 5 is a FIXTURE-ONLY proposal, not an approved production ABI.
#pragma once
#include "RepairNoDebitFenceFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    class RepairNoDebitTerminalFixtureSql
    {
        using Q=FrozenRepairQuoteFixtureSql;
        using F=RepairNoDebitFenceFixtureSql;
        using S=ManagedRepairFixtureSql;
        using A=ManagedCharacterAdmissionSql;
        friend class ManagedCharacterCoordinator;
        friend struct RepairNoDebitTerminalFixtureAccess; // isolated connector executable only
        static constexpr unsigned FixtureNoDebit=5;

        static std::string TerminalImage(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation,uint64 resolvedAt)
        {
            auto p=Q::BoundPlan(q,attempt);
            if (!operation || !resolvedAt || resolvedAt<p.prepared)
                throw std::invalid_argument("invalid no-debit terminal identity");
            auto const& f=p.fence; auto const& k=f.key;
            return A::Current(S::Next(p))+" AND "+S::Intent(p)+" AND "+
                S::ClearPurchase(p)+" AND "+S::ExactImage(p,false)+" AND "+F::Evidence(q,attempt,operation)+
                StringFormat(" AND EXISTS (SELECT 1 FROM repair_fixture_quote WHERE attempt_id={} AND request_id={}"
                    " AND attachment_generation={} AND activated_at={} AND npc_entry={} AND map_id={} AND instance_id={}"
                    " AND profile_image=BINARY '{}')"
                    " AND EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE attempt_id={} AND guid={}"
                    " AND service_kind=4 AND npc_guid={} AND offer_id=0 AND quantity=1 AND copper={} AND balance_before={}"
                    " AND prepared_at={} AND resolution={} AND resolved_at={} AND open_guid IS NULL"
                    " AND reviewer_guid IS NULL AND review_note IS NULL)"
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})"
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_reconciliation WHERE attempt_id={})"
                    " AND NOT EXISTS (SELECT 1 FROM repair_fixture_terminal WHERE attempt_id={})",
                    attempt,q.request,q.attachmentGeneration,q.activatedAt,q.npcEntry,q.map,q.instance,Q::ProfileImage(q),
                    attempt,k.guid,p.npc,p.cost,p.beforeMoney,p.prepared,FixtureNoDebit,resolvedAt,attempt,attempt,attempt);
        }

        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation,uint64 resolvedAt)
        {
            auto p=Q::BoundPlan(q,attempt);
            auto const& f=p.fence; auto const& k=f.key;
            auto post=TerminalImage(q,attempt,operation,resolvedAt);
            auto tx=CharacterDatabase.BeginTransaction();
            // Same owner-first ordering as original effect/fence. This
            // no-op UPDATE locks the exact current owner, not a ROW_COUNT
            // assertion. Subsequent proof must positively match it.
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}",
                k.guid,k.account,f.epoch,f.revision+1));
            // Reference the complete immutable fence identity, not merely
            // the attempt. Original quoted copper remains in the journal.
            tx->Append(StringFormat("INSERT INTO repair_fixture_no_debit_terminal"
                " (attempt_id,guid,account_id,epoch,prior_revision,fenced_revision,request_id,attachment_generation,operation_id,actual_debit,resolved_at)"
                " VALUES ({},{},{},{},{},IF(({}),{},NULL),{},{},{},0,{})",
                attempt,k.guid,k.account,f.epoch,f.revision,F::Proof(q,attempt,operation),
                f.revision+1,q.request,q.attachmentGeneration,operation,resolvedAt));
            // Exact original journal CAS. Human resolution may win;
            // never overwrite it. Immediately consume changed row count.
            tx->Append(StringFormat("UPDATE naxx_challenge_payment_attempt SET resolution={},resolved_at={}"
                " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={} AND offer_id=0"
                " AND quantity=1 AND copper={} AND balance_before={} AND prepared_at={}"
                " AND resolution=0 AND open_guid={} AND resolved_at IS NULL AND reviewer_guid IS NULL AND review_note IS NULL",
                FixtureNoDebit,resolvedAt,attempt,k.guid,p.npc,p.cost,p.beforeMoney,p.prepared,k.guid));
            tx->Append(StringFormat("UPDATE repair_fixture_no_debit_terminal"
                " SET resolved_at=IF(ROW_COUNT()=1 AND ({}),resolved_at,NULL) WHERE attempt_id={}",post,attempt));
            return tx;
        }

    public:
        static std::string Proof(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 operation,uint64 resolvedAt)
        {
            auto const& f=q.preimage.fence; auto const& k=f.key;
            return TerminalImage(q,attempt,operation,resolvedAt)+
                StringFormat(" AND EXISTS (SELECT 1 FROM repair_fixture_no_debit_terminal"
                    " WHERE attempt_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                    " AND fenced_revision={} AND request_id={} AND attachment_generation={} AND operation_id={}"
                    " AND actual_debit=0 AND resolved_at={})",
                    attempt,k.guid,k.account,f.epoch,f.revision,f.revision+1,q.request,q.attachmentGeneration,operation,resolvedAt);
        }
    };
}
