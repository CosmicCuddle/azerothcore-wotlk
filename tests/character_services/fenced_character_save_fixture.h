// DISPOSABLE ONLY: fenced ordinary-save proof of concept. No runtime
// schema, no Player mutation, no migration. The production adapter must
// reserve ALL keys and verify every affected field, not just fixture gold.
#pragma once
#include "alt_session_lease_transactions.h"
#include <limits>

namespace AltSaveHarness
{
    using namespace AltSessionHarness;
    struct Save
    {
        Owner owner;
        uint64 epoch;
        uint64 revision;
        uint64 id;
        uint32 before;
        uint32 requested;
    };

    inline bool ValidSave(Save const& s)
    {
        return Valid(s.owner) && s.epoch && s.revision &&
            s.revision<std::numeric_limits<uint64>::max() && s.id;
    }

    inline std::string Money(Save const& s,uint32 money)
    {
        return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND money={})",
            s.owner.guid,s.owner.account,money);
    }

    inline void AssertSave(CharacterDatabaseTransaction& tx,Save const& s,unsigned phase,
        std::string const& predicate)
    {
        if (!ValidSave(s)) throw std::invalid_argument("invalid save identity");
        tx->Append(StringFormat("INSERT INTO harness_alt_save_assertion(save_id,phase,ok)"
            " VALUES ({},{},IF(BINARY DATABASE()=BINARY 'ip_paid_harness' AND ({}),1,0))",
            s.id,phase,predicate));
    }

    // Effect and rejection race for EXACTLY the same original revision.
    // A rejection advances that revision atomically, so a late old SQL
    // effect cannot run after proof of no effect. No automatic retry.
    inline CharacterDatabaseTransaction Settle(Save const& s,bool apply,bool injectFailure=false)
    {
        if (!ValidSave(s)) throw std::invalid_argument("invalid save identity");
        auto tx=CharacterDatabase.BeginTransaction();
        tx->Append(StringFormat("UPDATE harness_alt_lease_active SET revision=revision+1"
            " WHERE BINARY DATABASE()=BINARY 'ip_paid_harness' AND guid={} AND account_id={}"
            " AND epoch={} AND epoch=({}) AND revision={} AND {}",
            s.owner.guid,s.owner.account,s.epoch,ExactEpoch(s.owner),s.revision,ClearOperation(s.owner)));
        AssertSave(tx,s,1,"ROW_COUNT()=1"); // immediate CAS proof
        AssertSave(tx,s,2,Money(s,s.before)+" AND "+OwnedActive(s.owner,s.revision+1)+
            " AND "+ClearOperation(s.owner));
        if (apply)
        {
            auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
            stmt->SetData(0,s.requested);
            stmt->SetData(1,s.owner.guid);
            tx->Append(stmt);
        }
        AssertSave(tx,s,3,Money(s,apply?s.requested:s.before));
        tx->Append(StringFormat("INSERT INTO harness_alt_save_journal(save_id,guid,account_id,"
            "lease_epoch,prior_revision,settled_revision,claim_token,outcome,before_money,requested_money)"
            " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},{},{})",
            s.id,s.owner.guid,s.owner.account,s.epoch,s.revision,s.revision+1,s.owner.token,
            apply?1:2,s.before,s.requested));
        if (injectFailure)
            AssertSave(tx,s,4,"0");
        return tx;
    }

    // Readback is valid only while exact owner/revision still held under
    // exclusive fixture writer coverage. Absence alone proves nothing.
    inline std::string Proof(Save const& s,bool applied)
    {
        if (!ValidSave(s)) throw std::invalid_argument("invalid save identity");
        return StringFormat("EXISTS (SELECT 1 FROM harness_alt_save_journal WHERE save_id={}"
            " AND guid={} AND account_id={} AND lease_epoch={} AND prior_revision={}"
            " AND settled_revision={} AND claim_token=UNHEX('{}') AND outcome={}"
            " AND before_money={} AND requested_money={})",
            s.id,s.owner.guid,s.owner.account,s.epoch,s.revision,s.revision+1,s.owner.token,
            applied?1:2,s.before,s.requested)
            +" AND "+OwnedActive(s.owner,s.revision+1)
            +" AND "+Money(s,applied?s.requested:s.before)+" AND "+ClearOperation(s.owner);
    }
}
