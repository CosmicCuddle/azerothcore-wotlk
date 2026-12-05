#pragma once

#include "PB59CustodyBoot.h"
#include "PB59CustodyClearance.h"

namespace PB59::Custody::RecoveryProof
{
struct StartupFence
{
    StoreScope scope;
    ClearanceDigest timeline;
    std::uint64_t token;

    bool operator==(StartupFence const&) const = default;
};

enum class ExecutionDisposition { PendingOrUnknown, AllReconciled };

template<class Reader>
concept GatewayBootReader = StartupSession<Reader> && requires(Reader& reader)
{
    { reader.AttestedTimeline() } noexcept -> std::same_as<std::optional<ClearanceDigest>>;
};

template<class Authority>
concept GatewayBootAuthority = requires(Authority& authority, StartupFence const& fence)
{
    { authority.CurrentStartupFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { authority.ReadExecutionDisposition(fence) } noexcept -> std::same_as<std::optional<ExecutionDisposition>>;
};

template<GatewayBootReader Reader, GatewayBootAuthority Authority>
[[nodiscard]] bool StartupFenceCurrent(Reader& reader, Authority& authority, StoreScope const& scope,
    std::optional<StartupFence> const& expected) noexcept
{
    return scope.Valid() && expected && expected->scope == scope && expected->token &&
        std::ranges::any_of(expected->timeline, [](auto byte) { return byte != 0; }) &&
        authority.CurrentStartupFence() == expected && reader.AttestedTimeline() == expected->timeline;
}

// AllReconciled includes independent spent execution records, even when
// their exact custody roots have no remaining active keys.
template<GatewayBootReader Reader, GatewayBootAuthority Authority>
[[nodiscard]] BootStatus InspectGatewayStartup(Reader& reader, Authority& authority, StoreScope const& scope) noexcept
{
    auto const fence = authority.CurrentStartupFence();
    if (!StartupFenceCurrent(reader, authority, scope, fence))
        return BootStatus::Unconfirmed;
    auto const custody = InspectBeforeUpdates(reader, scope);
    if (custody != BootStatus::Ready)
        return custody;
    auto const execution = authority.ReadExecutionDisposition(*fence);
    if (!StartupFenceCurrent(reader, authority, scope, fence))
        return BootStatus::Unconfirmed;
    if (execution == ExecutionDisposition::AllReconciled)
        return BootStatus::Ready;
    return execution == ExecutionDisposition::PendingOrUnknown ? BootStatus::Unresolved : BootStatus::Unconfirmed;
}

}
