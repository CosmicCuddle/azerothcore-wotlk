#pragma once

#include "PB59RestartReviewEncoding.h"
#include <atomic>

namespace PB59::Custody::RecoveryProof
{
struct GatewayRequest
{
    RootIdentity target;
    Purpose purpose;
    ClearanceDigest approval;

    bool operator==(GatewayRequest const&) const = default;
};

enum class GatewayResult { Refused, Unconfirmed, RecordedDurably, ClearedDurably };

struct AcknowledgedMarker
{
    RecordedRestartGrantMarker marker;
    ClearanceDigest approval, timeline;
};

struct PreSpentRestartReview
{
    SpentApproval spent;
    ReviewedRestartGrant review;
    ReviewIssuer issuer;
    std::string signature;
    std::optional<ClaimedIntent> intent;
    std::optional<CommitWitness> witness;
    std::optional<AcknowledgedMarker> prior;
};

// This interface belongs to the gateway, never the request caller. Spend
// atomically consumes a globally one-use identifier, persists the spend
// independently, and authenticates the typed intent/witness/prior-marker
// records. A restart clearance spend requires the exact prior marker's
// successful disposition in the same ledger transaction as the spend.
// VerifyReview authenticates the exact encoding against an
// authorized issuer/key and checks the expected SHA-256 audit digest.
// ConfirmTerminated independently proves the owned execution is fenced
// and terminal. PublishMarker follows definitive commit and this proof.
template<class Authority>
concept RestartGatewayAuthority = requires(Authority& authority, GatewayRequest const& request,
    ExecutionLease const& execution, ReviewIssuer const& issuer, ClearanceDigest const& digest,
    AcknowledgedMarker const& marker, std::string_view bytes)
{
    { authority.Spend(request, execution) } -> std::same_as<std::optional<PreSpentRestartReview>>;
    { authority.VerifyReview(issuer, bytes, bytes, digest) } -> std::same_as<bool>;
    { authority.ConfirmTerminated(execution) } -> std::same_as<bool>;
    { authority.PublishMarker(marker) } -> std::same_as<bool>;
};

// The private lease backend chooses the dedicated role for the purpose. It
// claims one owner for the physical connection for its entire lifetime,
// attests it before BEGIN and derives the live
// identity, principal and time locally. Its locked journal read recomputes
// the canonical digest of the stored bytes. No authority-store call belongs
// in this backend while the transaction is open. Abandon idempotently
// closes without committing; CommitDurably closes the lease on every outcome.
template<class Lease>
concept GatewayLease = requires(Lease& lease, RootIdentity const& target, Purpose purpose,
    ClearanceTransaction const& transaction, std::uint32_t owner, std::span<std::uint32_t const> keys,
    std::string_view sql, std::span<ClearanceParameter const> parameters)
{
    { lease.TryClaimOwner() } noexcept -> std::same_as<bool>;
    { lease.Attest(target, purpose) } noexcept -> std::same_as<std::optional<ExecutionLease>>;
    { lease.CurrentExecution() } noexcept -> std::same_as<std::optional<ExecutionLease>>;
    { lease.Operator() } noexcept -> std::same_as<std::optional<std::string_view>>;
    { lease.Now() } noexcept -> std::same_as<std::uint64_t>;
    { lease.Open(target.scope) } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { lease.ReadInventory(transaction, owner, keys) } -> std::same_as<std::optional<WholeInventoryObservation>>;
    { lease.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { lease.Execute(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { lease.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { lease.Abandon() } noexcept -> std::same_as<void>;
};

template<class Lease>
concept RestartGatewayLease = GatewayLease<Lease> && requires(Lease& lease, RootIdentity const& target,
    ClearanceTransaction const& transaction)
{
    { lease.ReadLockedRestartMarker(transaction, target.scope, target.root) }
        -> std::same_as<std::optional<RecordedRestartGrantMarker>>;
    { lease.ReadLockedGrantSelection(transaction, target.scope, target.root) }
        -> std::same_as<std::optional<CommittedGrantSelection>>;
};

namespace GatewayDetail
{
template<GatewayLease Lease>
struct LeaseOwner
{
    Lease& lease;
    ~LeaseOwner() { lease.Abandon(); }
};

template<GatewayLease Lease>
class LeaseSession
{
public:
    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        if (scope != _spent.binding.target.scope || !Current())
            return std::nullopt;
        auto opened = _lease.Open(scope);
        return opened == _execution.transaction && Current() ? opened : std::nullopt;
    }

    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        return Current() ? std::optional(_execution.transaction) : std::nullopt;
    }

    std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& tx, std::string_view sql,
        std::span<ClearanceParameter const> params) noexcept
    {
        return CurrentTransaction() == tx ? _lease.ReadInteger(tx, sql, params) : std::nullopt;
    }

    void Abandon() noexcept { _lease.Abandon(); }

protected:
    LeaseSession(Lease& lease, ExecutionLease const& execution, SpentApproval const& spent) noexcept
        : _lease(lease), _execution(execution), _spent(spent) {}

    bool Current() noexcept
    {
        auto const now = _lease.Now();
        return _lease.CurrentExecution() == _execution && _lease.Operator() == _spent.binding.operatorId &&
            _spent.spentAt <= now && now < _spent.expiresAt;
    }

    bool ExactRoot(ClearanceTransaction const& tx, StoreScope const& scope, Attempt root) noexcept
    {
        return CurrentTransaction() == tx && _spent.binding.target == RootIdentity{scope, root};
    }

    bool CommitOwned(ClearanceTransaction const& tx) noexcept
    {
        return CurrentTransaction() == tx && _lease.CommitDurably(tx) && !_lease.CurrentExecution();
    }

    Lease& _lease;
    ExecutionLease const& _execution;
    SpentApproval const& _spent;
};
}

template<RestartGatewayAuthority Authority, RestartGatewayLease Lease>
class RestartRecoveryGateway final
{
public:
    RestartRecoveryGateway(Authority& authority, Lease& lease) noexcept : _authority(authority), _lease(lease) {}
    RestartRecoveryGateway(RestartRecoveryGateway const&) = delete;
    RestartRecoveryGateway& operator=(RestartRecoveryGateway const&) = delete;

    [[nodiscard]] GatewayResult Run(GatewayRequest const& request) noexcept
    {
        if (_used.exchange(true, std::memory_order_relaxed) || !_lease.TryClaimOwner())
            return GatewayResult::Refused;
        GatewayDetail::LeaseOwner close{_lease};
        if (!request.target.Valid() || !RestartGrantDetail::Nonzero(request.approval) ||
            (request.purpose != Purpose::RecordRestartMarker && request.purpose != Purpose::ClearRestart))
            return GatewayResult::Refused;
        try
        {
            auto execution = _lease.Attest(request.target, request.purpose);
            if (!execution || !execution->Valid())
                return GatewayResult::Refused;

            auto preSpent = _authority.Spend(request, *execution);
            if (!preSpent || !ValidHandoff(request, *execution, *preSpent))
                return GatewayResult::Refused;
            Session session(_lease, *execution, *preSpent);
            auto const& binding = preSpent->spent.binding;
            auto const& target = binding.target;
            if (request.purpose == Purpose::ClearRestart)
            {
                RestartGrantClearance clear(session);
                auto const outcome = clear.Clear({target.scope, target.root, binding.reviewDigest});
                return outcome == ClearanceStatus::ClearedDurably && _authority.ConfirmTerminated(*execution)
                    ? GatewayResult::ClearedDurably : GatewayResult::Unconfirmed;
            }

            RecordedRestartGrantMarker const expected{target.scope, target.root, preSpent->review.sealAllocator,
                preSpent->review.selectionDigest, binding.reviewDigest, binding.operatorId};
            RestartGrantMarker marker(session);
            auto const outcome = marker.Record({target.scope, target.root, binding.reviewDigest});
            if (outcome != RestartGrantMarkerStatus::RecordedDurably || !_authority.ConfirmTerminated(*execution) ||
                !_authority.PublishMarker({expected, binding.approval, execution->timeline}))
                return GatewayResult::Unconfirmed;
            return GatewayResult::RecordedDurably;
        }
        catch (...)
        {
            return GatewayResult::Unconfirmed;
        }
    }

private:
    [[nodiscard]] bool ValidHandoff(GatewayRequest const& requested, ExecutionLease const& execution,
        PreSpentRestartReview const& proof)
    {
        auto const& binding = proof.spent.binding;
        if (binding.target != requested.target || binding.purpose != requested.purpose ||
            binding.approval != requested.approval || _lease.Operator() != binding.operatorId ||
            !MatchesSpentApproval(binding, execution, _lease.Now(), binding.marker, proof.spent) ||
            proof.signature.empty() || proof.signature.size() > 512 || !proof.intent || !proof.witness)
            return false;
        if (binding.marker)
        {
            auto const& marker = *binding.marker;
            if (!proof.prior || proof.prior->marker != marker || proof.prior->timeline != execution.timeline ||
                !RestartGrantDetail::Nonzero(proof.prior->approval) || proof.prior->approval == requested.approval ||
                marker.markerApproval == binding.reviewDigest)
                return false;
        }
        auto bytes = EncodeRestartReview(binding, proof.review, proof.issuer);
        return bytes && _authority.VerifyReview(proof.issuer, *bytes, proof.signature, binding.reviewDigest);
    }

    class Session final : public GatewayDetail::LeaseSession<Lease>
    {
        using Base = GatewayDetail::LeaseSession<Lease>;
        using Base::_execution;
        using Base::_lease;
        using Base::Current;
        using Base::ExactRoot;

    public:
        using Base::CurrentTransaction;

        Session(Lease& lease, ExecutionLease const& execution, PreSpentRestartReview const& proof) noexcept
            : Base(lease, execution, proof.spent), _proof(proof) {}

        std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& tx) noexcept
        {
            return CurrentTransaction() == tx ? _lease.Operator() : std::nullopt;
        }

        std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& tx) noexcept
        {
            return CurrentRecoveryOperator(tx);
        }

        std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& tx,
            RestartGrantMarkerRequest const& request)
        {
            if (!TakeReview(tx, request, Purpose::RecordRestartMarker))
                return std::nullopt;
            return _proof.review;
        }

        std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(ClearanceTransaction const& tx,
            RestartGrantClearanceRequest const& request)
        {
            if (!TakeReview(tx, request, Purpose::ClearRestart) || !_proof.spent.binding.marker)
                return std::nullopt;
            return ReviewedRestartGrantClearance{_proof.review, *_proof.spent.binding.marker};
        }

        std::optional<RecordedRestartGrantMarker> ReadLockedRestartMarker(ClearanceTransaction const& tx,
            StoreScope const& scope, Attempt root)
        {
            if (!ExactRoot(tx, scope, root))
                return std::nullopt;
            return _lease.ReadLockedRestartMarker(tx, scope, root);
        }

        std::optional<CommittedGrantSelection> ReadLockedGrantSelection(ClearanceTransaction const& tx,
            StoreScope const& scope, Attempt root)
        {
            if (!ExactRoot(tx, scope, root))
                return std::nullopt;
            auto selected = _lease.ReadLockedGrantSelection(tx, scope, root);
            if (!selected || !Current() || selected->scope != scope || selected->root != root ||
                selected->rows.links.size() > MaximumGrantCandidates)
                return std::nullopt;

            Materialization observed{{scope, root}, _proof.review.binding.original, selected->sealAllocator,
                _proof.review.sealedCandidates, {}, selected->digest, selected->planSerial};
            for (auto const& link : selected->rows.links)
                observed.selected.push_back(link.item);
            auto const& prior = _proof.spent.binding.marker;
            if ((prior && (prior->sealAllocator != observed.sealAllocator ||
                    prior->selectionDigest != observed.journalDigest)) ||
                !MatchesMaterialization(observed, _execution.timeline, _lease.Now(), _proof.intent, _proof.witness))
                return std::nullopt;
            _journalVerified = true;
            return selected;
        }

        std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& tx, std::uint32_t owner,
            std::span<std::uint32_t const> keys)
        {
            return _journalVerified && CurrentTransaction() == tx
                ? _lease.ReadInventory(tx, owner, keys) : std::nullopt;
        }

        std::optional<std::uint64_t> Execute(ClearanceTransaction const& tx, std::string_view sql,
            std::span<ClearanceParameter const> params) noexcept
        {
            return _journalVerified && CurrentTransaction() == tx ? _lease.Execute(tx, sql, params) : std::nullopt;
        }

        bool CommitDurably(ClearanceTransaction const& tx) noexcept
        {
            return _journalVerified && this->CommitOwned(tx);
        }

    private:
        template<class Request>
        bool TakeReview(ClearanceTransaction const& tx, Request const& request, Purpose purpose) noexcept
        {
            auto const& approval = _proof.spent.binding;
            return !std::exchange(_reviewUsed, true) && ExactRoot(tx, request.scope, request.root) &&
                approval.purpose == purpose && request.approval == approval.reviewDigest;
        }

        PreSpentRestartReview const& _proof;
        bool _journalVerified = false, _reviewUsed = false;
    };

    Authority& _authority;
    Lease& _lease;
    std::atomic<bool> _used{false};
};
}
