// CosmicCuddle - read-only durable repair intent inspection, fixture only.
// No recovery mutation, retry, refund, attachment, release or success packet.
#pragma once
#include "ManagedRepairFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    enum class RepairIntentObservation { Unverified, ReservedPreimage, CommittedPostimage };

    inline RepairIntentObservation InspectRepairIntentFixture(uint64 attempt,uint32 guid,uint32 account)
    {
        using O=RepairIntentObservation;
        using S=ManagedRepairFixtureSql;
        if (!attempt || !guid || !account) return O::Unverified;
        // Called only with the reviewed installed disposable schema. No
        // caller-supplied replacement preimage or token after a restart.
        auto row=CharacterDatabase.Query(
            "SELECT guid,account_id,epoch,prior_revision,HEX(claim_token),npc_guid,item_guid,item_entry,"
            " slot,before_money,cost,before_durability,after_durability,prepared_at"
            " FROM repair_fixture_intent WHERE attempt_id={} AND guid={} AND account_id={}",attempt,guid,account);
        if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=14) return O::Unverified;
        auto* v=row->Fetch();
        for (unsigned i=0;i<14;++i) if (v[i].IsNull()) return O::Unverified;
        ManagedRepairFixture p{{{v[0].Get<uint32>(),v[1].Get<uint32>(),v[4].Get<std::string>()},
            v[2].Get<uint64>(),v[3].Get<uint64>()},attempt,v[5].Get<uint64>(),v[13].Get<uint64>(),
            v[6].Get<uint32>(),v[7].Get<uint32>(),v[9].Get<uint32>(),v[10].Get<uint32>(),
            v[11].Get<uint16>(),v[12].Get<uint16>(),v[8].Get<uint8>()};
        if (!S::Valid(p) || p.fence.key.guid!=guid || p.fence.key.account!=account) return O::Unverified;
        auto const pre=ManagedCharacterAdmissionSql::Current(p.fence)+" AND "+S::OpenAttempt(p)+" AND "+
            S::ClearPurchase(p)+" AND "+S::ExactImage(p,false)+
            StringFormat(" AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",attempt);
        // Recheck exact persisted intent in the same observation as both
        // mutually exclusive images. A missing receipt alone proves nothing.
        auto proof=CharacterDatabase.Query("SELECT IF(({}) AND ({}),1,0),IF(({}) AND ({}),1,0)",
            S::Intent(p),pre,S::Intent(p),S::Proof(p));
        if (!proof || proof->GetRowCount()!=1 || proof->GetFieldCount()!=2) return O::Unverified;
        auto* fields=proof->Fetch();
        if (fields[0].IsNull() || fields[1].IsNull()) return O::Unverified;
        auto before=fields[0].Get<uint32>(),after=fields[1].Get<uint32>();
        if (before==1 && after==0) return O::ReservedPreimage;
        if (before==0 && after==1) return O::CommittedPostimage;
        return O::Unverified;
    }
}
