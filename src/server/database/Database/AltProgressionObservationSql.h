// CosmicCuddle: candidate event evidence, not earned progression authority.
#pragma once
#include "DatabaseEnv.h"
#include "QueryResult.h"
#include "Field.h"

namespace Acore::AltProgressionObservation
{
    struct Event
    {
        uint32 guid=0, account=0;
        uint8 stage=0, kind=0;
        uint32 id=0;
        uint64 observedAt=0;
    };

    inline bool Valid(Event const& e)
    {
        return e.guid && e.account && e.stage>=1 && e.stage<=18 &&
            e.kind<=1 && e.id && e.observedAt;
    }

    inline bool SchemaPresent()
    {
        auto row=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
            " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME='ip_alt_event_observation'");
        return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() &&
            row->Fetch()[0].Get<uint64>()==1;
    }

    // Append AFTER ordinary character and quest writes in the same full-save
    // transaction. Missing current ownership/marker/reward inserts nothing.
    // A duplicate retry retains the original event/time, not a new grant.
    // Caller supplies only fresh event callbacks, never loaded diagnostics.
    inline bool Append(CharacterDatabaseTransaction const& tx,Event const& e)
    {
        if (!tx || !Valid(e)) return false;
        auto quest=e.kind==1 ? Acore::StringFormat(
            " AND EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid={} AND quest={} AND active=1)",e.guid,e.id) : "";
        tx->Append(Acore::StringFormat(
            "INSERT INTO ip_alt_event_observation(character_guid,account_id,stage,event_kind,event_id,observed_at)"
            " SELECT {},{},{},{},{},{} FROM DUAL"
            " WHERE EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL)"
            " AND EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE guid={} AND quest={} AND active=1){}"
            " ON DUPLICATE KEY UPDATE observed_at=ip_alt_event_observation.observed_at",
            e.guid,e.account,e.stage,e.kind,e.id,e.observedAt,e.guid,e.account,e.guid,66000u+e.stage,quest));
        return true;
    }
}
