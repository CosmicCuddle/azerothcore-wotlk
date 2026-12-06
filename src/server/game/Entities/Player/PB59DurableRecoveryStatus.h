#pragma once

#include "PB59AuthenticatedRecoveryStatus.h"
#include "PB59DurableApprovalLedger.h"
#include <atomic>
#include <variant>

namespace PB59::Custody::RecoveryProof
{
struct SignedRestartStatusEvidence
{
    PreSpentRestartReview proof;
    RestartEvidenceSignatures signatures;
};

struct SignedLegacyStatusEvidence
{
    PreSpentLegacyReview proof;
    LegacyEvidenceSignatures signatures;
};

using SignedStatusEvidence = std::variant<SignedRestartStatusEvidence, SignedLegacyStatusEvidence>;

template<class Owner>
concept DurableStatusOwner = requires(Owner& owner, GatewayRequest const& request, StartupFence const& fence,
    ReconciliationAttempt const& attempt, SpentApproval const& spent, ReviewIssuer const& spendIssuer)
{
    { owner.CurrentStatusFence() } noexcept -> std::same_as<std::optional<StartupFence>>;
    { owner.ReadAuthorizedStatusEvidence(request, fence) } -> std::same_as<std::optional<SignedStatusEvidence>>;
    { owner.ConfirmStatusExecutionTerminated(spent, spendIssuer, fence) } -> std::same_as<bool>;
    { owner.ReadPrimaryStatusSnapshot(attempt, fence) } -> std::same_as<std::optional<CustodyStatusSnapshot>>;
};

// One source per status request. The trusted owner authorizes the caller
// before releasing any evidence and keeps the topology fence, terminal
// observer and read-only primary snapshot under its control. The configured
// purpose and keys come from the owner, independently of the request.
template<DurableStatusOwner Owner>
class DurableRecoveryStatusSource final
{
public:
    DurableRecoveryStatusSource(Owner& owner, DurableApprovalLedger const& ledger, StartupFence const& fence,
        Purpose purpose, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys) noexcept
        : _owner(owner), _ledger(ledger), _fence(fence), _purpose(purpose), _reviewKey(reviewKey), _keys(keys) {}

    [[nodiscard]] std::optional<ReconciliationAttempt> ReadAuthenticatedAttempt(GatewayRequest const& request)
    {
        if (_used.test_and_set(std::memory_order_relaxed) || !request.target.Valid() ||
            request.target.scope != _fence.scope || request.purpose != _purpose ||
            !RestartGrantDetail::Nonzero(request.approval) || !_fence.token || !FenceCurrent())
            return std::nullopt;
        auto const signedEvidence = _owner.ReadAuthorizedStatusEvidence(request, _fence);
        if (!signedEvidence || !FenceCurrent())
            return std::nullopt;
        _attempt = std::visit([&](auto const& evidence) -> std::optional<ReconciliationAttempt>
        {
            auto attempt = AuthenticateRecoveryStatusAttempt(request, _reviewKey, _keys,
                evidence.proof, evidence.signatures);
            if (!attempt || attempt->execution.timeline != _fence.timeline || !FenceCurrent())
                return std::nullopt;
            auto const receipt = _ledger.Read(evidence.proof.spent, _keys.spentApproval.identity);
            if ((receipt != ApprovalSpendStatus::ExactPendingSpend && receipt != ApprovalSpendStatus::ExactSuccess &&
                receipt != ApprovalSpendStatus::ExactStillHeld) || !FenceCurrent())
                return std::nullopt;
            _spent = evidence.proof.spent;
            return attempt;
        }, *signedEvidence);
        return _attempt;
    }

    [[nodiscard]] bool ExecutionFencedAndTerminal(ReconciliationAttempt const& attempt)
    {
        return _attempt == attempt && _spent && FenceCurrent() &&
            _owner.ConfirmStatusExecutionTerminated(*_spent, _keys.spentApproval.identity, _fence) && FenceCurrent();
    }

    [[nodiscard]] std::optional<CustodyStatusSnapshot> ReadPrimarySnapshot(ReconciliationAttempt const& attempt)
    {
        if (_attempt != attempt || !FenceCurrent())
            return std::nullopt;
        auto snapshot = _owner.ReadPrimaryStatusSnapshot(attempt, _fence);
        return FenceCurrent() ? std::move(snapshot) : std::nullopt;
    }

private:
    [[nodiscard]] bool FenceCurrent() noexcept { return _owner.CurrentStatusFence() == _fence; }

    Owner& _owner;
    DurableApprovalLedger const& _ledger;
    StartupFence const _fence;
    Purpose const _purpose;
    PinnedEvidenceKey const _reviewKey;
    AuthorityEvidenceKeys const _keys;
    std::optional<ReconciliationAttempt> _attempt;
    std::optional<SpentApproval> _spent;
    std::atomic_flag _used{};
};
}
