#include "PB59DurableApprovalLedger.h"
#include <charconv>
#include <cstdlib>
#include <iostream>

using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

namespace
{
constexpr ReviewIssuer Issuer{{51}, 5};

constexpr SpentApproval MakeCandidate(std::uint8_t id, std::string_view variant)
{
    SpentApproval candidate{{{{9, 3, {29}}, {7, 13}}, Purpose::ClearUnchanged, "fixture-operator", {id}, {67}, {}},
        {{{69}, 71, 73}, {75}, {19}}, 31, 32, 40};
    if (variant == "purpose")
        candidate.binding.purpose = Purpose::ClearRecovered;
    else if (variant == "root")
        ++candidate.binding.target.root.ordinal;
    else if (variant == "timeline")
        ++candidate.lease.timeline[0];
    else if (variant == "lease")
        ++candidate.lease.transaction.connection;
    else if (variant == "expired")
        candidate.expiresAt = candidate.spentAt;
    return candidate;
}
}

int main(int argc, char** argv)
{
    if (argc != 5)
        return 1;
    std::string_view const action = argv[1], variant = argv[4];
    std::string_view const idText = argv[3];
    unsigned id = 0;
    auto const parsed = std::from_chars(idText.data(), idText.data() + idText.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != idText.data() + idText.size() || id > 255)
        return 1;
    DurableApprovalLedger const ledger(argv[2], {61});
    auto const candidate = MakeCandidate(static_cast<std::uint8_t>(id), variant);
    if (action == "read")
    {
        std::cout << static_cast<int>(ledger.Read(candidate, Issuer)) << '\n';
        return 0;
    }
    if (action == "wait-spend" && std::cin.get() != 'x')
        return 1;
    if (action != "spend" && action != "wait-spend" && action != "exit-after-spend")
        return 1;
    auto const result = ledger.TrySpend(candidate, Issuer);
    if (action == "exit-after-spend")
        std::_Exit(result == ApprovalSpend::Committed ? 91 : 1);
    std::cout << static_cast<int>(result) << '\n';
}
