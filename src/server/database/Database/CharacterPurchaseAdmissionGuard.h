// CosmicCuddle — retained Alt Progression purchases must not be bypassed
// by a new character load, a direct holder, or a configuration reload.
#pragma once
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryResult.h"

namespace Acore::CharacterWriteOrdering
{
    // Read-only admission check, not a recovery or writer lock. Absent
    // schema preserves ordinary legacy login only when it is not required.
    // A commissioned schema must not be removed while the realm runs.
    // Requires the character DB account to see its own schema metadata.
    inline bool MayLoadWithoutPendingPurchase(uint32 guid,bool schemaRequired)
    {
        if (!guid) return false;
        // CSA-CLA-001: a purchase still under protection, or a quarantined
        // character (uncertain step, refused write, raw SQL after debit),
        // refuses every load path. This check issues no token: a load that
        // passes must still be admitted with AdmitCharacterLoad(), which
        // refuses a second concurrent attachment. The durable hold row
        // (ip_alt_active_operation) is checked below and survives restart.
        if (CharacterDatabase.BlocksCharacterAdmission(guid)) return false;
        auto table=CharacterDatabase.Query(
            "SELECT COUNT(*),COALESCE(SUM(TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB'),0)"
            " FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
            " AND BINARY TABLE_NAME=BINARY 'ip_alt_active_operation'");
        if (!table || table->GetRowCount()!=1) return false;
        auto* t=table->Fetch();
        if (t[0].IsNull() || t[1].IsNull()) return false;
        auto count=t[0].Get<uint64>();
        if (!count) return !schemaRequired;
        if (count!=1 || t[1].Get<uint64>()!=1) return false;
        auto columns=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.COLUMNS"
            " WHERE TABLE_SCHEMA=DATABASE() AND BINARY TABLE_NAME=BINARY 'ip_alt_active_operation'"
            " AND BINARY COLUMN_NAME=BINARY 'buyer_guid' AND DATA_TYPE='int'");
        if (!columns || columns->GetRowCount()!=1 || columns->Fetch()[0].IsNull() ||
            columns->Fetch()[0].Get<uint64>()!=1) return false;
        // Refuse all retained operation kinds, irrespective of config or
        // ownership mode. Never delete, settle or assume a missing row
        // is proof of an earlier debit outcome.
        auto active=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid={}",guid);
        return active && active->GetRowCount()==1 && !active->Fetch()[0].IsNull() &&
            active->Fetch()[0].Get<uint64>()==0;
    }
}
