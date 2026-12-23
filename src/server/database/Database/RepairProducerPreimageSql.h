#pragma once
#include "ManagedCharacterAdmissionSql.h"
#include "StringFormat.h"
#include <stdexcept>

namespace Acore::CharacterWriteOrdering
{
    // Read-only fixture for one already equipped item. Not a transfer,
    // mutation permit, lock, or proof that competing writers are drained.
    struct RepairProducerPreimageSql
    {
        struct Image
        {
            DurableCharacterFence owner;
            uint32 item, entry;
            uint16 durability;
            uint8 slot;
        };

        static std::string Predicate(Image const& p)
        {
            if (!ManagedCharacterAdmissionSql::Valid(p.owner) || !p.item || !p.entry || p.slot>=19)
                throw std::invalid_argument("invalid equipped producer preimage");
            auto const& k=p.owner.key;
            return ManagedCharacterAdmissionSql::Current(p.owner)+" AND "+
                Acore::StringFormat(
                "EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL AND online=1)"
                " AND EXISTS (SELECT 1 FROM item_instance i JOIN character_inventory v ON v.item=i.guid"
                " WHERE i.guid={} AND i.itemEntry={} AND i.owner_guid={} AND i.durability={}"
                " AND v.guid={} AND v.bag=0 AND v.slot={})"
                " AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid={})"
                " AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid={})",
                k.guid,k.account,p.item,p.entry,k.guid,p.durability,k.guid,
                static_cast<unsigned>(p.slot),p.item,p.item,p.item);
        }
    };
}
