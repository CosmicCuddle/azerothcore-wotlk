#pragma once

#include "PB59CustodyWriter.h"

namespace PB59::Custody
{
struct SealedGrantItems
{
    std::array<std::uint32_t, MaximumGrantCandidates> items{};
    std::size_t count = 0;

    [[nodiscard]] std::span<std::uint32_t const> Items() const noexcept { return std::span(items).first(count); }
};

// Read is bound to the locked root and the same transaction as its consumer.
template<class Read>
[[nodiscard]] std::optional<SealedGrantItems> ReadSealedGrantItems(
    Read&& read, AllocatorIncarnation const& allocator) noexcept
{
    auto const count = read(GrantStatement::LockSet, allocator);
    if (!count || *count > MaximumGrantCandidates || read(GrantStatement::CountCandidates) != *count)
        return std::nullopt;

    SealedGrantItems result;
    std::uint32_t previous = 0;
    for (std::size_t position = 0; position < *count; ++position)
    {
        auto const item = read(GrantStatement::LockCandidateAt, position);
        if (!item || *item <= previous || *item > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;
        previous = static_cast<std::uint32_t>(*item);
        result.items[position] = previous;
    }
    result.count = static_cast<std::size_t>(*count);
    return result;
}
}
