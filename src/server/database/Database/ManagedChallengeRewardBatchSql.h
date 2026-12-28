// CosmicCuddle - one typed generic reward batch OR completion transition.
// Exact generic run/ledger proof. Dedicated reward/recovery/pricing history,
// local grant hooks and producer coverage are separately commissioned.
#pragma once
#include "ManagedChallengeRewardRequest.h"
#include "ManagedCharacterSaveSql.h"
#include <algorithm>
#include <tuple>
#include <sstream>

namespace Acore::CharacterWriteOrdering
{
    struct ManagedChallengeRewardBatch
    {
        DurableCharacterFence fence;
        uint64 operation=0,generation=0;
        ChallengeRewardRequest request;
    };

    class ManagedChallengeRewardBatchSql
    {
        using A=ManagedCharacterAdmissionSql;
        using R=ChallengeRewardRequest;
        using K=ChallengeRewardBatchKind;
        using L=ChallengeRuleLife;
        using M=ChallengeMilestoneKind;
        friend class ManagedCharacterCoordinator;
        static constexpr std::size_t MaxMilestones=1024;

        static bool KnownRule(std::string const& id)
        {
            return id=="hardcore" || id=="semi-hardcore" || id=="self-crafted" ||
                id=="item-quality" || id=="slow-xp" || id=="very-slow-xp" ||
                id=="quest-xp-only" || id=="iron-man" || id=="cost-of-living";
        }
        static char const* Kind(M kind)
        {
            switch(kind) {
                case M::Title:return "title"; case M::Talent:return "talent";
                case M::Item:return "item"; case M::Achievement:return "achievement";
            }
            return nullptr;
        }
        static char const* Status(L life)
        {
            switch(life) {
                case L::Active:return "active"; case L::Failed:return "failed"; case L::Completed:return "completed";
            }
            return nullptr;
        }
        static ChallengeRewardRule const* Rule(R const& r,std::string const& id)
        {
            auto it=std::find_if(r.rules.begin(),r.rules.end(),[&](auto const& row){return row.id==id;});
            return it==r.rules.end()?nullptr:&*it;
        }
        static bool Due(R const& r,ChallengeRewardRule const& row)
        {
            return row.status==L::Active && row.disableLevel && row.disableLevel<=r.observedLevel &&
                row.disableLevel<=r.durableLevel;
        }
        static bool Insert(R const& r,ChallengeRewardMilestone const& row)
        {
            auto const* rule=Rule(r,row.rule);
            return r.kind==K::NonItem && rule && rule->status==L::Active && row.kind!=M::Item &&
                !row.claimedAt && row.level<=r.observedLevel && row.level<=r.durableLevel &&
                (!rule->disableLevel || row.level<=rule->disableLevel);
        }
        static bool Ends(R const& r,ChallengeRewardRule const& row)
        { return r.kind==K::Completion && Due(r,row); }

    public:
        static bool ValidRequest(R const& r)
        {
            if ((r.kind!=K::NonItem && r.kind!=K::Completion) || !r.activated ||
                r.requestedAt<r.activated || r.schema<1 || r.schema>3 ||
                !r.observedLevel || r.observedLevel>255 || !r.durableLevel || r.durableLevel>255 ||
                r.rules.empty() || r.rules.size()>9 || r.milestones.size()>MaxMilestones) return false;
            std::string previous;
            bool any=false;
            for (auto const& row:r.rules)
            {
                if (!KnownRule(row.id) || (!previous.empty() && previous>=row.id) || row.handler!=1 ||
                    !Status(row.status) ||
                    (row.status==L::Active ? row.endedAt!=0 :
                        row.endedAt<r.activated || row.endedAt>r.requestedAt) ||
                    (row.status==L::Failed && row.id!="hardcore") ||
                    (row.status==L::Completed && !row.disableLevel)) return false;
                if (Ends(r,row)) any=true;
                previous=row.id;
            }
            if ((Rule(r,"hardcore") && Rule(r,"semi-hardcore")) ||
                (Rule(r,"slow-xp") && Rule(r,"very-slow-xp")) ||
                (Rule(r,"self-crafted") && Rule(r,"iron-man"))) return false;
            std::optional<std::tuple<std::string,uint32,M>> last;
            for (auto const& row:r.milestones)
            {
                auto key=std::tuple{row.rule,row.level,row.kind};
                auto const* rule=Rule(r,row.rule);
                if (!rule || !Kind(row.kind) || row.level<2 || row.level>255 || !row.value ||
                    (last && !(*last<key)) ||
                    (row.claimedAt && (row.claimedAt<r.activated || row.claimedAt>r.requestedAt ||
                        (rule->disableLevel && row.level>rule->disableLevel) ||
                        (rule->status!=L::Active && row.claimedAt>rule->endedAt)))) return false;
                if (Ends(r,*rule) && row.level<=rule->disableLevel && !row.claimedAt)
                    return false; // no partial completion while any due claim is missing
                if (Insert(r,row)) any=true;
                last=std::move(key);
            }
            return any; // empty plan is not a mutation
        }
        static bool Valid(ManagedChallengeRewardBatch const& p)
        {
            return A::Valid(p.fence) && p.fence.revision<std::numeric_limits<uint64>::max() &&
                p.operation && p.generation && ValidRequest(p.request);
        }
        static bool Same(ManagedChallengeRewardBatch const& a,ManagedChallengeRewardBatch const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch &&
                a.fence.revision==b.fence.revision && a.operation==b.operation &&
                a.generation==b.generation && a.request==b.request;
        }

    private:
        static std::string Count(char const* table,uint32 guid,std::size_t count)
        { return StringFormat("(SELECT COUNT(*) FROM {} WHERE guid={})={}",table,guid,count); }
        static std::string Image(ManagedChallengeRewardBatch const& p,bool after)
        {
            auto const& r=p.request;
            auto const& k=p.fence.key;
            auto guard=ManagedCharacterSaveSql::ClearSaveHolds({p.fence,p.operation,0,0},true)+
                StringFormat(" AND EXISTS (SELECT 1 FROM characters c JOIN naxx_challenge_run h ON h.guid=c.guid"
                    " WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL AND c.level={}"
                    " AND h.activated_at={} AND h.schema_version={})"
                    " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND BINARY source=BINARY 'naxx-challenge-enrolled'"
                    " AND BINARY data=BINARY '1')=1"
                    " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND LOWER(source)='naxx-challenge-enrolled')=1"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending WHERE guid={})",
                    k.guid,k.account,r.durableLevel,r.activated,r.schema,k.guid,k.guid,k.guid);
            guard+=" AND "+Count("naxx_challenge_rule",k.guid,r.rules.size());
            guard+=" AND "+Count("naxx_challenge_milestone",k.guid,r.milestones.size());
            std::size_t claims=0;
            for (auto const& row:r.rules)
            {
                bool const ended=after && Ends(r,row);
                auto life=ended?L::Completed:row.status;
                auto end=ended?r.requestedAt:row.endedAt;
                guard+=StringFormat(" AND EXISTS (SELECT 1 FROM naxx_challenge_rule WHERE guid={}"
                    " AND BINARY rule_id=BINARY '{}' AND handler_version={} AND xp_multiplier_bits={}"
                    " AND disable_level={} AND item_reward_amount={} AND status='{}' AND {})",
                    k.guid,row.id,row.handler,row.xpBits,row.disableLevel,row.itemRewardAmount,Status(life),
                    end?StringFormat("ended_at={}",end):"ended_at IS NULL");
            }
            for (auto const& row:r.milestones)
            {
                auto key=StringFormat("guid={} AND BINARY rule_id=BINARY '{}' AND level={} AND reward_kind='{}'",
                    k.guid,row.rule,row.level,Kind(row.kind));
                guard+=StringFormat(" AND EXISTS (SELECT 1 FROM naxx_challenge_milestone WHERE {} AND reward_value={})",
                    key,row.value);
                auto time=after && Insert(r,row)?r.requestedAt:row.claimedAt;
                if (time)
                {
                    ++claims;
                    guard+=StringFormat(" AND EXISTS (SELECT 1 FROM naxx_challenge_reward_claim WHERE {} AND claimed_at={})",key,time);
                }
            }
            guard+=" AND "+Count("naxx_challenge_reward_claim",k.guid,claims);
            return guard;
        }
        // Canonical original full generic image, including absent claims.
        // Values and names have been validated before encoding.
        static std::string Payload(R const& r)
        {
            std::ostringstream out;
            out<<uint32(r.kind)<<':'<<r.activated<<':'<<r.requestedAt<<':'<<r.schema<<':'
                <<r.observedLevel<<':'<<r.durableLevel<<';';
            for (auto const& row:r.rules)
                out<<row.id<<':'<<row.handler<<':'<<row.xpBits<<':'<<row.disableLevel<<':'
                    <<row.itemRewardAmount<<':'<<uint32(row.status)<<':'<<row.endedAt<<';';
            out<<'|';
            for (auto const& row:r.milestones)
                out<<row.rule<<':'<<row.level<<':'<<uint32(row.kind)<<':'<<row.value<<':'<<row.claimedAt<<';';
            auto const raw=out.str();
            std::string hex; hex.reserve(raw.size()*2);
            constexpr char digits[]="0123456789ABCDEF";
            for (unsigned char ch:raw) { hex+=digits[ch>>4]; hex+=digits[ch&15]; }
            return hex;
        }
        static DurableCharacterFence Next(ManagedChallengeRewardBatch const& p)
        { auto f=p.fence; ++f.revision; return f; }
        static CharacterDatabaseTransaction Build(ManagedChallengeRewardBatch const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid challenge reward batch");
            auto const& f=p.fence;
            auto const& k=f.key;
            auto const& r=p.request;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,Image(p,false)));
            tx->Append(StringFormat("INSERT INTO cosmic_challenge_reward_batch_receipt"
                "(operation_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,attachment_generation,payload,ok)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},UNHEX('{}'),IF(ROW_COUNT()=1,0,NULL))",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,Payload(r)));
            // Use one bounded INSERT for every missing eligible non-item
            // claim, never replace an existing claim or create item mail.
            if (r.kind==K::NonItem)
            {
                std::string rows;
                for (auto const& row:r.milestones)
                    if (Insert(r,row))
                    {
                        if (!rows.empty()) rows+=',';
                        rows+=StringFormat("({},'{}',{},'{}',{})",k.guid,row.rule,row.level,Kind(row.kind),r.requestedAt);
                    }
                tx->Append("INSERT INTO naxx_challenge_reward_claim(guid,rule_id,level,reward_kind,claimed_at) VALUES "+rows);
            }
            else
            {
                std::string rules;
                for (auto const& row:r.rules)
                    if (Ends(r,row))
                    {
                        if (!rules.empty()) rules+=',';
                        rules+="'"+row.id+"'";
                    }
                tx->Append(StringFormat("UPDATE naxx_challenge_rule SET status='completed',ended_at={}"
                    " WHERE guid={} AND status='active' AND ended_at IS NULL AND rule_id IN ({})",
                    r.requestedAt,k.guid,rules));
            }
            tx->Append(StringFormat("UPDATE cosmic_challenge_reward_batch_receipt SET ok=IF(({}),1,NULL)"
                " WHERE operation_id={} AND ok=0",A::Current(Next(p))+" AND "+Image(p,true),p.operation));
            return tx;
        }
    public:
        static std::string Proof(ManagedChallengeRewardBatch const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid challenge reward proof");
            auto const& f=p.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_challenge_reward_batch_receipt"
                " WHERE operation_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND settled_revision={} AND claim_token=UNHEX('{}') AND attachment_generation={}"
                " AND payload=UNHEX('{}') AND ok=1)",p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,
                k.token,p.generation,Payload(p.request))+" AND "+A::Current(Next(p))+" AND "+Image(p,true);
        }
        static QueryCallback ReadProof(ManagedChallengeRewardBatch const& p)
        { return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p))); }
    };
}
