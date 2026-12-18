// CosmicCuddle: only for the initial character creation transaction.
#pragma once
#include "DatabaseEnv.h"

namespace Acore::PaidExpansionNewCharacter
{
    // Canonical v1 unpaid receipt. No entitlement or grandfathering.
    // Plain INSERT rejects collisions rather than replacing history.
    inline bool Append(CharacterDatabaseTransaction const& tx,uint32 guid)
    {
        if (!tx || !guid) return false;
        tx->Append(Acore::StringFormat(
            "INSERT INTO character_settings(guid,source,data) VALUES ({},'ip_paid_expansion','0 0 0 1 0 0 0 0 ')",guid));
        return true;
    }
}
