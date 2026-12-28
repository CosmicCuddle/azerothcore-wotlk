// CosmicCuddle - fixed ordinary inventory receipt evidence.
// Isolated candidate; independent producer exclusion remains mandatory.
#pragma once
#include "DatabaseEnv.h"
#include <string>
#include <vector>
#include <set>
#include <stdexcept>

namespace Acore::CharacterWriteOrdering
{
    struct ManagedInventorySaveRow
    {
        uint32 item=0,owner=0,bag=0,slot=0,kind=0,entry=0,count=0,creator=0,giftCreator=0,
            duration=0,flags=0,durability=0,played=0;
        int32 randomProperty=0;
        std::string charges,enchantments,text;
        bool Valid(uint32 guid) const
        {
            return item && owner==guid && owner && bag!=item && slot<=255 && kind>=1 && kind<=4 &&
                entry && (kind==3 || count) && duration<=2147483647u && durability<=65535 &&
                randomProperty>=-32768 && randomProperty<=32767 && charges.size()<=255 &&
                enchantments.size()<=65535 && text.size()<=65535;
        }
    };

    class ManagedInventorySaveSql
    {
        static std::string Hex(std::string const& bytes)
        {
            static constexpr char digits[]="0123456789ABCDEF";
            std::string out;
            out.reserve(bytes.size()*2);
            for (unsigned char c:bytes) { out+=digits[c>>4]; out+=digits[c&15]; }
            return out;
        }

        // The alias is fixed, not caller SQL. Refuse item references
        // owned by unrelated storage systems, including stale special
        // item data. This does not lock independent external producers.
        static std::string ClearOtherStorage()
        {
            return "NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM character_gifts WHERE item_guid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM item_refund_instance WHERE item_guid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM item_soulbound_trade_data WHERE itemGuid=v.item)";
        }
        static std::string Existing()
        {
            return "EXISTS (SELECT 1 FROM item_instance i WHERE i.guid=v.item AND i.owner_guid=v.owner AND i.itemEntry=v.entry)"
                " AND EXISTS (SELECT 1 FROM character_inventory n WHERE n.item=v.item AND n.guid=v.owner)";
        }
        static std::string Absent()
        {
            return "NOT EXISTS (SELECT 1 FROM item_instance i WHERE i.guid=v.item)"
                " AND NOT EXISTS (SELECT 1 FROM character_inventory n WHERE n.item=v.item)";
        }
        static std::string CountAndOwner(uint64 saveId,uint32 owner)
        {
            if (!saveId || !owner) throw std::invalid_argument("invalid inventory receipt identity");
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_full_save f WHERE f.save_id={} AND f.guid={}"
                " AND f.inventory_count=(SELECT COUNT(*) FROM cosmic_character_full_save_item v WHERE v.save_id=f.save_id)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save_item v WHERE v.save_id=f.save_id AND v.owner<>f.guid))",
                saveId,owner);
        }
    public:
        // Called in the original ordered transaction immediately before
        // inventory mutation. Count and original image are atomic with
        // the parent journal. NULL forces rollback on any failed guard.
        static bool AppendEvidence(CharacterDatabaseTransaction const& tx,uint64 saveId,uint32 owner,
            std::vector<ManagedInventorySaveRow> const& rows)
        {
            if (!tx || !saveId || !owner || rows.size()>4096) return false;
            std::set<uint32> ids;
            for (auto const& v:rows)
                if (!v.Valid(owner) || !ids.insert(v.item).second) return false;
            for (auto const& v:rows)
                tx->Append(StringFormat(
                    "INSERT INTO cosmic_character_full_save_item(save_id,item,owner,bag,slot,kind,entry,item_count,creator,gift_creator,"
                    "duration,flags,durability,played,random_property,charges,enchantments,item_text)"
                    " VALUES ({},{},{},{},{},{},{},{},{},{},{},{},{},{},{},UNHEX('{}'),UNHEX('{}'),UNHEX('{}'))",
                    saveId,v.item,v.owner,v.bag,v.slot,v.kind,v.entry,v.count,v.creator,v.giftCreator,v.duration,v.flags,
                    v.durability,v.played,v.randomProperty,Hex(v.charges),Hex(v.enchantments),Hex(v.text)));
            tx->Append(StringFormat("UPDATE cosmic_character_full_save SET inventory_count={},ok=IF(("
                "NOT EXISTS (SELECT 1 FROM cosmic_character_full_save_item v WHERE v.save_id={} AND NOT (v.owner={} AND {}"
                " AND ((v.kind=1 AND ({})) OR (v.kind IN (2,3,4) AND ({})))))"
                " AND (SELECT COUNT(*) FROM cosmic_character_full_save_item WHERE save_id={})={}),0,NULL)"
                " WHERE save_id={} AND guid={} AND ok=0 AND inventory_count IS NULL",
                rows.size(),saveId,owner,ClearOtherStorage(),Absent(),Existing(),saveId,rows.size(),saveId,owner));
            return true;
        }

        // Check all captured rows, not just their count. A removed item
        // must be absent; every other row must match its actual persisted
        // bytes, owner and location. Child records are immutable evidence,
        // retained across restart and verified again at final retirement.
        static std::string Rows(uint64 saveId,uint32 owner)
        {
            return CountAndOwner(saveId,owner)+RowImages(saveId);
        }

        // The completion UPDATE targets the parent journal. Use its
        // current columns directly, never select the target table again.
        static std::string FinishRows(uint64 saveId,uint32 owner)
        {
            if (!saveId || !owner) throw std::invalid_argument("invalid inventory receipt identity");
            return StringFormat("guid={} AND inventory_count IS NOT NULL"
                " AND inventory_count=(SELECT COUNT(*) FROM cosmic_character_full_save_item v WHERE v.save_id={})"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save_item v WHERE v.save_id={} AND v.owner<>{})",
                owner,saveId,saveId,owner)+RowImages(saveId);
        }

    private:
        static std::string RowImages(uint64 saveId)
        {
            return StringFormat(
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save_item v WHERE v.save_id={} AND NOT ({}"
                " AND ((v.kind=3 AND ({})) OR (v.kind IN (1,2,4)"
                " AND EXISTS (SELECT 1 FROM character_inventory n WHERE n.item=v.item AND n.guid=v.owner AND n.bag=v.bag AND n.slot=v.slot)"
                " AND EXISTS (SELECT 1 FROM item_instance i WHERE i.guid=v.item AND i.owner_guid=v.owner AND i.itemEntry=v.entry"
                " AND i.count=v.item_count AND i.creatorGuid=v.creator AND i.giftCreatorGuid=v.gift_creator"
                " AND i.duration=v.duration AND i.flags=v.flags AND i.durability=v.durability AND i.playedTime=v.played"
                " AND i.randomPropertyId=v.random_property AND BINARY i.charges=v.charges"
                " AND BINARY i.enchantments=v.enchantments AND BINARY i.text=v.item_text)"
                " AND (v.bag=0 OR (EXISTS (SELECT 1 FROM item_instance b WHERE b.guid=v.bag AND b.owner_guid=v.owner)"
                " AND EXISTS (SELECT 1 FROM character_inventory bn WHERE bn.item=v.bag AND bn.guid=v.owner AND bn.bag=0)))))))",
                saveId,ClearOtherStorage(),Absent());
        }
    };
}
