// CosmicCuddle - one original legacy item milestone reward, not a generic mail writer.
// Development candidate: requires independently verified stable schema and producer coverage.
#pragma once
#include "ManagedCharacterSaveSql.h"

namespace Acore::CharacterWriteOrdering
{
    struct ManagedChallengeRewardMail
    {
        DurableCharacterFence fence;
        uint64 operation=0, generation=0, activated=0, claimed=0;
        uint32 schema=0, handler=0, xpBits=0, disableLevel=0, level=0;
        std::string rule;
        uint32 item=0, entry=0, count=0, mail=0, delivered=0, expires=0;
        uint32 creator=0, giftCreator=0, duration=0, flags=0, durability=0, played=0;
        int32 randomProperty=0;
        std::string charges, enchantments, text;
    };

    class ManagedChallengeRewardMailSql
    {
        using A=ManagedCharacterAdmissionSql;
        friend class ManagedCharacterCoordinator;
        friend struct ManagedChallengeRewardMailFixtureAccess;

        static std::string Hex(std::string const& bytes)
        {
            static constexpr char digits[]="0123456789ABCDEF";
            std::string out;
            out.reserve(bytes.size()*2);
            for (unsigned char c:bytes)
            {
                out+=digits[c>>4];
                out+=digits[c&15];
            }
            return out;
        }

        // This includes every item column persisted by the original
        // native serializer. No SQL or arbitrary mail content is input.
        static std::string Payload(ManagedChallengeRewardMail const& p)
        {
            return StringFormat("{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}",
                p.generation,p.activated,p.claimed,p.schema,p.handler,p.xpBits,p.disableLevel,p.level,
                p.entry,p.count,p.delivered,p.expires,p.creator,p.giftCreator,p.duration,p.flags,
                p.durability,p.played,p.randomProperty,Hex(p.charges))+
                ":"+Hex(p.enchantments)+":"+Hex(p.text);
        }

        static std::string Eligibility(ManagedChallengeRewardMail const& p)
        {
            auto const& k=p.fence.key;
            return StringFormat(
                "EXISTS (SELECT 1 FROM characters c JOIN naxx_challenge_run h ON h.guid=c.guid"
                " JOIN naxx_challenge_rule r ON r.guid=c.guid JOIN naxx_challenge_milestone m ON m.guid=c.guid AND m.rule_id=r.rule_id"
                " WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL AND c.level>=m.level"
                " AND h.activated_at={} AND h.schema_version={} AND BINARY r.rule_id=BINARY '{}'"
                " AND r.handler_version={} AND r.xp_multiplier_bits={} AND r.disable_level={}"
                " AND r.item_reward_amount={} AND r.status='active' AND r.ended_at IS NULL"
                " AND m.level={} AND m.reward_kind='item' AND m.reward_value={})"
                " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND BINARY source=BINARY 'naxx-challenge-enrolled'"
                " AND BINARY data=BINARY '1')=1"
                " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND LOWER(source)='naxx-challenge-enrolled')=1"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending WHERE guid={})",
                k.guid,k.account,p.activated,p.schema,p.rule,p.handler,p.xpBits,p.disableLevel,p.count,p.level,p.entry,
                k.guid,k.guid,k.guid);
        }

        static std::string ClearHolds(ManagedChallengeRewardMail const& p)
        {
            return ManagedCharacterSaveSql::ClearPurchase({p.fence,p.operation,0,0})+
                " AND "+A::ClearSharedChallengeHold(p.fence.key.guid);
        }

        static std::string ClaimKey(ManagedChallengeRewardMail const& p)
        {
            return StringFormat("guid={} AND BINARY rule_id=BINARY '{}' AND level={} AND reward_kind='item'",
                p.fence.key.guid,p.rule,p.level);
        }

        static std::string Image(ManagedChallengeRewardMail const& p)
        {
            auto guid=p.fence.key.guid;
            return StringFormat(
                "EXISTS (SELECT 1 FROM naxx_challenge_reward_claim WHERE {} AND claimed_at={})"
                " AND EXISTS (SELECT 1 FROM item_instance WHERE guid={} AND owner_guid={} AND itemEntry={} AND count={}"
                " AND creatorGuid={} AND giftCreatorGuid={} AND duration={} AND flags={} AND durability={} AND playedTime={}"
                " AND randomPropertyId={} AND HEX(charges)='{}' AND HEX(enchantments)='{}' AND HEX(text)='{}')"
                " AND EXISTS (SELECT 1 FROM mail WHERE id={} AND receiver={} AND messageType=3 AND stationery=41"
                " AND mailTemplateId=0 AND sender=34337 AND BINARY subject=BINARY 'Challenge milestone reward'"
                " AND BINARY body=BINARY 'Your earned challenge reward.' AND has_items=1 AND money=0 AND cod=0"
                " AND checked=4 AND deliver_time={} AND expire_time={})"
                " AND (SELECT COUNT(*) FROM mail_items WHERE mail_id={})=1"
                " AND EXISTS (SELECT 1 FROM mail_items WHERE mail_id={} AND item_guid={} AND receiver={})"
                " AND (SELECT COUNT(*) FROM mail_items WHERE item_guid={})=1"
                " AND NOT EXISTS (SELECT 1 FROM character_inventory WHERE item={})",
                ClaimKey(p),p.claimed,p.item,guid,p.entry,p.count,p.creator,p.giftCreator,p.duration,p.flags,
                p.durability,p.played,p.randomProperty,Hex(p.charges),Hex(p.enchantments),Hex(p.text),
                p.mail,guid,p.delivered,p.expires,p.mail,p.mail,p.item,guid,p.item,p.item);
        }

        static DurableCharacterFence Next(ManagedChallengeRewardMail const& p)
        {
            auto f=p.fence; ++f.revision; return f;
        }

        // The original lane is reserved before this builder runs. Fixed
        // native staging is invoked only by the private owner adapter.
        static CharacterDatabaseTransaction Begin(ManagedChallengeRewardMail const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Challenge reward mail");
            auto const& f=p.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_reward_claim WHERE {})"
                " AND NOT EXISTS (SELECT 1 FROM item_instance WHERE guid={})"
                " AND NOT EXISTS (SELECT 1 FROM mail WHERE id={})",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                ClearHolds(p),Eligibility(p),ClaimKey(p),p.item,p.mail));
            tx->Append(StringFormat("INSERT INTO cosmic_challenge_reward_mail_receipt"
                "(operation_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,rule_id,level,reward_kind,item_guid,mail_id,payload,ok)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),'{}',{},'item',{},{},UNHEX('{}'),IF(ROW_COUNT()=1,0,NULL))",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.rule,p.level,p.item,p.mail,Hex(Payload(p))));
            tx->Append(StringFormat("INSERT INTO naxx_challenge_reward_claim(guid,rule_id,level,reward_kind,claimed_at)"
                " VALUES ({},'{}',{},'item',{})",k.guid,p.rule,p.level,p.claimed));
            return tx;
        }

        static void Finish(CharacterDatabaseTransaction const& tx,ManagedChallengeRewardMail const& p)
        {
            if (!tx || !Valid(p)) throw std::invalid_argument("invalid Challenge reward finish");
            tx->Append(StringFormat("UPDATE cosmic_challenge_reward_mail_receipt SET ok=IF(({}),1,NULL)"
                " WHERE operation_id={} AND ok=0",
                A::Current(Next(p))+" AND "+ClearHolds(p)+" AND "+Eligibility(p)+" AND "+Image(p),p.operation));
        }

    public:
        // Read-only preflight before running native Item::Create hooks.
        // The same eligibility and no-claim predicate are checked again
        // by the actual atomic transaction; this read grants no authority.
        static std::string CreationEligibility(ManagedChallengeRewardMail const& p)
        {
            if (!A::Valid(p.fence) || p.fence.revision==std::numeric_limits<uint64>::max() ||
                !p.operation || !p.generation || !p.activated || !p.schema || !p.handler ||
                p.level<2 || p.level>255 || (p.disableLevel && p.level>p.disableLevel) ||
                p.rule.empty() || p.rule.size()>64 ||
                p.rule.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=std::string::npos ||
                !p.entry || !p.count) throw std::invalid_argument("invalid reward creation preflight");
            return A::Current(p.fence)+" AND "+ClearHolds(p)+" AND "+Eligibility(p)+
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_reward_claim WHERE "+ClaimKey(p)+")";
        }

        static bool Valid(ManagedChallengeRewardMail const& p)
        {
            return A::Valid(p.fence) && p.fence.revision<std::numeric_limits<uint64>::max() &&
                p.operation && p.generation && p.activated && p.claimed>=p.activated &&
                p.schema && p.handler && p.level && p.level<=255 &&
                (!p.disableLevel || p.level<=p.disableLevel) &&
                !p.rule.empty() && p.rule.size()<=64 &&
                p.rule.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")==std::string::npos &&
                p.item && p.entry && p.count && p.mail && p.delivered && p.expires>p.delivered &&
                p.delivered>=p.claimed && p.charges.size()<=128 && p.enchantments.size()<=1024 &&
                p.text.size()<=512 && Payload(p).size()<=4096;
        }

        static bool Same(ManagedChallengeRewardMail const& a,ManagedChallengeRewardMail const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch && a.fence.revision==b.fence.revision &&
                a.operation==b.operation && a.rule==b.rule && a.item==b.item && a.mail==b.mail && Payload(a)==Payload(b);
        }

        static std::string Proof(ManagedChallengeRewardMail const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Challenge reward proof");
            auto const& f=p.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_challenge_reward_mail_receipt"
                " WHERE operation_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND settled_revision={} AND claim_token=UNHEX('{}') AND BINARY rule_id=BINARY '{}'"
                " AND level={} AND reward_kind='item' AND item_guid={} AND mail_id={} AND payload=UNHEX('{}') AND ok=1)",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.rule,p.level,p.item,p.mail,Hex(Payload(p)))+
                " AND "+A::Current(Next(p))+" AND "+ClearHolds(p)+" AND "+Eligibility(p)+" AND "+Image(p);
        }

        static QueryCallback ReadProof(ManagedChallengeRewardMail const& p)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p)));
        }
    };
}
