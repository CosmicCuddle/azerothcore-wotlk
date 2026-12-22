// CosmicCuddle - isolated shared service admission candidate.
// Not a runtime API. Both proposed reservation writers must use the
// existing durable owner row in the SAME transaction. No new registry.
#pragma once
#include "ManagedRepairFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    class SharedServiceAdmissionFixtureSql
    {
    public:
        static std::string ClearChallenge(uint32 guid)
        {
            if (!guid) throw std::invalid_argument("invalid shared owner");
            return StringFormat("NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE open_guid={})",guid);
        }

        // Fixture-only repair identity mapping, not Challenge ABI.
        // Lock the actual existing owner row first. No revision change:
        // this reservation precedes the existing repair effect CAS.
        // The exact fence is rechecked in the guarded INSERT. Never use
        // ROW_COUNT for a no-op UPDATE, and never infer release from it.
        static CharacterDatabaseTransaction ReserveRepair(ManagedRepairFixture const& p)
        {
            if (!ManagedRepairFixtureSql::Valid(p))
                throw std::invalid_argument("invalid repair reservation");
            using S=ManagedRepairFixtureSql;
            auto const& f=p.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            // Check Challenge absence while acquiring the common owner row,
            // NOT via a self-reference inside the subsequent INSERT VALUES.
            // A competing open journal makes the NOT NULL revision assertion
            // fail. The existing unique open_guid is a second atomic guard.
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=IF(({}),revision,NULL)"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}",
                ClearChallenge(k.guid),k.guid,k.account,f.epoch,f.revision));
            auto guard=ManagedCharacterAdmissionSql::Current(f)+" AND "+S::ClearPurchase(p)+" AND "+
                S::ExactImage(p,false);
            // Existing open_guid unique key is the durable Challenge hold.
            // Reject on missing fence, either competing hold or changed
            // preimage. Strict NOT NULL + CHECK aborts the transaction.
            tx->Append(StringFormat("INSERT INTO naxx_challenge_payment_attempt"
                " (attempt_id,guid,service_kind,npc_guid,offer_id,quantity,copper,balance_before,prepared_at)"
                " VALUES ({},IF(({}),{},NULL),4,{},{},1,{},{},{})",
                p.attempt,guard,k.guid,p.npc,p.item,p.cost,p.beforeMoney,p.prepared));
            return tx;
        }

        // The original attempt and immutable typed preimage are committed
        // together, before any effect. No new admission registry or new
        // service ABI. The old fixture path remains separate.
        static CharacterDatabaseTransaction ReserveRepairWithIntent(ManagedRepairFixture const& p)
        {
            auto tx=ReserveRepair(p);
            auto const& f=p.fence; auto const& k=f.key;
            tx->Append(StringFormat("INSERT INTO repair_fixture_intent"
                " (attempt_id,guid,account_id,epoch,prior_revision,claim_token,npc_guid,"
                "item_guid,item_entry,slot,before_money,cost,before_durability,after_durability,prepared_at)"
                " VALUES ({},{},{},{},{},UNHEX('{}'),{},{},{},{},{},{},{},{},{})",
                p.attempt,k.guid,k.account,f.epoch,f.revision,k.token,p.npc,p.item,p.entry,
                static_cast<unsigned>(p.slot),p.beforeMoney,p.cost,p.durability,p.maximum,p.prepared));
            return tx;
        }

        static std::string ReservedRepair(ManagedRepairFixture const& p)
        {
            return ManagedCharacterAdmissionSql::Current(p.fence)+" AND "+
                ManagedRepairFixtureSql::OpenAttempt(p)+" AND "+
                ManagedRepairFixtureSql::ClearPurchase(p)+" AND "+
                ManagedRepairFixtureSql::ExactImage(p,false);
        }
    };
}
