#pragma once

#include "PB59MySqlRecoveryStatusSession.h"
#include "PB59DurableRecoveryStatus.h"
#include "PB59MySqlRecoveryFence.h"

namespace PB59::Custody::RecoveryProof
{
template<class Authority>
concept MySqlRecoveryStatusAccess = MySqlRecoveryStatusAuthority<Authority> &&
    requires(Authority& authority, GatewayRequest const& request, StartupFence const& fence)
{
    { authority.AuthorizeRecoveryStatus(request, fence) } noexcept -> std::same_as<bool>;
    { authority.ReadRetainedRecoveryStatus(request, fence) } -> std::same_as<std::optional<SignedStatusEvidence>>;
};

// The authority is bound to the authenticated caller outside this adapter.
// A request supplies only its target, purpose and approval ID. Recheck the
// caller's access and the original physical fence around the single native
// read. The fence must already have tracked the exact worker before BEGIN.
template<MySqlRecoveryStatusAccess Authority>
class MySqlRecoveryStatusOwner final
{
public:
    MySqlRecoveryStatusOwner(Authority& authority, MySqlRecoveryFence& physicalFence,
        MySqlCustodyConnection::Connection observer, MySqlCustodyObserverSettings settings,
        ClearanceTransaction const& observerTransaction)
        : _authority(authority), _physicalFence(physicalFence), _fence(settings.fence),
        _primary{_fence.timeline, settings.serverUuid}, _observerConnection(settings.connectionId),
        _session(std::move(observer), std::move(settings), observerTransaction, authority) {}

    [[nodiscard]] ReconciliationResult Inspect(GatewayRequest const& request, DurableApprovalLedger const& ledger,
        Purpose purpose, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys) noexcept
    {
        if (_used.test_and_set(std::memory_order_relaxed))
            return ReconciliationResult::ConflictingOrUnknown;
        DurableRecoveryStatusSource source(*this, ledger, _fence, purpose, reviewKey, keys);
        RecoveryStatusReader reader(source);
        auto const result = reader.Inspect(request);
        _session.Abandon();
        return result;
    }

    [[nodiscard]] std::optional<StartupFence> CurrentStatusFence() noexcept { return _authority.CurrentStatusFence(); }

    [[nodiscard]] std::optional<SignedStatusEvidence> ReadAuthorizedStatusEvidence(GatewayRequest const& request,
        StartupFence const& fence)
    {
        if (_request || !Authorized(request, fence))
            return std::nullopt;
        auto proof = _authority.ReadRetainedRecoveryStatus(request, fence);
        if (!proof || !Authorized(request, fence))
            return std::nullopt;
        _request = request;
        return proof;
    }

    [[nodiscard]] bool ConfirmStatusExecutionTerminated(ExecutionLease const& execution, StartupFence const& fence)
    {
        return _request && _observerConnection && Authorized(*_request, fence) &&
            _physicalFence.ConfirmTerminated(execution, _primary, _observerConnection) && Authorized(*_request, fence);
    }

    [[nodiscard]] std::optional<CustodyStatusSnapshot> ReadPrimaryStatusSnapshot(
        ReconciliationAttempt const& attempt, StartupFence const& fence)
    {
        if (!_request || !StatusEvidenceDetail::MatchesRequest(*_request, attempt.approved) ||
            !Authorized(*_request, fence))
            return std::nullopt;
        auto result = _session.ReadPrimaryStatusSnapshot(attempt, fence);
        return Authorized(*_request, fence) ? std::move(result) : std::nullopt;
    }

private:
    [[nodiscard]] bool Authorized(GatewayRequest const& request, StartupFence const& fence) noexcept
    {
        return fence == _fence && CurrentStatusFence() == _fence &&
            _authority.AuthorizeRecoveryStatus(request, fence) && CurrentStatusFence() == _fence;
    }

    Authority& _authority;
    MySqlRecoveryFence& _physicalFence;
    StartupFence const _fence;
    MySqlRecoveryPrimary const _primary;
    std::uint64_t const _observerConnection;
    MySqlRecoveryStatusSession<Authority> _session;
    std::optional<GatewayRequest> _request;
    std::atomic_flag _used{};
};
}
