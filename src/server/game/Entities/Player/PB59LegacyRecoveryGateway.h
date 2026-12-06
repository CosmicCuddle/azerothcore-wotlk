#pragma once

#include "PB59RestartRecoveryGateway.h"

namespace PB59::Custody::RecoveryProof
{
struct AcknowledgedLegacyChild
{
    RootIdentity target;
    InventoryReviewBinding::Child child;
    ClearanceDigest timeline;
    std::string inventoryBytes;
};

struct PreSpentLegacyReview
{
    SpentApproval spent;
    WholeInventoryReview review;
    ReviewIssuer issuer;
    std::string signature;
    std::optional<AcknowledgedLegacyChild> child;
};

[[nodiscard]] inline std::optional<std::string> EncodeLegacyReview(ApprovalBinding const& approval,
    WholeInventoryReview const& review, ReviewIssuer const& issuer)
{
    using namespace ReviewEncoding;
    using RestartGrantDetail::Nonzero;
    auto const& bound = review.binding;
    bool const recovered = approval.purpose == Purpose::ClearRecovered;
    if (!approval.Valid() || (!recovered && approval.purpose != Purpose::ClearUnchanged) ||
        approval.marker || !Nonzero(issuer.issuer) || !issuer.keyVersion ||
        bound.scope != approval.target.scope || bound.root != approval.target.root ||
        bound.operatorId != approval.operatorId || bound.digest != approval.reviewDigest ||
        bound.resolution != (recovered ? Resolution::VerifiedRecovered : Resolution::VerifiedUnchanged) ||
        bound.recovery.has_value() != recovered || bound.original.items.size() > MaximumMembers ||
        review.grants.size() > MaximumGrantCandidates)
        return std::nullopt;

    std::string bytes = "PB59 authenticated legacy clearance review";
    Append(bytes, std::uint32_t(1));
    Append(bytes, static_cast<std::uint8_t>(approval.purpose));
    Append(bytes, issuer.issuer);
    Append(bytes, issuer.keyVersion);
    Append(bytes, approval.approval);
    AppendScope(bytes, bound.scope, bound.root);
    Append(bytes, approval.operatorId);
    AppendOriginal(bytes, bound.original);
    if (auto const& child = bound.recovery)
    {
        if (child->root != bound.root || child->writes.items.size() > MaximumMembers)
            return std::nullopt;
        Append(bytes, child->attempt.generation);
        Append(bytes, child->attempt.ordinal);
        AppendOriginal(bytes, child->writes);
        Append(bytes, child->receiptSlot);
        Append(bytes, child->receiptSerial);
        Append(bytes, child->saveSequence);
    }

    auto grants = review.grants;
    std::ranges::sort(grants, {}, &ReviewedGrant::item);
    if (std::ranges::adjacent_find(grants, {}, &ReviewedGrant::item) != grants.end())
        return std::nullopt;
    Append(bytes, review.allocator);
    Append(bytes, static_cast<std::uint32_t>(grants.size()));
    for (auto const& grant : grants)
    {
        Append(bytes, grant.item);
        Append(bytes, static_cast<std::uint8_t>(grant.disposition));
    }
    if (!AppendInventory(bytes, review.expected))
        return std::nullopt;
    return bytes;
}

// The issuer independently authenticates an acknowledged child execution
// and full inventory for ClearRecovered, outside the custody-role login.
template<class Authority>
concept LegacyGatewayAuthority = requires(Authority& authority, GatewayRequest const& request,
    ExecutionLease const& execution, ReviewIssuer const& issuer, ClearanceDigest const& digest, std::string_view bytes)
{
    { authority.SpendLegacy(request, execution) } -> std::same_as<std::optional<PreSpentLegacyReview>>;
    { authority.VerifyReview(issuer, bytes, bytes, digest) } -> std::same_as<bool>;
    { authority.ConfirmTerminated(execution) } -> std::same_as<bool>;
};

namespace LegacyGatewayDetail
{
[[nodiscard]] inline bool MatchesChildReview(PreSpentLegacyReview const& proof)
{
    auto const& child = proof.child;
    auto const& spent = proof.spent;
    if (child.has_value() != (spent.binding.purpose == Purpose::ClearRecovered))
        return false;
    if (!child)
        return true;
    std::string reviewedInventory;
    return child->target == spent.binding.target && child->child == proof.review.binding.recovery &&
        child->timeline == spent.lease.timeline &&
        ReviewEncoding::AppendInventory(reviewedInventory, proof.review.expected) &&
        child->inventoryBytes == reviewedInventory;
}
}

namespace LegacyGatewayStatement
{
    // Search the exact root even when an artifact has a foreign epoch.
    inline constexpr std::array<std::string_view, 3> RestartArtifacts{
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_restart_marker "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 1 FOR SHARE)",
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_set "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 1 FOR SHARE)",
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_member "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT 1 FOR SHARE)"};
}

template<LegacyGatewayAuthority Authority, GatewayLease Lease>
class LegacyRecoveryGateway final
{
public:
    LegacyRecoveryGateway(Authority& authority, Lease& lease) noexcept : _authority(authority), _lease(lease) {}
    LegacyRecoveryGateway(LegacyRecoveryGateway const&) = delete;
    LegacyRecoveryGateway& operator=(LegacyRecoveryGateway const&) = delete;

    [[nodiscard]] GatewayResult Run(GatewayRequest const& request) noexcept
    {
        if (_used.exchange(true, std::memory_order_relaxed) || !_lease.TryClaimOwner())
            return GatewayResult::Refused;
        GatewayDetail::LeaseOwner close{_lease};
        if (!request.target.Valid() || !RestartGrantDetail::Nonzero(request.approval) ||
            (request.purpose != Purpose::ClearUnchanged && request.purpose != Purpose::ClearRecovered))
            return GatewayResult::Refused;
        try
        {
            auto execution = _lease.Attest(request.target, request.purpose);
            if (!execution || !execution->Valid())
                return GatewayResult::Refused;
            auto proof = _authority.SpendLegacy(request, *execution);
            if (!proof || !ValidHandoff(request, *execution, *proof))
                return GatewayResult::Refused;

            auto const& audit = proof->review.binding;
            ClearanceRequest apply{audit.scope, audit.root, View(audit.original), {},
                audit.operatorId, audit.resolution, audit.digest};
            if (auto const& child = audit.recovery)
                apply.recovery = ClearanceRecovery{child->attempt, {child->root, View(child->writes),
                    child->receiptSlot, child->receiptSerial, child->saveSequence}};
            Session session(_lease, *execution, *proof);
            WholeInventoryClearance clear(session, audit.scope);
            auto const outcome = clear.Clear(apply);
            return outcome == ClearanceStatus::ClearedDurably && _authority.ConfirmTerminated(*execution)
                ? GatewayResult::ClearedDurably : GatewayResult::Unconfirmed;
        }
        catch (...)
        {
            return GatewayResult::Unconfirmed;
        }
    }

private:
    static ItemWriteEvidence View(ReviewedItemWrite const& review) noexcept
    {
        return {review.owner, review.ownerIncarnation, review.sessionIncarnation, review.ticket,
            review.stampSession, review.stampRevision, review.items};
    }

    [[nodiscard]] bool ValidHandoff(GatewayRequest const& requested, ExecutionLease const& execution,
        PreSpentLegacyReview const& proof)
    {
        auto const& binding = proof.spent.binding;
        if (binding.target != requested.target || binding.purpose != requested.purpose ||
            binding.approval != requested.approval || _lease.Operator() != binding.operatorId ||
            !MatchesSpentApproval(binding, execution, _lease.Now(), std::nullopt, proof.spent) ||
            proof.signature.empty() || proof.signature.size() > 512 || !LegacyGatewayDetail::MatchesChildReview(proof))
            return false;
        auto bytes = EncodeLegacyReview(binding, proof.review, proof.issuer);
        return bytes && _authority.VerifyReview(proof.issuer, *bytes, proof.signature, binding.reviewDigest);
    }

    class Session final : public GatewayDetail::LeaseSession<Lease>
    {
        using Base = GatewayDetail::LeaseSession<Lease>;
        using Base::_lease;
        using Base::ExactRoot;

    public:
        using Base::CurrentTransaction;

        Session(Lease& lease, ExecutionLease const& execution, PreSpentLegacyReview const& proof) noexcept
            : Base(lease, execution, proof.spent), _proof(proof) {}

        std::optional<WholeInventoryReview> ReadAuthenticatedReview(ClearanceTransaction const& tx,
            InventoryReviewBinding const& binding)
        {
            if (std::exchange(_reviewUsed, true) || !ExactRoot(tx, binding.scope, binding.root) ||
                binding != _proof.review.binding || !NoRestartArtifacts(tx, binding))
                return std::nullopt;
            _provenanceChecked = true;
            return _proof.review;
        }

        std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& tx, std::uint32_t owner,
            std::span<std::uint32_t const> keys)
        {
            return _provenanceChecked && CurrentTransaction() == tx
                ? _lease.ReadInventory(tx, owner, keys) : std::nullopt;
        }

        std::optional<std::uint64_t> Execute(ClearanceTransaction const& tx, std::string_view sql,
            std::span<ClearanceParameter const> params) noexcept
        {
            return _provenanceChecked && CurrentTransaction() == tx ? _lease.Execute(tx, sql, params) : std::nullopt;
        }

        bool CommitDurably(ClearanceTransaction const& tx) noexcept
        {
            return _provenanceChecked && this->CommitOwned(tx);
        }

    private:
        bool NoRestartArtifacts(ClearanceTransaction const& tx, InventoryReviewBinding const& binding) noexcept
        {
            std::array const parameters{ClearanceParameter(binding.scope.installation),
                ClearanceParameter(binding.scope.realm), ClearanceParameter(binding.root.generation),
                ClearanceParameter(binding.root.ordinal)};
            for (auto sql : LegacyGatewayStatement::RestartArtifacts)
                if (this->ReadInteger(tx, sql, parameters) != 0)
                    return false;
            return CurrentTransaction() == tx;
        }

        PreSpentLegacyReview const& _proof;
        bool _reviewUsed = false, _provenanceChecked = false;
    };

    Authority& _authority;
    Lease& _lease;
    std::atomic<bool> _used{false};
};

// The private provider shares the one-use store across both purpose families.
// The private backend supplies the same custody gate for either family.
template<class Authority, class Lease>
    requires RestartGatewayAuthority<Authority> && LegacyGatewayAuthority<Authority> &&
        RestartGatewayLease<Lease>
class RecoveryGateway final
{
public:
    RecoveryGateway(Authority& authority, Lease& lease) noexcept : _authority(authority), _lease(lease) {}
    RecoveryGateway(RecoveryGateway const&) = delete;
    RecoveryGateway& operator=(RecoveryGateway const&) = delete;

    [[nodiscard]] GatewayResult Run(GatewayRequest const& request) noexcept
    {
        if (_used.exchange(true, std::memory_order_relaxed))
            return GatewayResult::Refused;
        if (request.purpose == Purpose::ClearUnchanged || request.purpose == Purpose::ClearRecovered)
        {
            LegacyRecoveryGateway legacy(_authority, _lease);
            return legacy.Run(request);
        }
        RestartRecoveryGateway restart(_authority, _lease);
        return restart.Run(request);
    }

private:
    Authority& _authority;
    Lease& _lease;
    std::atomic<bool> _used{false};
};
}
