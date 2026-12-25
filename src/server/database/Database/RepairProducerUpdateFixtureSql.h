// CosmicCuddle - isolated existing equipped-item durability producer.
// Not an item transfer, live save API, migration, or writer-drain proof.
#pragma once
#include "RepairProducerPreimageSql.h"
#include "ManagedCharacterSaveSql.h"

namespace Acore::CharacterWriteOrdering
{
    struct RepairProducerUpdateFixture
    {
        RepairProducerPreimageSql::Image before;
        uint64 operation;
        uint16 after;
    };

    class RepairProducerUpdateFixtureSql
    {
        friend class ManagedCharacterCoordinator;
        static CharacterDatabaseTransaction Build(RepairProducerUpdateFixture const& p)
        {
            Check(p);
            auto const& f=p.before.owner;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                ClearHolds(p),ItemImage(p,false)));
            // The CAS result is consumed immediately, before any mutation.
            tx->Append(StringFormat("INSERT INTO repair_producer_update_fixture"
                " (operation_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,item_guid,item_entry,slot,before_durability,after_durability)"
                " VALUES ({},{},{},{},{},IF(ROW_COUNT()=1,{},NULL),UNHEX('{}'),{},{},{},{},{})",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,
                p.before.item,p.before.entry,static_cast<unsigned>(p.before.slot),p.before.durability,p.after));
            tx->Append(StringFormat("UPDATE item_instance SET durability={} WHERE guid={} AND owner_guid={}"
                " AND itemEntry={} AND durability={}",p.after,p.before.item,k.guid,p.before.entry,p.before.durability));
            tx->Append(StringFormat("UPDATE repair_producer_update_fixture SET settled_revision=IF(ROW_COUNT()=1 AND ({}),settled_revision,NULL)"
                " WHERE operation_id={}",Postimage(p),p.operation));
            return tx;
        }

        static std::string ClearHolds(RepairProducerUpdateFixture const& p)
        {
            auto guid=p.before.owner.key.guid;
            return StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",guid)+
                " AND "+ManagedCharacterAdmissionSql::ClearSharedChallengeHold(guid);
        }

        // Deliberately narrow: no money, inventory relocation or owner change.
        static std::string ItemImage(RepairProducerUpdateFixture const& p,bool after)
        {
            auto const& f=p.before.owner;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL AND online=1)"
                " AND EXISTS (SELECT 1 FROM item_instance i JOIN character_inventory v ON v.item=i.guid"
                " WHERE i.guid={} AND i.itemEntry={} AND i.owner_guid={} AND i.durability={}"
                " AND v.guid={} AND v.bag=0 AND v.slot={})"
                " AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid={})"
                " AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid={})",
                k.guid,k.account,p.before.item,p.before.entry,k.guid,after?p.after:p.before.durability,
                k.guid,static_cast<unsigned>(p.before.slot),p.before.item,p.before.item,p.before.item);
        }

        static std::string Postimage(RepairProducerUpdateFixture const& p)
        {
            auto next=p.before.owner; ++next.revision;
            return ManagedCharacterAdmissionSql::Current(next)+" AND "+ClearHolds(p)+" AND "+ItemImage(p,true);
        }

        static void Check(RepairProducerUpdateFixture const& p)
        { if (!Valid(p)) throw std::invalid_argument("invalid equipped producer update"); }

    public:
        static bool Valid(RepairProducerUpdateFixture const& p)
        {
            auto const& f=p.before.owner;
            return ManagedCharacterAdmissionSql::Valid(f) && f.revision<std::numeric_limits<uint64>::max() &&
                p.operation && p.before.item && p.before.entry && p.before.slot<19 &&
                p.after<p.before.durability; // damage only, never a free repair
        }

        static bool Same(RepairProducerUpdateFixture const& a,RepairProducerUpdateFixture const& b)
        {
            auto const& x=a.before.owner; auto const& y=b.before.owner;
            return x.key.guid==y.key.guid && x.key.account==y.key.account && x.key.token==y.key.token &&
                x.epoch==y.epoch && x.revision==y.revision && a.operation==b.operation &&
                a.before.item==b.before.item && a.before.entry==b.before.entry &&
                a.before.slot==b.before.slot && a.before.durability==b.before.durability && a.after==b.after;
        }

        static std::string Proof(RepairProducerUpdateFixture const& p)
        {
            Check(p);
            auto const& f=p.before.owner; auto const& k=f.key;
            auto next=f; ++next.revision;
            return ManagedCharacterAdmissionSql::Current(next)+" AND "+ClearHolds(p)+" AND "+ItemImage(p,true)+" AND "+
                StringFormat("EXISTS (SELECT 1 FROM repair_producer_update_fixture WHERE operation_id={}"
                " AND guid={} AND account_id={} AND epoch={} AND prior_revision={} AND settled_revision={}"
                " AND claim_token=UNHEX('{}') AND item_guid={} AND item_entry={} AND slot={}"
                " AND before_durability={} AND after_durability={})",
                p.operation,k.guid,k.account,f.epoch,f.revision,next.revision,k.token,p.before.item,p.before.entry,
                static_cast<unsigned>(p.before.slot),p.before.durability,p.after);
        }

        static QueryCallback ReadProof(RepairProducerUpdateFixture const& p)
        { return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p))); }
    };
}
