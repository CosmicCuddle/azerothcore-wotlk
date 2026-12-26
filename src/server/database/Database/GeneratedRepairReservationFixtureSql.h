// CosmicCuddle - disposable generated-key binding proof only.
// No full quote/profile adapter, payment effect, runtime caller or release.
#pragma once
#include "SharedServiceAdmissionFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    class GeneratedRepairReservationFixtureSql
    {
    public:
        // No attempt ID exists before the original DB INSERT. The existing
        // fixture preimage is reused; its legacy effect builder still
        // requires offer_id=item and cannot execute this zero-offer journal.
        static bool Valid(ManagedRepairFixture const& p)
        { return !p.attempt && ManagedRepairFixtureSql::ValidPreimage(p); }

        static CharacterDatabaseTransaction Build(ManagedRepairFixture const& p)
        {
            Check(p);
            using S=ManagedRepairFixtureSql;
            auto const& f=p.fence; auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=IF(({}),revision,NULL)"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}",
                ManagedCharacterAdmissionSql::ClearSharedChallengeHold(k.guid),k.guid,k.account,f.epoch,f.revision));
            auto guard=ManagedCharacterAdmissionSql::Current(f)+" AND "+S::ClearPurchase(p)+" AND "+S::ExactImage(p,false);
            // Original AUTO_INCREMENT is the only allocator. These two
            // consecutive statements run on the SAME worker connection
            // inside ExecuteTransactionOnce; no other insert intervenes.
            // Require single inserted row, nonzero generated key, FK and
            // unique original epoch/revision. Failure rolls back both.
            tx->Append(StringFormat("INSERT INTO naxx_challenge_payment_attempt"
                " (guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)"
                " VALUES (IF(({}),{},NULL),4,{},0,1,{},{},{})",
                guard,k.guid,p.npc,p.cost,p.beforeMoney,p.prepared));
            tx->Append(StringFormat("INSERT INTO repair_fixture_intent"
                " (attempt_id,guid,account_id,epoch,prior_revision,claim_token,npc_guid,"
                "item_guid,item_entry,slot,before_money,cost,before_durability,after_durability,prepared_at)"
                " VALUES (IF(ROW_COUNT()=1 AND LAST_INSERT_ID()>0,LAST_INSERT_ID(),NULL),{},{},{},{},UNHEX('{}'),"
                "{},{},{},{},{},{},{},{},{})",
                k.guid,k.account,f.epoch,f.revision,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared));
            return tx;
        }

        // Read back the exact uniquely bound original intent, not a
        // connection-local ID from another connection or arbitrary open row.
        // This is observational; no authority to execute a payment.
        static std::string BoundAttemptQuery(ManagedRepairFixture const& p)
        {
            Check(p);
            using S=ManagedRepairFixtureSql;
            return HistoricalOpenAttemptQuery(p)+StringFormat(
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt r WHERE r.attempt_id=i.attempt_id)"
                " AND {} AND {} AND {}",
                ManagedCharacterAdmissionSql::Current(p.fence),S::ClearPurchase(p),S::ExactImage(p,false));
        }

        static std::optional<uint64> DecodeBoundAttempt(QueryResult row)
        {
            if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=1 || row->Fetch()[0].IsNull()) return std::nullopt;
            auto id=row->Fetch()[0].Get<uint64>();
            return id?std::optional<uint64>{id}:std::nullopt;
        }

        static std::optional<uint64> ReadBoundAttempt(ManagedRepairFixture const& p,bool originalAcknowledged)
        {
            if (!originalAcknowledged || !Valid(p)) return std::nullopt;
            return DecodeBoundAttempt(CharacterDatabase.Query(BoundAttemptQuery(p)));
        }

        static QueryCallback ReadBoundAttemptAsync(ManagedRepairFixture const& p)
        { return CharacterDatabase.AsyncQuery(BoundAttemptQuery(p)); }

    private:
        friend class FrozenRepairQuoteFixtureSql;
        // Original stored identity only. No current owner/image, receipt or
        // outcome proof. An open journal can already have a committed effect.
        static std::string HistoricalOpenAttemptQuery(ManagedRepairFixture const& p)
        {
            Check(p);
            auto const& f=p.fence; auto const& k=f.key;
            return StringFormat(
                "SELECT i.attempt_id FROM repair_fixture_intent i"
                " JOIN naxx_challenge_payment_attempt j ON j.attempt_id=i.attempt_id"
                " WHERE i.guid={} AND i.account_id={} AND i.epoch={} AND i.prior_revision={}"
                " AND i.claim_token=UNHEX('{}') AND i.npc_guid={} AND i.item_guid={} AND i.item_entry={} AND i.slot={}"
                " AND i.before_money={} AND i.cost={} AND i.before_durability={} AND i.after_durability={} AND i.prepared_at={}"
                " AND j.guid=i.guid AND j.service_kind=4 AND j.npc_guid=i.npc_guid AND j.offer_id=0"
                " AND j.quantity=1 AND j.copper=i.cost AND j.balance_before=i.before_money"
                " AND j.prepared_at=i.prepared_at AND j.resolution=0 AND j.open_guid=i.guid",
                k.guid,k.account,f.epoch,f.revision,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared);
        }

        static void Check(ManagedRepairFixture const& p)
        { if (!Valid(p)) throw std::invalid_argument("invalid generated repair reservation"); }
    };
}
