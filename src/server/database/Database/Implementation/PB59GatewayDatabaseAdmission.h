#pragma once

#include "DatabaseLoader.h"
#include "PB59GatewayStartup.h"

namespace PB59::Custody::RecoveryProof
{
// The caller holds the real fence and keeps reader and authority alive
// through database loading and subsequent Worldserver admission. The
// loader checks continuity at each step and closes pools if it is lost.
template<GatewayBootReader Reader, GatewayBootAuthority Authority>
[[nodiscard]] DatabaseLoader MakeGatewayDatabaseLoader(std::string const& logger, uint32 updateFlags,
    std::string_view modules, Reader& reader, Authority& authority, StoreScope scope)
{
    auto const held = authority.CurrentStartupFence();
    auto const current = [&reader, &authority, scope, held]
    {
        return StartupFenceCurrent(reader, authority, scope, held);
    };
    auto const preflight = [&reader, &authority, scope, current]
    {
        return current() && InspectGatewayStartup(reader, authority, scope) == BootStatus::Ready && current();
    };
    return DatabaseLoader(logger, updateFlags, modules, preflight, current);
}
}
