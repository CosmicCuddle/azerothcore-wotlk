// CosmicCuddle - exact original Hardcore death transition, shared ordered lane.
// Candidate only: never infer a death event from a later level or corpse.
#pragma once
#include "ManagedCharacterSaveSql.h"

namespace Acore::CharacterWriteOrdering
{
    struct ManagedChallengeHardcoreDeath
    {
        DurableCharacterFence fence;
        uint64 operation=0,generation=0,activated=0,diedAt=0;
        uint32 schema=0,handler=0,xpBits=0,disableLevel=0,itemRewardAmount=0,deathLevel=0;
    };

    class ManagedChallengeHardcoreDeathSql
    {
        using A=ManagedCharacterAdmissionSql;
        friend class ManagedCharacterCoordinator;

        static std::string Rule(ManagedChallengeHardcoreDeath const& p,bool failed)
        {
            auto const& k=p.fence.key;
            return StringFormat("EXISTS (SELECT 1 FROM characters c JOIN naxx_challenge_run h ON h.guid=c.guid"
                " JOIN naxx_challenge_rule r ON r.guid=c.guid"
                " WHERE c.guid={} AND c.account={} AND c.deleteDate IS NULL"
                " AND h.activated_at={} AND h.schema_version={} AND BINARY r.rule_id=BINARY 'hardcore'"
                " AND r.handler_version={} AND r.xp_multiplier_bits={} AND r.disable_level={} AND r.item_reward_amount={}"
                " AND {})",
                k.guid,k.account,p.activated,p.schema,p.handler,p.xpBits,p.disableLevel,p.itemRewardAmount,
                failed?StringFormat("r.status='failed' AND r.ended_at={}",p.diedAt):"r.status='active' AND r.ended_at IS NULL");
        }

        static std::string SharedGuard(ManagedChallengeHardcoreDeath const& p)
        {
            auto const guid=p.fence.key.guid;
            return ManagedCharacterSaveSql::ClearSaveHolds({p.fence,p.operation,0,0},true)+
                StringFormat(" AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND BINARY source=BINARY 'naxx-challenge-enrolled'"
                    " AND BINARY data=BINARY '1')=1"
                    " AND (SELECT COUNT(*) FROM character_settings WHERE guid={} AND LOWER(source)='naxx-challenge-enrolled')=1"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_rule WHERE guid={} AND rule_id='semi-hardcore')"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending WHERE guid={})"
                    " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_hardcore_recovery WHERE guid={})",
                    guid,guid,guid,guid,guid);
        }

        static std::string Death(ManagedChallengeHardcoreDeath const& p)
        {
            return StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_hardcore_death WHERE guid={}"
                " AND BINARY rule_id=BINARY 'hardcore' AND death_level={} AND died_at={})",
                p.fence.key.guid,p.deathLevel,p.diedAt);
        }

        static DurableCharacterFence Next(ManagedChallengeHardcoreDeath const& p)
        {
            auto f=p.fence; ++f.revision; return f;
        }

        static std::string Image(ManagedChallengeHardcoreDeath const& p)
        {
            return A::Current(Next(p))+" AND "+SharedGuard(p)+" AND "+Rule(p,true)+" AND "+Death(p);
        }

        static CharacterDatabaseTransaction Build(ManagedChallengeHardcoreDeath const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Hardcore death");
            auto const& f=p.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_hardcore_death WHERE guid={})",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                SharedGuard(p),Rule(p,false),k.guid));
            // The first statement must advance the ORIGINAL owner exactly
            // once. Strict NOT NULL constraints force rollback on refusal.
            tx->Append(StringFormat("INSERT INTO cosmic_challenge_hardcore_death_receipt"
                "(operation_id,guid,account_id,epoch,prior_revision,settled_revision,claim_token,attachment_generation,"
                "activated_at,schema_version,handler_version,xp_multiplier_bits,disable_level,item_reward_amount,death_level,died_at,ok)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},{},{},{},{},{},{},{},{},IF(ROW_COUNT()=1,0,NULL))",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,
                p.activated,p.schema,p.handler,p.xpBits,p.disableLevel,p.itemRewardAmount,p.deathLevel,p.diedAt));
            tx->Append(StringFormat("INSERT INTO naxx_challenge_hardcore_death(guid,rule_id,death_level,died_at)"
                " VALUES ({},'hardcore',{},{})",k.guid,p.deathLevel,p.diedAt));
            tx->Append(StringFormat("UPDATE naxx_challenge_rule SET status='failed',ended_at={}"
                " WHERE guid={} AND BINARY rule_id=BINARY 'hardcore' AND status='active' AND ended_at IS NULL",
                p.diedAt,k.guid));
            tx->Append(StringFormat("UPDATE cosmic_challenge_hardcore_death_receipt SET ok=IF(({}),1,NULL)"
                " WHERE operation_id={} AND ok=0",Image(p),p.operation));
            return tx;
        }

    public:
        static bool Valid(ManagedChallengeHardcoreDeath const& p)
        {
            return A::Valid(p.fence) && p.fence.revision<std::numeric_limits<uint64>::max() &&
                p.operation && p.generation && p.activated && p.diedAt>=p.activated &&
                p.schema>=1 && p.schema<=3 && p.handler==1 && p.deathLevel && p.deathLevel<=255;
        }

        static bool Same(ManagedChallengeHardcoreDeath const& a,ManagedChallengeHardcoreDeath const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch &&
                a.fence.revision==b.fence.revision && a.operation==b.operation && a.generation==b.generation &&
                a.activated==b.activated && a.diedAt==b.diedAt && a.schema==b.schema && a.handler==b.handler &&
                a.xpBits==b.xpBits && a.disableLevel==b.disableLevel && a.itemRewardAmount==b.itemRewardAmount &&
                a.deathLevel==b.deathLevel;
        }

        static std::string Proof(ManagedChallengeHardcoreDeath const& p)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid Hardcore death proof");
            auto const& f=p.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_challenge_hardcore_death_receipt"
                " WHERE operation_id={} AND guid={} AND account_id={} AND epoch={} AND prior_revision={}"
                " AND settled_revision={} AND claim_token=UNHEX('{}') AND attachment_generation={}"
                " AND activated_at={} AND schema_version={} AND handler_version={} AND xp_multiplier_bits={}"
                " AND disable_level={} AND item_reward_amount={} AND death_level={} AND died_at={} AND ok=1)",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.generation,
                p.activated,p.schema,p.handler,p.xpBits,p.disableLevel,p.itemRewardAmount,p.deathLevel,p.diedAt)+
                " AND "+Image(p);
        }

        static QueryCallback ReadProof(ManagedChallengeHardcoreDeath const& p)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p)));
        }
    };
}
