#pragma once

#include "PB59LegacyRecoveryGateway.h"
#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <openssl/sha.h>

namespace PB59::Custody::RecoveryProof
{
struct PinnedEvidenceKey
{
    ReviewIssuer identity;
    std::array<std::uint8_t, 32> publicKey;
};

[[nodiscard]] inline std::optional<ClearanceDigest> EvidenceDigest(std::string_view bytes) noexcept
{
    ClearanceDigest digest{};
    static_assert(digest.size() == SHA256_DIGEST_LENGTH);
    if (bytes.empty() || !SHA256(reinterpret_cast<unsigned char const*>(bytes.data()), bytes.size(), digest.data()))
        return std::nullopt;
    return digest;
}

// The authority selects this key from external trusted configuration for
// the record kind and purpose. An envelope can never nominate a raw key.
[[nodiscard]] inline bool VerifyEvidenceSignature(PinnedEvidenceKey const& pinned, ReviewIssuer const& presented,
    std::string_view bytes, std::string_view signature, ClearanceDigest const& digest) noexcept
{
    using RestartGrantDetail::Nonzero;
    if (!Nonzero(pinned.publicKey) || !Nonzero(presented.issuer) || !presented.keyVersion ||
        pinned.identity.issuer != presented.issuer || pinned.identity.keyVersion != presented.keyVersion ||
        signature.size() != 64 || EvidenceDigest(bytes) != digest)
        return false;

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pinned.publicKey.data(), pinned.publicKey.size()),
        EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    return key && context && EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
        EVP_DigestVerify(context.get(), reinterpret_cast<unsigned char const*>(signature.data()), signature.size(),
            reinterpret_cast<unsigned char const*>(bytes.data()), bytes.size()) == 1;
}

namespace EvidenceEncoding
{
using namespace ReviewEncoding;
using RestartGrantDetail::Nonzero;

inline constexpr std::string_view SpentApprovalDomain = "PB59 authority spent approval";
inline constexpr int SpentApprovalPurposePosition =
    static_cast<int>(SpentApprovalDomain.size() + sizeof(std::uint32_t) + ClearanceDigest{}.size() +
        sizeof(ReviewIssuer::keyVersion) + 1); // SQLite substring positions start at one.
inline constexpr int SpentApprovalScopeSize = static_cast<int>(sizeof(StoreScope::installation) +
    sizeof(StoreScope::realm) + RestoreEpoch{}.size() + sizeof(Attempt::generation) + sizeof(Attempt::ordinal));

inline std::optional<std::string> Start(std::string_view domain, ReviewIssuer const& issuer)
{
    if (!Nonzero(issuer.issuer) || !issuer.keyVersion)
        return std::nullopt;
    std::string bytes(domain);
    Append(bytes, std::uint32_t(1));
    Append(bytes, issuer.issuer);
    Append(bytes, issuer.keyVersion);
    return bytes;
}

inline void AppendGrant(std::string& bytes, Materialization const& grant)
{
    AppendScope(bytes, grant.target.scope, grant.target.root);
    AppendOriginal(bytes, grant.original);
    Append(bytes, grant.sealAllocator);
    AppendItems(bytes, grant.sealed);
    AppendItems(bytes, grant.selected);
    Append(bytes, grant.journalDigest);
    Append(bytes, grant.planSerial);
}

inline void AppendMarker(std::string& bytes, RecordedRestartGrantMarker const& marker)
{
    AppendScope(bytes, marker.scope, marker.root);
    Append(bytes, marker.sealAllocator);
    Append(bytes, marker.selectionDigest);
    Append(bytes, marker.markerApproval);
    Append(bytes, marker.operatorId);
}

inline void AppendExecution(std::string& bytes, ExecutionLease const& execution)
{
    Append(bytes, execution.transaction.allocator);
    Append(bytes, execution.transaction.connection);
    Append(bytes, execution.transaction.serial);
    Append(bytes, execution.executor);
    Append(bytes, execution.timeline);
}

inline bool ValidMarker(RecordedRestartGrantMarker const& marker) noexcept
{
    return RootIdentity{marker.scope, marker.root}.Valid() && Nonzero(marker.markerApproval) &&
        Nonzero(marker.selectionDigest) && Nonzero(marker.sealAllocator) &&
        !marker.operatorId.empty() && marker.operatorId.size() <= 128 &&
        marker.operatorId.find('\0') == std::string::npos;
}
}

[[nodiscard]] inline std::optional<std::string> EncodeClaimedIntent(ClaimedIntent const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start("PB59 authority materialization intent", issuer);
    if (!bytes || !record.grant.Valid() || !Nonzero(record.intentId) || !Nonzero(record.executionId) ||
        !Nonzero(record.timeline) || !record.issuedAt || record.issuedAt > record.claimedAt ||
        record.claimedAt >= record.expiresAt)
        return std::nullopt;
    AppendGrant(*bytes, record.grant);
    Append(*bytes, record.intentId);
    Append(*bytes, record.executionId);
    Append(*bytes, record.timeline);
    Append(*bytes, record.issuedAt);
    Append(*bytes, record.claimedAt);
    Append(*bytes, record.expiresAt);
    return bytes;
}

[[nodiscard]] inline std::optional<std::string> EncodeCommitWitness(CommitWitness const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start("PB59 authority acknowledged materialization", issuer);
    if (!bytes || !record.grant.Valid() || !Nonzero(record.intentId) || !Nonzero(record.executionId) ||
        !Nonzero(record.timeline) || record.outcome != CommitOutcome::Acknowledged || !record.observedAt)
        return std::nullopt;
    AppendGrant(*bytes, record.grant);
    Append(*bytes, record.intentId);
    Append(*bytes, record.executionId);
    Append(*bytes, record.timeline);
    Append(*bytes, record.observedAt);
    return bytes;
}

[[nodiscard]] inline std::optional<std::string> EncodeSpentApproval(SpentApproval const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start(SpentApprovalDomain, issuer);
    auto const& approved = record.binding;
    if (!bytes || !approved.Valid() || !record.lease.Valid() ||
        approved.marker.has_value() != (approved.purpose == Purpose::ClearRestart) ||
        !record.issuedAt || record.issuedAt > record.spentAt || record.spentAt >= record.expiresAt)
        return std::nullopt;
    Append(*bytes, static_cast<std::uint8_t>(approved.purpose));
    AppendScope(*bytes, approved.target.scope, approved.target.root);
    Append(*bytes, approved.operatorId);
    Append(*bytes, approved.approval);
    Append(*bytes, approved.reviewDigest);
    if (approved.marker)
    {
        auto const& marker = *approved.marker;
        if (!ValidMarker(marker) || RootIdentity{marker.scope, marker.root} != approved.target ||
            marker.markerApproval == approved.approval)
            return std::nullopt;
        AppendMarker(*bytes, marker);
    }
    AppendExecution(*bytes, record.lease);
    Append(*bytes, record.issuedAt);
    Append(*bytes, record.spentAt);
    Append(*bytes, record.expiresAt);
    return bytes;
}

[[nodiscard]] inline std::optional<std::string> EncodeMarkerWitness(AcknowledgedMarker const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start("PB59 authority acknowledged restart marker", issuer);
    auto const& marker = record.marker;
    if (!bytes || !ValidMarker(marker) || !Nonzero(record.approval) || !Nonzero(record.timeline))
        return std::nullopt;
    AppendMarker(*bytes, marker);
    Append(*bytes, record.approval);
    Append(*bytes, record.timeline);
    return bytes;
}

[[nodiscard]] inline std::optional<std::string> EncodeLegacyChildWitness(AcknowledgedLegacyChild const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start("PB59 authority acknowledged legacy child", issuer);
    auto const& child = record.child;
    auto const& saved = child.writes;
    ItemWriteEvidence const writes{saved.owner, saved.ownerIncarnation, saved.sessionIncarnation,
        saved.ticket, saved.stampSession, saved.stampRevision, saved.items};
    if (!bytes || !record.target.Valid() || child.root != record.target.root ||
        child.attempt.generation != child.root.generation || child.attempt.ordinal <= child.root.ordinal ||
        !writes.Valid() || child.receiptSlot >= 256 || !child.receiptSerial ||
        !child.saveSequence || !Nonzero(record.timeline) || record.inventoryBytes.empty() ||
        record.inventoryBytes.size() > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    AppendScope(*bytes, record.target.scope, record.target.root);
    Append(*bytes, child.attempt.generation);
    Append(*bytes, child.attempt.ordinal);
    AppendOriginal(*bytes, child.writes);
    Append(*bytes, child.receiptSlot);
    Append(*bytes, child.receiptSerial);
    Append(*bytes, child.saveSequence);
    Append(*bytes, record.timeline);
    Append(*bytes, record.inventoryBytes);
    return bytes;
}

struct AuthorityEvidenceSignature
{
    ReviewIssuer issuer;
    std::string bytes;
    ClearanceDigest digest;
};

// These keys belong to the provider's trusted configuration. A received
// issuer identifies the claimed signing key but cannot select its role.
struct AuthorityEvidenceKeys
{
    PinnedEvidenceKey spentApproval;
    PinnedEvidenceKey claimedIntent;
    PinnedEvidenceKey materializationWitness;
    PinnedEvidenceKey markerWitness;
    PinnedEvidenceKey legacyChildWitness;
};

struct RestartEvidenceSignatures
{
    AuthorityEvidenceSignature spentApproval;
    AuthorityEvidenceSignature claimedIntent;
    AuthorityEvidenceSignature materializationWitness;
    std::optional<AuthorityEvidenceSignature> markerWitness;
};

struct SignedRestartRecoveryEvidence
{
    PreSpentRestartReview proof;
    RestartEvidenceSignatures signatures;
};

struct LegacyEvidenceSignatures
{
    AuthorityEvidenceSignature spentApproval;
    std::optional<AuthorityEvidenceSignature> childWitness;
};

namespace EvidenceEncoding
{
template<class Record>
bool VerifyRecord(PinnedEvidenceKey const& key, Record const& record, AuthorityEvidenceSignature const& signature,
    std::optional<std::string> (*encode)(Record const&, ReviewIssuer const&))
{
    auto const bytes = encode(record, signature.issuer);
    return bytes && VerifyEvidenceSignature(key, signature.issuer, *bytes, signature.bytes, signature.digest);
}
}

// Providers authenticate a coherent bundle before returning it from Spend.
// The gateway still checks the separate review, live lease and locked state.
[[nodiscard]] inline bool VerifyRestartEvidence(AuthorityEvidenceKeys const& keys,
    PreSpentRestartReview const& proof, RestartEvidenceSignatures const& signatures)
{
    using EvidenceEncoding::VerifyRecord;
    auto const& binding = proof.spent.binding;
    auto const purpose = binding.purpose;
    if (purpose != Purpose::RecordRestartMarker && purpose != Purpose::ClearRestart)
        return false;
    bool const needsMarker = purpose == Purpose::ClearRestart;
    if (!proof.intent || proof.intent->grant.target != binding.target ||
        !MatchesMaterialization(proof.intent->grant, proof.spent.lease.timeline, proof.spent.spentAt,
            proof.intent, proof.witness) ||
        proof.prior.has_value() != needsMarker || signatures.markerWitness.has_value() != needsMarker)
        return false;
    if (proof.prior && (proof.prior->marker != binding.marker ||
        proof.prior->timeline != proof.spent.lease.timeline || proof.prior->approval == binding.approval))
        return false;
    return VerifyRecord(keys.spentApproval, proof.spent, signatures.spentApproval, EncodeSpentApproval) &&
        VerifyRecord(keys.claimedIntent, *proof.intent, signatures.claimedIntent, EncodeClaimedIntent) &&
        VerifyRecord(keys.materializationWitness, *proof.witness, signatures.materializationWitness,
            EncodeCommitWitness) &&
        (!needsMarker ||
            VerifyRecord(keys.markerWitness, *proof.prior, *signatures.markerWitness, EncodeMarkerWitness));
}

[[nodiscard]] inline bool VerifyLegacyEvidence(AuthorityEvidenceKeys const& keys,
    PreSpentLegacyReview const& proof, LegacyEvidenceSignatures const& signatures)
{
    using EvidenceEncoding::VerifyRecord;
    auto const& binding = proof.spent.binding;
    auto const purpose = binding.purpose;
    if (purpose != Purpose::ClearUnchanged && purpose != Purpose::ClearRecovered)
        return false;
    bool const needsChild = purpose == Purpose::ClearRecovered;
    if (proof.child.has_value() != needsChild || signatures.childWitness.has_value() != needsChild)
        return false;
    if (proof.child &&
        (proof.child->target != binding.target || proof.child->timeline != proof.spent.lease.timeline))
        return false;
    return VerifyRecord(keys.spentApproval, proof.spent, signatures.spentApproval, EncodeSpentApproval) &&
        (!needsChild || VerifyRecord(keys.legacyChildWitness, *proof.child, *signatures.childWitness,
            EncodeLegacyChildWitness));
}
}
