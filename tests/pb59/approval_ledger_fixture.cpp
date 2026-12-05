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

ReviewedItemWrite const Original{43, 45, 47, 49, 51, 53, {71}};

struct StatusSource
{
    SpentApproval const& candidate;
    std::string_view action;

    std::optional<ReconciliationAttempt> ReadAuthenticatedAttempt(GatewayRequest const&)
    {
        auto lease = candidate.lease;
        if (action == "reconcile-other-lease")
            ++lease.transaction.serial;
        return ReconciliationAttempt{candidate.binding, Original, {}, {}, lease};
    }

    bool ExecutionFencedAndTerminal(ReconciliationAttempt const&) { return action != "reconcile-live"; }

    std::optional<CustodyStatusSnapshot> ReadPrimarySnapshot(ReconciliationAttempt const&)
    {
        CustodyStatusSnapshot snapshot{candidate.binding.target, candidate.lease.timeline,
            Original, {}, {}, {}, {AuditState::Unresolved, {}, {}, {}}, {Original.owner}, Original.items};
        if (action == "reconcile-success")
        {
            snapshot.audit = {AuditState::Complete, Resolution::VerifiedUnchanged,
                candidate.binding.operatorId, candidate.binding.reviewDigest};
            snapshot.activeOwners.clear();
            snapshot.activeItems.clear();
        }
        return snapshot;
    }
};

struct StartupOwner
{
    std::optional<StartupFence> fence;
    std::optional<StartupFence> CurrentStartupFence() noexcept { return fence; }
};

struct StartupReader
{
    StartupFence const& fence;
    bool unresolved;

    std::optional<ClearanceDigest> AttestedTimeline() noexcept { return fence.timeline; }
    GrantIsolation CheckGrantIsolation(StoreScope const& scope) noexcept
    {
        return scope == fence.scope ? GrantIsolation::Accepted : GrantIsolation::Refused;
    }
    bool BeginReadOnlyAttested() noexcept { return true; }
    bool FinishReadOnly() noexcept { return true; }
    void Abandon() noexcept {}
    std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const>) noexcept
    {
        if (sql == Statement::CountStores || sql == Statement::ReadStore)
            return 1;
        if (sql == Statement::HasUnresolvedCustody)
            return unresolved;
        return std::nullopt;
    }
};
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
    if (action == "disposition" || action == "admit" || action == "admit-held")
    {
        StartupFence const fence{candidate.binding.target.scope, candidate.lease.timeline, 42};
        StartupOwner owner{fence};
        if (variant == "lost-fence")
            owner.fence.reset();
        LedgerBootAuthority authority(owner, ledger);
        if (action == "disposition")
        {
            auto const state = authority.ReadExecutionDisposition(fence);
            std::cout << (state ? static_cast<int>(*state) : 2) << '\n';
        }
        else
        {
            StartupReader reader{fence, action == "admit-held"};
            std::cout << static_cast<int>(InspectGatewayStartup(reader, authority, fence.scope)) << '\n';
        }
        return 0;
    }
    if (action.starts_with("reconcile-"))
    {
        StatusSource source{candidate, action};
        RecoveryStatusReader reader(source);
        std::cout << static_cast<int>(ledger.Reconcile(candidate, Issuer, reader)) << '\n';
        return 0;
    }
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
