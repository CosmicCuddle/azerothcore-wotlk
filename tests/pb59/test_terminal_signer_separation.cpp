#include "PB59TerminalSignerSeparation.h"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>

using PB59::Custody::RecoveryProof::TerminalSignerSeparated;
struct Key
{
    struct Identity { std::array<std::uint8_t, 32> issuer{}; unsigned keyVersion = 1; } identity;
    std::array<std::uint8_t, 32> publicKey{};
};
Key Make(unsigned i)
{
    Key key;
    key.identity.issuer[0] = static_cast<std::uint8_t>(i);
    key.publicKey[0] = static_cast<std::uint8_t>(i + 32);
    return key;
}
int main()
{
    unsigned checks = 0;
    auto check = [&](bool value) { if (!value) std::abort(); ++checks; };
    std::array<Key, 6> roles{Make(1), Make(2), Make(3), Make(4), Make(5), Make(6)};
    auto test = [&](Key const& terminal) {
        return TerminalSignerSeparated(terminal, roles[0], roles[1], roles[2], roles[3], roles[4], roles[5]);
    };
    check(test(Make(7)));
    for (auto const& role : roles)
    {
        check(!test(role));
        auto sameIssuer = Make(7);
        sameIssuer.identity.issuer = role.identity.issuer;
        sameIssuer.identity.keyVersion = 2;
        check(!test(sameIssuer));
        auto samePublic = Make(7);
        samePublic.publicKey = role.publicKey;
        check(!test(samePublic));
    }
    auto invalid = Make(7);
    invalid.identity.keyVersion = 0;
    check(!test(invalid));
    invalid = Make(7);
    invalid.identity.issuer = {};
    check(!test(invalid));
    invalid = Make(7);
    invalid.publicKey = {};
    check(!test(invalid));
    std::cout << checks << " signer separation checks passed\n";
}
