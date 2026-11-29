#pragma once

#include "PB59BoundSnapshotReadback.h"
#include "PB59LocalDecodedReadback.h"

namespace PB59::Recovery::ReadbackWire
{
// Keep the local diagnostic route opt-in at the include seam. Existing
// snapshot users do not acquire the local connection or metadata headers.
template<typename Readback>
BoundSnapshotReadback<Readback> BoundSnapshotReadback<Readback>::RunLocal(
    Request request, LocalReadbackSettings const& settings) noexcept
{
    std::optional<InventoryReadbackRows> rows;
    if (request.Key())
        rows = ExecuteLocalDecodedReadback(settings, request.Items());
    return BoundSnapshotReadback(std::move(request), std::move(rows));
}
}
