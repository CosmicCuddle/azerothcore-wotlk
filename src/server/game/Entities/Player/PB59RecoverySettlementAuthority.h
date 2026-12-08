#pragma once

#include "PB59GatewayReconciliation.h"
#include <functional>
#include <mutex>
#include <utility>

namespace PB59::Custody::RecoveryProof
{
struct RecoveryStatusCaller
{
    ClearanceDigest principal, session;

    bool operator==(RecoveryStatusCaller const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return RestartGrantDetail::Nonzero(principal) && RestartGrantDetail::Nonzero(session);
    }
};

struct RecoverySettlementTarget
{
    RecoveryStatusCaller caller;
    GatewayRequest request;
    StartupFence fence;
    ClearanceDigest spendDigest;

    bool operator==(RecoverySettlementTarget const&) const = default;
};

struct RecoverySettlementGrant
{
    RecoverySettlementTarget target;
    std::uint64_t validFrom, validUntil;
};

// Trusted provisioning owns this instance and its non-regressing clock.
// Revoke before publishing changes that invalidate this caller or fence.
// Expiry bars admission to commit. An admitted commit holds its lease
// until SQLite returns so revocation cannot overtake an in-flight commit.
class RecoverySettlementAuthority final
{
public:
    class Lease final
    {
    public:
        Lease(Lease&&) noexcept = default;
        Lease& operator=(Lease&&) = delete;

        [[nodiscard]] bool Current() const noexcept
        {
            return _lock.owns_lock() && _authority.GrantCurrent();
        }

        [[nodiscard]] bool Matches(GatewayRequest const& request, ClearanceDigest const& digest) const noexcept
        {
            return Current() && _authority._grant.target.request == request &&
                _authority._grant.target.spendDigest == digest;
        }

    private:
        friend class RecoverySettlementAuthority;

        Lease(RecoverySettlementAuthority const& authority, std::unique_lock<std::mutex> lock) noexcept
            : _authority(authority), _lock(std::move(lock)) {}

        RecoverySettlementAuthority const& _authority;
        std::unique_lock<std::mutex> _lock;
    };

    RecoverySettlementAuthority(RecoverySettlementGrant grant, std::function<std::uint64_t()> clock)
        : _grant(std::move(grant)), _clock(std::move(clock)) {}

    [[nodiscard]] std::optional<Lease> Acquire(RecoverySettlementTarget const& target)
    {
        std::unique_lock lock(_mutex);
        if (!_grant.target.caller.Valid() || !target.fence.token || target.fence.scope != target.request.target.scope ||
            !RestartGrantDetail::Nonzero(target.fence.timeline) || !RestartGrantDetail::Nonzero(target.spendDigest) ||
            !target.request.target.Valid() || !RestartGrantDetail::Nonzero(target.request.approval) ||
            _grant.target != target || !GrantCurrent())
            return std::nullopt;
        return Lease(*this, std::move(lock));
    }

    void Revoke()
    {
        std::lock_guard lock(_mutex);
        _revoked = true;
    }

private:
    [[nodiscard]] bool GrantCurrent() const noexcept
    {
        if (_revoked || !_clock || !_grant.validFrom)
            return false;
        try
        {
            auto const now = _clock();
            return _grant.validFrom <= now && now < _grant.validUntil;
        }
        catch (...)
        {
            return false;
        }
    }

    RecoverySettlementGrant const _grant;
    std::function<std::uint64_t()> const _clock;
    std::mutex _mutex;
    bool _revoked = false;
};
}
