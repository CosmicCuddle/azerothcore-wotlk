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
        // This writes a protected settings row. The integrated writer fence
        // must classify parameter 0 as the character GUID before activation.
        auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_INS_ALT_UNPAID_RECEIPT);
        stmt->SetData(0,guid);
        tx->Append(stmt);
        return true;
    }
}
