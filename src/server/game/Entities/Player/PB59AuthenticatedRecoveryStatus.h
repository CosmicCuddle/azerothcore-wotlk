#pragma once

#include "PB59GatewayReconciliation.h"
#include "PB59SignedRecoveryEvidence.h"

namespace PB59::Custody::RecoveryProof
{
namespace StatusEvidenceDetail
{
inline bool MatchesRequest(GatewayRequest const& request, ApprovalBinding const& binding) noexcept
{
    return binding.target == request.target && binding.purpose == request.purpose &&
        binding.approval == request.approval;
}
}

// These checks authenticate historical evidence loaded from the independent
// authority store. A receipt can be inspected after expiry, but its spend
// must have happened within its signed validity window. The owner still
// authorizes the status caller and verifies the ledger and terminal fence.
[[nodiscard]] inline std::optional<ReconciliationAttempt> AuthenticateRecoveryStatusAttempt(
    GatewayRequest const& request, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys,
    PreSpentRestartReview const& proof, RestartEvidenceSignatures const& signatures)
{
    auto const& binding = proof.spent.binding;
    if (!StatusEvidenceDetail::MatchesRequest(request, binding) || !VerifyRestartEvidence(keys, proof, signatures))
        return std::nullopt;
    auto const& reviewed = proof.review;
    auto const& grant = proof.intent->grant;
    if (grant.original != reviewed.binding.original || grant.sealAllocator != reviewed.sealAllocator ||
        grant.sealed != reviewed.sealedCandidates || grant.journalDigest != reviewed.selectionDigest ||
        grant.planSerial != reviewed.planSerial)
        return std::nullopt;
    if (auto const& marker = binding.marker; marker &&
        (marker->sealAllocator != grant.sealAllocator || marker->selectionDigest != grant.journalDigest ||
            marker->markerApproval == binding.reviewDigest))
        return std::nullopt;
    auto const bytes = EncodeRestartReview(binding, reviewed, proof.issuer);
    if (!bytes || !VerifyEvidenceSignature(reviewKey, proof.issuer, *bytes, proof.signature, binding.reviewDigest))
        return std::nullopt;
    return ReconciliationAttempt{binding, grant.original, std::nullopt, grant, proof.spent.lease};
}

[[nodiscard]] inline std::optional<ReconciliationAttempt> AuthenticateRecoveryStatusAttempt(
    GatewayRequest const& request, PinnedEvidenceKey const& reviewKey, AuthorityEvidenceKeys const& keys,
    PreSpentLegacyReview const& proof, LegacyEvidenceSignatures const& signatures)
{
    auto const& binding = proof.spent.binding;
    if (!StatusEvidenceDetail::MatchesRequest(request, binding) || !VerifyLegacyEvidence(keys, proof, signatures) ||
        !LegacyGatewayDetail::MatchesChildReview(proof))
        return std::nullopt;
    auto const bytes = EncodeLegacyReview(binding, proof.review, proof.issuer);
    if (!bytes || !VerifyEvidenceSignature(reviewKey, proof.issuer, *bytes, proof.signature, binding.reviewDigest))
        return std::nullopt;
    auto const& reviewed = proof.review.binding;
    return ReconciliationAttempt{binding, reviewed.original, reviewed.recovery, std::nullopt, proof.spent.lease};
}
}
