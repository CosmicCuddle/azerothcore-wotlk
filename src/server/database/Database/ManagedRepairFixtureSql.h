// CosmicCuddle - first shared repair SQL candidate, disposable fixture only.
// Not a service ABI, updater migration or activation. No arbitrary SQL input.
// Original Challenge attempt remains open; no invented reviewer or resolution.
#pragma once
#include "ManagedCharacterSaveSql.h"

namespace Acore::CharacterWriteOrdering
{
    struct ManagedRepairFixture
    {
        DurableCharacterFence fence;
        uint64 attempt, npc, prepared;
        uint32 item, entry, beforeMoney, cost;
        uint16 durability, maximum;
        uint8 slot; // initial clean equipped-slot proof, persisted bag=0
    };

    class ManagedRepairFixtureSql
    {
    public:
        static bool ValidPreimage(ManagedRepairFixture const& p)
        {
            return ManagedCharacterAdmissionSql::Valid(p.fence) &&
                p.fence.revision < std::numeric_limits<uint64>::max() &&
                p.npc && p.prepared && p.item && p.entry &&
                p.slot<19 && p.cost && p.cost<=p.beforeMoney &&
                p.beforeMoney<=2147483646u && p.durability<p.maximum;
        }

        static bool Valid(ManagedRepairFixture const& p)
        { return p.attempt && ValidPreimage(p); }

        static bool Same(ManagedRepairFixture const& a,ManagedRepairFixture const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch &&
                a.fence.revision==b.fence.revision && a.attempt==b.attempt && a.npc==b.npc &&
                a.prepared==b.prepared && a.item==b.item && a.entry==b.entry &&
                a.beforeMoney==b.beforeMoney && a.cost==b.cost &&
                a.durability==b.durability && a.maximum==b.maximum && a.slot==b.slot;
        }

        static DurableCharacterFence Next(ManagedRepairFixture const& p)
        {
            Check(p);
            auto next=p.fence; ++next.revision; return next;
        }

        // Synthetic fixture mapping only; Challenge owns the actual quote
        // and service-specific journal ABI. The original hold stays open.
        static std::string OpenAttempt(ManagedRepairFixture const& p)
        {
            Check(p);
            return StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt"
                " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={}"
                " AND offer_id={} AND quantity=1 AND copper={} AND balance_before={}"
                " AND prepared_at={} AND resolution=0 AND open_guid={})",
                p.attempt,p.fence.key.guid,p.npc,p.item,p.cost,p.beforeMoney,p.prepared,p.fence.key.guid);
        }

        static std::string ExactImage(ManagedRepairFixture const& p,bool after)
        {
            if (!ValidPreimage(p)) throw std::invalid_argument("invalid repair preimage");
            auto guid=p.fence.key.guid;
            return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={}"
                " AND deleteDate IS NULL AND online=1 AND money={})"
                " AND EXISTS (SELECT 1 FROM item_instance i JOIN character_inventory v ON v.item=i.guid"
                " WHERE i.guid={} AND i.itemEntry={} AND i.owner_guid={} AND i.durability={}"
                " AND v.guid={} AND v.bag=0 AND v.slot={})"
                " AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid={})"
                " AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid={})",
                guid,p.fence.key.account,after?p.beforeMoney-p.cost:p.beforeMoney,
                p.item,p.entry,guid,after?p.maximum:p.durability,guid,static_cast<unsigned>(p.slot),
                p.item,p.item,p.item);
        }

        static std::string ClearPurchase(ManagedRepairFixture const& p)
        {
            if (!ValidPreimage(p)) throw std::invalid_argument("invalid repair preimage");
            return StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",p.fence.key.guid);
        }

        // Immutable pre-effect evidence in the disposable fixture. This is
        // not another ownership slot and is never automatically deleted.
        static std::string Intent(ManagedRepairFixture const& p)
        {
            Check(p);
            auto const& f=p.fence; auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM repair_fixture_intent WHERE attempt_id={}"
                " AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND claim_token=UNHEX('{}') AND npc_guid={} AND item_guid={} AND item_entry={} AND slot={}"
                " AND before_money={} AND cost={} AND before_durability={} AND after_durability={} AND prepared_at={})",
                p.attempt,k.guid,k.account,f.epoch,f.revision,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared);
        }

        static std::string Receipt(ManagedRepairFixture const& p)
        {
            Check(p);
            auto const& f=p.fence; auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={}"
                " AND guid={} AND account_id={} AND epoch={} AND prior_revision={} AND settled_revision={}"
                " AND claim_token=UNHEX('{}') AND npc_guid={} AND item_guid={} AND item_entry={} AND slot={}"
                " AND before_money={} AND cost={} AND before_durability={} AND after_durability={} AND prepared_at={})",
                p.attempt,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared);
        }

        static std::string Proof(ManagedRepairFixture const& p)
        {
            return ManagedCharacterAdmissionSql::Current(Next(p))+" AND "+OpenAttempt(p)+" AND "+
                ClearPurchase(p)+" AND "+ExactImage(p,true)+" AND "+Receipt(p);
        }

        // Caller must have real exclusive writer/drain and strict schema
        // evidence. This builder does not create that evidence. No retry.
        // Unlike the Python fixture, no temporary tables: pooled connection
        // lifetime is not a transaction-local assertion namespace.
        static CharacterDatabaseTransaction Build(ManagedRepairFixture const& p,bool requireIntent=false)
        {
            Check(p);
            return BuildChecked(p,OpenAttempt(p),requireIntent?Intent(p):std::string{});
        }

        static QueryCallback ReadProof(ManagedRepairFixture const& p)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p)));
        }

    private:
        // Only the typed frozen quote adapter may supply canonical guards.
        // No public arbitrary SQL or caller-provided journal convention.
        friend class FrozenRepairQuoteFixtureSql;
        static CharacterDatabaseTransaction BuildChecked(ManagedRepairFixture const& p,
            std::string const& openAttempt,std::string const& extraGuard)
        {
            Check(p);
            auto const& f=p.fence; auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {} AND {}"
                " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={}){}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                openAttempt,ClearPurchase(p),ExactImage(p,false),p.attempt,
                extraGuard.empty()?std::string{}:" AND "+extraGuard));
            // Must immediately follow CAS. NOT NULL forces complete rollback
            // if the original revision/preimage was not acquired.
            tx->Append(StringFormat("INSERT INTO repair_fixture_receipt"
                " (attempt_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,npc_guid,"
                "item_guid,item_entry,slot,before_money,cost,before_durability,after_durability,prepared_at)"
                " VALUES ({},{},{},{},{},IF(ROW_COUNT()=1,{},NULL),UNHEX('{}'),{},{},{},{},{},{},{},{},{})",
                p.attempt,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared));
            tx->Append(StringFormat("UPDATE characters SET money={} WHERE guid={} AND account={} AND money={}",
                p.beforeMoney-p.cost,k.guid,k.account,p.beforeMoney));
            // Require exactly one debit; no update to any other receipt field.
            tx->Append(StringFormat("UPDATE repair_fixture_receipt SET settled_revision=IF(ROW_COUNT()=1,settled_revision,NULL)"
                " WHERE attempt_id={}",p.attempt));
            tx->Append(StringFormat("UPDATE item_instance SET durability={} WHERE guid={} AND owner_guid={}"
                " AND itemEntry={} AND durability={}",p.maximum,p.item,k.guid,p.entry,p.durability));
            auto post=ManagedCharacterAdmissionSql::Current(Next(p))+" AND "+openAttempt+" AND "+
                ClearPurchase(p)+" AND "+ExactImage(p,true)+
                (extraGuard.empty()?std::string{}:" AND "+extraGuard);
            tx->Append(StringFormat("UPDATE repair_fixture_receipt SET settled_revision=IF(ROW_COUNT()=1 AND ({}),settled_revision,NULL)"
                " WHERE attempt_id={}",post,p.attempt));
            return tx;
        }

        static void Check(ManagedRepairFixture const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid repair fixture");
        }
    };
}
