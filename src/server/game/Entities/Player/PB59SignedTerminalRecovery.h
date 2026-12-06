#pragma once

#include "PB59PhysicalRecoveryIdentity.h"
#include "PB59SignedRecoveryEvidence.h"

namespace PB59::Custody::RecoveryProof
{
struct TerminalRecoveryWitness
{
    PhysicalRecoveryIdentity physical;
    ClearanceDigest spendDigest;
    std::uint64_t observedAt;
};

struct SignedTerminalRecoveryEvidence
{
    TerminalRecoveryWitness witness;
    AuthorityEvidenceSignature signature;
};

[[nodiscard]] inline std::optional<std::string> EncodeTerminalRecoveryWitness(TerminalRecoveryWitness const& record,
    ReviewIssuer const& issuer)
{
    using namespace EvidenceEncoding;
    auto bytes = Start("PB59 authority fenced worker termination", issuer);
    if (!bytes || !record.physical.Valid() || !Nonzero(record.spendDigest) || !record.observedAt)
        return std::nullopt;
    auto const& physical = record.physical;
    AppendExecution(*bytes, physical.execution);
    Append(*bytes, physical.primary.serverUuid);
    Append(*bytes, physical.workerThread);
    Append(*bytes, physical.observerConnection);
    Append(*bytes, physical.observerThread);
    Append(*bytes, record.spendDigest);
    Append(*bytes, record.observedAt);
    return bytes;
}

// The attester obtains the physical identity from the pre-BEGIN observer's
// positive absence check. This binds it to the complete historical receipt.
[[nodiscard]] inline std::optional<TerminalRecoveryWitness> BindTerminalRecoveryWitness(
    PhysicalRecoveryIdentity const& observed, SpentApproval const& spend, ReviewIssuer const& spendIssuer,
    std::uint64_t observedAt)
{
    if (!observed.Valid() || observed.execution != spend.lease || observedAt < spend.spentAt)
        return std::nullopt;
    auto const bytes = EncodeSpentApproval(spend, spendIssuer);
    auto const digest = bytes ? EvidenceDigest(*bytes) : std::nullopt;
    if (!digest)
        return std::nullopt;
    return TerminalRecoveryWitness{observed, *digest, observedAt};
}

// The caller already checked the exact durable receipt and holds the
// topology fence. A witness proves the past observation on its original
// primary and timeline. It grants no authority to settle or release custody.
[[nodiscard]] inline bool VerifyTerminalRecoveryWitness(TerminalRecoveryWitness const& witness,
    AuthorityEvidenceSignature const& signature, PinnedEvidenceKey const& terminalKey,
    SpentApproval const& spend, ReviewIssuer const& spendIssuer, MySqlRecoveryPrimary const& currentPrimary,
    std::uint64_t inspectedAt)
{
    if (witness.physical.primary != currentPrimary || witness.observedAt > inspectedAt)
        return false;
    auto const expected = BindTerminalRecoveryWitness(witness.physical, spend, spendIssuer, witness.observedAt);
    return expected && expected->spendDigest == witness.spendDigest &&
        EvidenceEncoding::VerifyRecord(terminalKey, witness, signature, EncodeTerminalRecoveryWitness);
}
}
