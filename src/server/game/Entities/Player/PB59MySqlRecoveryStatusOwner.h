#pragma once

#include "PB59MySqlRecoveryStatusSession.h"
#include "PB59DurableRecoveryStatus.h"
#include "PB59MySqlRecoveryFence.h"
#include "PB59RecoverySettlementAuthority.h"
#include "PB59SignedTerminalRecovery.h"
#include "PB59TerminalSignerSeparation.h"
#include <functional>

namespace PB59::Custody::RecoveryProof
{
template<class Authority>
concept MySqlRecoveryStatusAccess = MySqlRecoveryStatusAuthority<Authority> &&
    requires(Authority& authority, GatewayRequest const& request, StartupFence const& fence)
{
    { authority.AuthorizeRecoveryStatus(request, fence) } noexcept -> std::same_as<bool>;
    { authority.ReadRetainedRecoveryStatus(request, fence) } -> std::same_as<std::optional<SignedStatusEvidence>>;
};

template<class Authority>
concept MySqlRetainedTerminalStatusAccess = MySqlRecoveryStatusAccess<Authority> &&
    requires(Authority& authority, GatewayRequest const& request, StartupFence const& fence)
{
    { authority.ReadRetainedTerminalEvidence(request, fence) }
        -> std::same_as<std::optional<SignedTerminalRecoveryEvidence>>;
    { authority.StatusTime() } noexcept -> std::same_as<std::uint64_t>;
};

template<class Authority>
concept MySqlSettlementStatusAccess = requires(Authority& authority)
{
    { authority.CurrentSettlementCaller() } noexcept -> std::same_as<std::optional<RecoveryStatusCaller>>;
};

// Authority is bound to the authenticated caller. The trusted owner
// selects the live pre-BEGIN observer or a pinned terminal signer for
// retained evidence. Both modes require the same exact spend and snapshot.
template<class Authority>
class MySqlRecoveryStatusOwner final
{
    static_assert(MySqlRecoveryStatusAccess<Authority>);
    using TerminalProof = std::variant<std::reference_wrapper<MySqlRecoveryFence>, PinnedEvidenceKey>;

public:
    MySqlRecoveryStatusOwner(Authority& authority, MySqlRecoveryFence& physicalFence,
        MySqlCustodyConnection::Connection observer, MySqlCustodyObserverSettings settings,
        ClearanceTransaction const& observerTransaction)
        : MySqlRecoveryStatusOwner(authority, TerminalProof{std::ref(physicalFence)}, std::move(observer),
            std::move(settings), observerTransaction) {}

    MySqlRecoveryStatusOwner(Authority& authority, PinnedEvidenceKey const& terminalKey,
        MySqlCustodyConnection::Connection observer, MySqlCustodyObserverSettings settings,
        ClearanceTransaction const& observerTransaction) requires MySqlRetainedTerminalStatusAccess<Authority>
        : MySqlRecoveryStatusOwner(authority, TerminalProof{terminalKey}, std::move(observer),
            std::move(settings), observerTransaction) {}

    [[nodiscard]] ReconciliationResult Inspect(GatewayRequest const& request, DurableApprovalLedger const& ledger,
        Purpose purpose, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys) noexcept
    {
        if (_used.test_and_set(std::memory_order_relaxed))
            return ReconciliationResult::ConflictingOrUnknown;
        CloseAfterUse close{_session};
        return TerminalSignerAllowed(reviewKey, keys) ? Observe(request, ledger, purpose, reviewKey, keys) :
            ReconciliationResult::ConflictingOrUnknown;
    }

    [[nodiscard]] ApprovalReconciliation Settle(SpentApproval const& spent, DurableApprovalLedger const& ledger,
        RecoverySettlementAuthority& authority, Purpose purpose, PinnedEvidenceKey const& reviewKey,
        AuthorityEvidenceKeys const& keys) noexcept requires MySqlSettlementStatusAccess<Authority>
    {
        using Result = ApprovalReconciliation;
        if (_used.test_and_set(std::memory_order_relaxed))
            return Result::Refused;
        CloseAfterUse close{_session};
        if (!TerminalSignerAllowed(reviewKey, keys) || spent.binding.purpose != purpose ||
            spent.lease.timeline != _fence.timeline)
            return Result::Refused;
        try
        {
            auto const caller = _authority.CurrentSettlementCaller();
            auto const bytes = EncodeSpentApproval(spent, keys.spentApproval.identity);
            auto const digest = bytes ? EvidenceDigest(*bytes) : std::nullopt;
            if (!caller || !digest)
                return Result::Refused;
            GatewayRequest const request{spent.binding.target, purpose, spent.binding.approval};
            RecoverySettlementTarget const target{*caller, request, _fence, *digest};
            auto const current = [&]() noexcept
            {
                return _authority.CurrentSettlementCaller() == caller && Authorized(request, _fence);
            };
            if (!current() || !authority.Acquire(target))
                return Result::Refused;

            auto const previous = ledger.Read(spent, keys.spentApproval.identity);
            if (previous == ApprovalSpendStatus::ExactStillHeld || previous == ApprovalSpendStatus::ExactSuccess)
                return current() && authority.Acquire(target) ? Result::AlreadyRecorded : Result::Refused;
            if (previous != ApprovalSpendStatus::ExactPendingSpend)
                return previous == ApprovalSpendStatus::Unknown ? Result::Unconfirmed : Result::Refused;

            auto const result = Observe(request, ledger, purpose, reviewKey, keys, &spent);
            _session.Abandon();
            if (result == ReconciliationResult::ConflictingOrUnknown || !current())
                return Result::Refused;
            auto const lease = authority.Acquire(target);
            if (!lease)
                return Result::Refused;
            return ledger.CommitSettlement(spent, keys.spentApproval.identity, result, *lease, current);
        }
        catch (...)
        {
            return Result::Unconfirmed;
        }
    }

private:
    struct CloseAfterUse
    {
        MySqlRecoveryStatusSession<Authority>& session;
        ~CloseAfterUse() { session.Abandon(); }
    };

    struct OwnedStatus
    {
        MySqlRecoveryStatusOwner& owner;
        SpentApproval const* exactSpend;

        std::optional<StartupFence> CurrentStatusFence() noexcept { return owner.CurrentStatusFence(); }

        std::optional<SignedStatusEvidence> ReadAuthorizedStatusEvidence(GatewayRequest const& request,
            StartupFence const& fence)
        {
            auto evidence = owner.ReadAuthorizedStatusEvidence(request, fence);
            if (evidence && exactSpend)
            {
                bool const matches = std::visit([&](auto const& bundle)
                {
                    return bundle.proof.spent == *exactSpend;
                }, *evidence);
                if (!matches)
                    return std::nullopt;
            }
            return evidence;
        }

        bool ConfirmStatusExecutionTerminated(SpentApproval const& spend, ReviewIssuer const& issuer,
            StartupFence const& fence)
        {
            return owner.ConfirmStatusExecutionTerminated(spend, issuer, fence);
        }

        std::optional<CustodyStatusSnapshot> ReadPrimaryStatusSnapshot(ReconciliationAttempt const& attempt,
            StartupFence const& fence)
        {
            return owner.ReadPrimaryStatusSnapshot(attempt, fence);
        }
    };

    [[nodiscard]] ReconciliationResult Observe(GatewayRequest const& request, DurableApprovalLedger const& ledger,
        Purpose purpose, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys,
        SpentApproval const* exactSpend = nullptr) noexcept
    {
        OwnedStatus access{*this, exactSpend};
        DurableRecoveryStatusSource source(access, ledger, _fence, purpose, reviewKey, keys);
        RecoveryStatusReader reader(source);
        return exactSpend ? reader.InspectSpent(*exactSpend) : reader.Inspect(request);
    }

    [[nodiscard]] bool TerminalSignerAllowed(PinnedEvidenceKey const& reviewKey,
        AuthorityEvidenceKeys const& keys) const noexcept
    {
        auto const* terminal = std::get_if<PinnedEvidenceKey>(&_terminalProof);
        return !terminal || TerminalSignerSeparated(*terminal, reviewKey, keys.spentApproval,
            keys.claimedIntent, keys.materializationWitness, keys.markerWitness, keys.legacyChildWitness);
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

    [[nodiscard]] bool ConfirmStatusExecutionTerminated(SpentApproval const& spent, ReviewIssuer const& spendIssuer,
        StartupFence const& fence)
    {
        if (!_request || !_observerConnection || !StatusEvidenceDetail::MatchesRequest(*_request, spent.binding) ||
            !Authorized(*_request, fence))
            return false;
        if (auto const live = std::get_if<std::reference_wrapper<MySqlRecoveryFence>>(&_terminalProof))
            return live->get().ConfirmTerminated(spent.lease, _primary, _observerConnection) &&
                Authorized(*_request, fence);
        if constexpr (MySqlRetainedTerminalStatusAccess<Authority>)
            return ConfirmRetainedTerminal(spent, spendIssuer, fence);
        return false;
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

    MySqlRecoveryStatusOwner(Authority& authority, TerminalProof terminalProof,
        MySqlCustodyConnection::Connection observer, MySqlCustodyObserverSettings settings,
        ClearanceTransaction const& observerTransaction)
        : _authority(authority), _terminalProof(std::move(terminalProof)), _fence(settings.fence),
        _primary{_fence.timeline, settings.serverUuid}, _observerConnection(settings.connectionId),
        _session(std::move(observer), std::move(settings), observerTransaction, authority) {}

    [[nodiscard]] bool ConfirmRetainedTerminal(SpentApproval const& spent, ReviewIssuer const& spendIssuer,
        StartupFence const& fence) requires MySqlRetainedTerminalStatusAccess<Authority>
    {
        auto const evidence = _authority.ReadRetainedTerminalEvidence(*_request, fence);
        if (!evidence || evidence->witness.physical.observerConnection == _observerConnection ||
            (_retainedDigest && *_retainedDigest != evidence->signature.digest) ||
            !VerifyTerminalRecoveryWitness(evidence->witness, evidence->signature,
                std::get<PinnedEvidenceKey>(_terminalProof), spent, spendIssuer, _primary, _authority.StatusTime()) ||
            !Authorized(*_request, fence))
            return false;
        _retainedDigest = evidence->signature.digest;
        return true;
    }

    [[nodiscard]] bool Authorized(GatewayRequest const& request, StartupFence const& fence) noexcept
    {
        return fence == _fence && CurrentStatusFence() == _fence &&
            _authority.AuthorizeRecoveryStatus(request, fence) && CurrentStatusFence() == _fence;
    }

    Authority& _authority;
    TerminalProof const _terminalProof;
    StartupFence const _fence;
    MySqlRecoveryPrimary const _primary;
    std::uint64_t const _observerConnection;
    MySqlRecoveryStatusSession<Authority> _session;
    std::optional<GatewayRequest> _request;
    std::optional<ClearanceDigest> _retainedDigest;
    std::atomic_flag _used{};
};
}
