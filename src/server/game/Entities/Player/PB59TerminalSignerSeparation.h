#pragma once

#include <algorithm>

namespace PB59::Custody::RecoveryProof
{
// Structural separation of pinned signing roles. Independent custody of
// private keys and trusted configuration remain deployment requirements.
template<class Key, class... OtherKeys>
[[nodiscard]] constexpr bool TerminalSignerSeparated(Key const& terminal, OtherKeys const&... others) noexcept
{
    auto nonzero = [](auto const& bytes) {
        return std::any_of(bytes.begin(), bytes.end(), [](auto value) { return value != 0; });
    };
    if (!terminal.identity.keyVersion || !nonzero(terminal.identity.issuer) || !nonzero(terminal.publicKey))
        return false;
    // Reject issuer reuse even if its key version changes, and reject the
    // same public key even when assigned a different issuer identity.
    return ((terminal.identity.issuer != others.identity.issuer &&
        terminal.publicKey != others.publicKey) && ...);
}
}
