#pragma once

#include "PB59LocalMetadataCheckedReadback.h"
#include "PB59ExecuteDecodedReadback.h"

namespace PB59::Recovery::ReadbackWire
{
// Diagnostic only. All three projections originate from the same one-shot
// local session, including its identity and pre/post schema checks. The
// original item set bounds decoding; preserve missing/unexpected rows for
// the comparator. No raw input, retry, hold release or native caller here.
[[nodiscard]] inline std::optional<InventoryReadbackRows> ExecuteLocalDecodedReadback(
    LocalReadbackSettings const& settings, std::span<std::uint64_t const> items) noexcept
{
    if (items.empty() || items.size() > MaximumReadbackItems)
        return std::nullopt;
    auto owned = ExecuteLocalMetadataCheckedReadback(settings, items);
    if (!owned)
        return std::nullopt;
    return QueryExecutionDetail::DecodeBufferedReadback(*owned, items.size());
}
}
