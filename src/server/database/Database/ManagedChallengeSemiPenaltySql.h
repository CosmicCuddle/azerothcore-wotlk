// CosmicCuddle - exact original Semi-Hardcore penalty intent.
// Durable intent is NOT authority to remove equipment until original
// acknowledgement and proof. Effect and native producer hold are separate.
#pragma once
#include "ManagedChallengeSemiPenaltyRequest.h"
#include "ManagedCharacterSaveSql.h"
#include <array>
#include <sstream>
#include <locale>

namespace Acore::CharacterWriteOrdering
{
    struct ManagedChallengeSemiPenalty
    {
        DurableCharacterFence fence;
        uint64 operation=0,generation=0;
        ChallengeSemiPenaltyRequest request;
    };

    class ManagedChallengeSemiPenaltySql
    {
        using A=ManagedCharacterAdmissionSql;
        friend class ManagedCharacterCoordinator;
    public:
        static bool ValidRequest(ChallengeSemiPenaltyRequest const& r)
        {
            if (!r.activated || r.diedAt<r.activated || r.schema<1 || r.schema>3 ||
                r.handler!=1 || !r.deathLevel || r.deathLevel>255) return false;
            for (std::size_t i=0;i<r.worn.size();++i)
            {
                auto const& row=r.worn[i];
                if (bool(row.item)!=bool(row.entry) || bool(row.item)!=bool(row.count)) return false;
                if (!row.item) continue;
                for (std::size_t j=0;j<i;++j)
                    if (r.worn[j].item==row.item) return false;
            }
            return true;
        }

        static bool Valid(ManagedChallengeSemiPenalty const& p)
        {
            return A::Valid(p.fence) && p.fence.revision<std::numeric_limits<uint64>::max() &&
                p.operation && p.generation && ValidRequest(p.request);
        }

        static bool Same(ManagedChallengeSemiPenalty const& a,ManagedChallengeSemiPenalty const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch &&
                a.fence.revision==b.fence.revision && a.operation==b.operation &&
                a.generation==b.generation && a.request==b.request;
        }

    private:
        static DurableCharacterFence Next(ManagedChallengeSemiPenalty const& p)
        { auto f=p.fence; ++f.revision; return f; }

        static std::string Payload(ChallengeSemiPenaltyRequest const& r)
        {
            std::ostringstream out; out.imbue(std::locale::classic());
            out<<r.activated<<':'<<r.diedAt<<':'<<r.schema<<':'<<r.handler<<':'<<r.xpBits<<':'
                <<r.disableLevel<<':'<<r.itemRewardAmount<<':'<<r.deathLevel<<':'<<r.money<<';';
            for (auto const& row:r.worn) out<<row.item<<':'<<row.entry<<':'<<row.count<<';';
            auto raw=out.str(); std::string hex; hex.reserve(raw.size()*2);
            constexpr char digits[]="0123456789ABCDEF";
            for (unsigned char ch:raw) { hex+=digits[ch>>4]; hex+=digits[ch&15]; }
            return hex;
        }

        static std::string Shared(ManagedChallengeSemiPenalty const& p)
        {
            auto const& k=p.fence.key;
            auto const& r=p.request;
            return ManagedCharacterSaveSql::ClearSaveHolds({p.fence,p.operation,0,0},true)+
                StringFormat(" AND EXISTS (SELECT 1 FROM characters c JOIN naxx_challenge_run h ON h.guid=c.guid"
                    " JOIN naxx_challenge_rule r ON r.guid=c.guid WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL"
                    " AND h.activated_at={} AND h.schema_version={} AND BINARY r.rule_id=BINARY 'semi-hardcore'"
                    " AND r.handler_version={} AND r.xp_multiplier_bits={} AND r.disable_level={} AND r.item_reward_amount={}"
                    " AND r.status='active' AND r.ended_at IS NULL)"
                    " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND BINARY source=BINARY 'naxx-challenge-enrolled'"
                    " AND BINARY data=BINARY '1')=1"
                    " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND LOWER(source)='naxx-challenge-enrolled')=1"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_rule WHERE guid={} AND rule_id='hardcore')",
                    k.guid,k.account,r.activated,r.schema,r.handler,r.xpBits,r.disableLevel,r.itemRewardAmount,
                    k.guid,k.guid,k.guid);
        }

        static std::string NoForeignItemReferences(uint32 item)
        {
            return StringFormat(" AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid={})"
                " AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM character_inventory WHERE bag={})",
                item,item,item,item);
        }

        static std::string OriginalInventory(ManagedChallengeSemiPenalty const& p)
        {
            auto const guid=p.fence.key.guid;
            std::size_t n=0;
            auto guard=ManagedCharacterSaveSql::ExactMoney({p.fence,p.operation,0,0},p.request.money);
            for (std::size_t slot=0;slot<p.request.worn.size();++slot)
            {
                auto const& row=p.request.worn[slot];
                if (!row.item) continue;
                ++n;
                guard+=StringFormat(" AND EXISTS (SELECT 1 FROM character_inventory i JOIN item_instance t ON t.guid=i.item"
                    " WHERE i.guid={} AND i.bag=0 AND i.slot={} AND i.item={} AND t.owner_guid={} AND t.itemEntry={} AND t.count={})",
                    guid,slot,row.item,guid,row.entry,row.count)+NoForeignItemReferences(row.item);
            }
            return guard+StringFormat(" AND (SELECT COUNT(*) FROM character_inventory WHERE guid={} AND bag=0 AND slot<19)={}",guid,n);
        }

        static std::string Pending(ManagedChallengeSemiPenalty const& p,bool present)
        {
            auto const guid=p.fence.key.guid;
            if (!present)
                return StringFormat("NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending WHERE guid={})"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending_item WHERE guid={})",guid,guid);
            auto guard=StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_semi_pending WHERE guid={}"
                " AND BINARY rule_id=BINARY 'semi-hardcore' AND died_at={})",guid,p.request.diedAt);
            std::size_t n=0;
            for (auto const& row:p.request.worn)
                if (row.item)
                {
                    ++n;
                    guard+=StringFormat(" AND EXISTS (SELECT 1 FROM naxx_challenge_semi_pending_item WHERE guid={} AND item_guid={})",guid,row.item);
                }
            return guard+StringFormat(" AND (SELECT COUNT(*) FROM naxx_challenge_semi_pending_item WHERE guid={})={}",guid,n);
        }

        static std::string Receipt(ManagedChallengeSemiPenalty const& p,uint32 phase)
        {
            auto const& f=p.fence; auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_challenge_semi_penalty_receipt"
                " WHERE operation_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND settled_revision={} AND claim_token=UNHEX('{}') AND attachment_generation={}"
                " AND died_at={} AND payload=UNHEX('{}') AND phase={})",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,
                p.request.diedAt,Payload(p.request),phase);
        }

        static std::string IntentImage(ManagedChallengeSemiPenalty const& p)
        {
            return A::Current(Next(p))+" AND "+Shared(p)+" AND "+OriginalInventory(p)+" AND "+Pending(p,true);
        }

        static CharacterDatabaseTransaction BuildIntent(ManagedChallengeSemiPenalty const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Semi-Hardcore intent");
            auto const& f=p.fence; auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                Shared(p),OriginalInventory(p),Pending(p,false)));
            tx->Append(StringFormat("INSERT INTO cosmic_challenge_semi_penalty_receipt"
                "(operation_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,attachment_generation,died_at,payload,phase)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},{},UNHEX('{}'),IF(ROW_COUNT()=1,0,NULL))",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,p.request.diedAt,Payload(p.request)));
            tx->Append(StringFormat("INSERT INTO naxx_challenge_semi_pending(guid,rule_id,died_at)"
                " VALUES ({},'semi-hardcore',{})",k.guid,p.request.diedAt));
            for (auto const& row:p.request.worn)
                if (row.item)
                    tx->Append(StringFormat("INSERT INTO naxx_challenge_semi_pending_item(guid,item_guid) VALUES ({},{})",k.guid,row.item));
            tx->Append(StringFormat("UPDATE cosmic_challenge_semi_penalty_receipt SET phase=IF(({}),1,NULL)"
                " WHERE operation_id={} AND phase=0",IntentImage(p),p.operation));
            return tx;
        }

        static std::string EffectImage(ManagedChallengeSemiPenalty const& p)
        {
            auto const guid=p.fence.key.guid;
            auto guard=A::Current(Next(p))+" AND "+Shared(p)+" AND "+Pending(p,false)+" AND "+
                ManagedCharacterSaveSql::ExactMoney({p.fence,p.operation,0,0},0)+
                StringFormat(" AND NOT EXISTS (SELECT 1 FROM character_inventory WHERE guid={} AND bag=0 AND slot<19)",guid);
            for (auto const& row:p.request.worn)
                if (row.item)
                    guard+=StringFormat(" AND NOT EXISTS (SELECT 1 FROM character_inventory WHERE item={})"
                        " AND NOT EXISTS (SELECT 1 FROM item_instance WHERE guid={})"
                        " AND NOT EXISTS (SELECT 1 FROM character_gifts WHERE item_guid={})"
                        " AND NOT EXISTS (SELECT 1 FROM item_refund_instance WHERE item_guid={})"
                        " AND NOT EXISTS (SELECT 1 FROM item_soulbound_trade_data WHERE itemGuid={})"
                        " AND NOT EXISTS (SELECT 1 FROM item_loot_storage WHERE containerGUID={})",
                        row.item,row.item,row.item,row.item,row.item,row.item)+NoForeignItemReferences(row.item);
            return guard;
        }

        static CharacterDatabaseTransaction BeginEffect(ManagedChallengeSemiPenalty const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Semi-Hardcore effect");
            auto tx=CharacterDatabase.BeginTransaction();
            // Lock the original receipt and prove the original durable
            // intent/preimage again. The revision was advanced in phase
            // one: never advance a second time or create a new operation.
            // Phase 3 is an in-transaction guard, never a released state.
            // Do not select the UPDATE target in its own subquery.
            auto const& f=p.fence; auto const& k=f.key;
            tx->Append(StringFormat("UPDATE cosmic_challenge_semi_penalty_receipt SET phase=3"
                " WHERE operation_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND settled_revision={} AND claim_token=UNHEX('{}') AND attachment_generation={}"
                " AND died_at={} AND payload=UNHEX('{}') AND phase=1 AND {}",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,
                p.request.diedAt,Payload(p.request),IntentImage(p)));
            // Mandatory immediate row-count guard; zero rows cannot be
            // mistaken for a successful native destructive effect.
            tx->Append(StringFormat("INSERT INTO cosmic_challenge_semi_penalty_effect_check(operation_id,ok)"
                " VALUES ({},IF(ROW_COUNT()=1,0,NULL))",p.operation));
            return tx;
        }

        static void FinishEffect(CharacterDatabaseTransaction const& tx,ManagedChallengeSemiPenalty const& p)
        {
            if (!tx || !Valid(p)) throw std::invalid_argument("invalid Semi-Hardcore effect finish");
            tx->Append(StringFormat("DELETE FROM naxx_challenge_semi_pending WHERE guid={} AND died_at={}",
                p.fence.key.guid,p.request.diedAt));
            tx->Append(StringFormat("UPDATE cosmic_challenge_semi_penalty_receipt SET phase=2"
                " WHERE operation_id={} AND phase=3",p.operation));
            // Check native item/gold writes AND exact receipt and parent /
            // child clearance. Strict NOT NULL forces whole effect rollback.
            tx->Append(StringFormat("UPDATE cosmic_challenge_semi_penalty_effect_check SET ok=IF(({}),1,NULL)"
                " WHERE operation_id={} AND ok=0",Receipt(p,2)+" AND "+EffectImage(p),p.operation));
        }

    public:
        static std::string EffectProof(ManagedChallengeSemiPenalty const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Semi-Hardcore effect proof");
            return Receipt(p,2)+" AND "+EffectImage(p)+StringFormat(
                " AND EXISTS (SELECT 1 FROM cosmic_challenge_semi_penalty_effect_check WHERE operation_id={} AND ok=1)",p.operation);
        }
        static QueryCallback ReadEffectProof(ManagedChallengeSemiPenalty const& p)
        { return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",EffectProof(p))); }

        static std::string IntentProof(ManagedChallengeSemiPenalty const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Semi-Hardcore intent proof");
            return Receipt(p,1)+" AND "+IntentImage(p);
        }
        static QueryCallback ReadIntentProof(ManagedChallengeSemiPenalty const& p)
        { return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",IntentProof(p))); }
    };
}
