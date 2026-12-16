/*
 * CosmicCuddle — explicit character-database dispatcher type.
 * Do not construct in production before the durable writer/admission
 * integration and release gates are complete. Existing pool methods
 * remain unchanged and no default/global instance is created.
 */
#pragma once

#include "DatabaseEnv.h"
#include "OrderedCharacterTransactionDispatcher.h"

namespace Acore::CharacterWriteOrdering
{
    using CharacterDatabaseDispatcher =
        TransactionDispatcher<DatabaseWorkerPool<CharacterDatabaseConnection>>;
}
