#include "PB59AuthenticatedRecoveryStatus.h"
#include "PB59SignedTerminalRecovery.h"
#include "fixtures/PB59Ed25519Fixture.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

constexpr ReviewIssuer Issuer{{51}, 5};
constexpr RootIdentity Root{{9, 3, {29}}, {7, 13}};
constexpr ClearanceDigest Timeline{19}, IntentId{23}, ExecutionId{29}, ApprovalId{37};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "gateway signature line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

class FixtureSigner
{
public:
    explicit FixtureSigner(std::uint8_t testByte) : _key(testByte) {}

    [[nodiscard]] PinnedEvidenceKey Pinned() const
    {
        auto const key = _key.Pinned(Issuer);
        CHECK(key.has_value());
        return key.value_or(PinnedEvidenceKey{});
    }

    [[nodiscard]] std::string Sign(std::string_view message) const { return _key.Sign(message); }

private:
    Test::Ed25519Fixture _key;
};

AuthorityEvidenceSignature SignRecord(FixtureSigner const& signer, std::optional<std::string> const& bytes)
{
    CHECK(bytes.has_value());
    auto const payload = bytes.value_or("");
    return {Issuer, signer.Sign(payload), EvidenceDigest(payload).value_or(ClearanceDigest{})};
}

void ReviewBytes()
{
    FixtureSigner signer(1), unrelatedSigner(2);
    auto const key = signer.Pinned();
    ApprovalBinding approval{Root, Purpose::RecordRestartMarker, "marker-operator", ApprovalId, {1}, {}};
    ReviewedRestartGrant review{{Root.scope, Root.root, {43, 45, 47, 49, 51, 53, {71}}, {},
        approval.operatorId, Resolution::VerifiedRecovered, approval.reviewDigest},
        {55}, {101}, {57}, {}, 59};
    review.expectedInventory.links.push_back({43, 0, 1, 71});
    review.expectedInventory.instances.push_back(
        {71, 61, 43, 0, 0, 1, 0, {}, 0, "0", 0, 62, 0, std::string("reviewed original")});

    auto const encode = [&] { return EncodeRestartReview(approval, review, Issuer).value_or(""); };
    auto const bytes = encode();
    auto const digest = EvidenceDigest(bytes).value_or(ClearanceDigest{});
    auto const signature = signer.Sign(bytes);
    CHECK(signature.size() == 64);

    approval.reviewDigest = review.binding.digest = digest;
    CHECK(encode() == bytes);
    CHECK(VerifyEvidenceSignature(key, Issuer, bytes, signature, digest));
    CHECK(!VerifyEvidenceSignature(unrelatedSigner.Pinned(), Issuer, bytes, signature, digest));
    CHECK(!VerifyEvidenceSignature(key, Issuer, bytes, std::string_view(signature).substr(1), digest));
    CHECK(!VerifyEvidenceSignature(key, Issuer, bytes, unrelatedSigner.Sign(bytes), digest));
    CHECK(!VerifyEvidenceSignature(key, Issuer, bytes, signature, ClearanceDigest{1}));
    auto wrongIssuer = Issuer;
    ++wrongIssuer.keyVersion;
    CHECK(!VerifyEvidenceSignature(key, wrongIssuer, bytes, signature, digest));
    wrongIssuer = Issuer;
    ++wrongIssuer.issuer[0];
    CHECK(!VerifyEvidenceSignature(key, wrongIssuer, bytes, signature, digest));

    auto& item = review.expectedInventory.instances.front();
    ++item.durability;
    auto changed = encode();
    CHECK(!changed.empty() && changed != bytes);
    CHECK(!VerifyEvidenceSignature(key, Issuer, changed, signature,
        EvidenceDigest(changed).value_or(ClearanceDigest{})));
    --item.durability;
    item.charges = "";  // A value with zero bytes differs from SQL NULL.
    changed = encode();
    CHECK(!changed.empty() && changed != bytes &&
        !VerifyEvidenceSignature(key, Issuer, changed, signature, EvidenceDigest(changed).value_or(ClearanceDigest{})));
    item.charges.reset();

    auto legacyApproval = approval;
    legacyApproval.purpose = Purpose::ClearUnchanged;
    WholeInventoryReview legacy{review.binding, review.sealAllocator, review.expectedInventory,
        {{101, GrantDisposition::Absent}}};
    legacy.binding.resolution = Resolution::VerifiedUnchanged;
    auto const legacyBytes = EncodeLegacyReview(legacyApproval, legacy, Issuer).value_or("");
    auto const legacyDigest = EvidenceDigest(legacyBytes).value_or(ClearanceDigest{});
    CHECK(!legacyBytes.empty() && legacyBytes != bytes);
    CHECK(!VerifyEvidenceSignature(key, Issuer, legacyBytes, signature, legacyDigest));
    legacyApproval.reviewDigest = legacy.binding.digest = legacyDigest;
    CHECK(EncodeLegacyReview(legacyApproval, legacy, Issuer) == legacyBytes);
    CHECK(VerifyEvidenceSignature(key, Issuer, legacyBytes, signer.Sign(legacyBytes), legacyDigest));

    constexpr ClearanceDigest abcDigest{0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3,
        0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    CHECK(EvidenceDigest("abc") == abcDigest && !EvidenceDigest({}));
}

void AuthorityRecords()
{
    FixtureSigner signer(3);
    auto const key = signer.Pinned();
    Materialization const grant{Root, {43, 45, 47, 49, 51, 53, {71}}, {55},
        {101, 102}, {101}, {57}, 59};
    ClaimedIntent intent{grant, IntentId, ExecutionId, Timeline, 10, 20, 30};
    CommitWitness witness{grant, IntentId, ExecutionId, Timeline, CommitOutcome::Acknowledged, 25};
    RecordedRestartGrantMarker const marker{Root.scope, Root.root, grant.sealAllocator, grant.journalDigest,
        {63}, "marker-operator"};
    SpentApproval receipt{{Root, Purpose::ClearRestart, "clearance-operator", ApprovalId, {67}, marker},
        {{{69}, 71, 73}, {75}, Timeline}, 31, 32, 40};
    AcknowledgedMarker const markerWitness{marker, {79}, Timeline};
    AcknowledgedLegacyChild const child{Root,
        {{7, 14}, Root.root, grant.original, 1, 85, 87}, Timeline, std::string("canonical inventory\0", 20)};

    std::array const records{EncodeClaimedIntent(intent, Issuer), EncodeCommitWitness(witness, Issuer),
        EncodeSpentApproval(receipt, Issuer), EncodeMarkerWitness(markerWitness, Issuer),
        EncodeLegacyChildWitness(child, Issuer)};
    for (auto const& record : records)
    {
        CHECK(record.has_value());
        if (!record)
            continue;
        auto const signature = signer.Sign(*record);
        CHECK(VerifyEvidenceSignature(key, Issuer, *record, signature, *EvidenceDigest(*record)));
        for (auto const& other : records)
            if (other && &other != &record)
                CHECK(!VerifyEvidenceSignature(key, Issuer, *other, signature, *EvidenceDigest(*other)));
    }

    auto const intentSignature = signer.Sign(records[0].value_or(""));
    ++intent.grant.target.root.ordinal;
    auto const wrongRoot = EncodeClaimedIntent(intent, Issuer);
    CHECK(wrongRoot && !VerifyEvidenceSignature(key, Issuer, *wrongRoot, intentSignature, *EvidenceDigest(*wrongRoot)));

    witness.outcome = CommitOutcome::Unknown;
    CHECK(!EncodeCommitWitness(witness, Issuer));
    auto const receiptSignature = signer.Sign(records[2].value_or(""));
    ++receipt.lease.transaction.serial;
    auto const swapped = EncodeSpentApproval(receipt, Issuer);
    CHECK(swapped && !VerifyEvidenceSignature(key, Issuer, *swapped, receiptSignature, *EvidenceDigest(*swapped)));
    receipt.spentAt = receipt.expiresAt;
    CHECK(!EncodeSpentApproval(receipt, Issuer));
    receipt.spentAt = 32;
    ++receipt.binding.marker->root.ordinal;
    CHECK(!EncodeSpentApproval(receipt, Issuer));
}

void ProviderHandoffs()
{
    FixtureSigner spender(4), owner(5), observer(6), markerWriter(7), legacyObserver(8);
    AuthorityEvidenceKeys const keys{
        spender.Pinned(), owner.Pinned(), observer.Pinned(), markerWriter.Pinned(), legacyObserver.Pinned()};
    Materialization const grant{Root, {43, 45, 47, 49, 51, 53, {71}}, {55}, {101, 102}, {101}, {57}, 59};
    ClaimedIntent const intent{grant, IntentId, ExecutionId, Timeline, 10, 20, 30};
    CommitWitness const witness{grant, IntentId, ExecutionId, Timeline, CommitOutcome::Acknowledged, 25};
    RecordedRestartGrantMarker const marker{Root.scope, Root.root, grant.sealAllocator, grant.journalDigest,
        {63}, "marker-operator"};
    AcknowledgedMarker const prior{marker, {64}, Timeline};
    ExecutionLease const lease{{{69}, 71, 73}, {75}, Timeline};
    SpentApproval const spent{{Root, Purpose::ClearRestart, "clearance-operator", ApprovalId, {67}, marker},
        lease, 31, 32, 40};
    PreSpentRestartReview restart{spent, {}, Issuer, {}, intent, witness, prior};
    RestartEvidenceSignatures signatures{
        SignRecord(spender, EncodeSpentApproval(spent, Issuer)),
        SignRecord(owner, EncodeClaimedIntent(intent, Issuer)),
        SignRecord(observer, EncodeCommitWitness(witness, Issuer)),
        SignRecord(markerWriter, EncodeMarkerWitness(prior, Issuer))};
    CHECK(VerifyRestartEvidence(keys, restart, signatures));

    auto changed = restart;
    ++changed.spent.lease.transaction.connection;
    CHECK(!VerifyRestartEvidence(keys, changed, signatures));
    changed = restart;
    changed.witness->outcome = CommitOutcome::Unknown;
    CHECK(!VerifyRestartEvidence(keys, changed, signatures));
    changed = restart;
    changed.intent.reset();
    CHECK(!VerifyRestartEvidence(keys, changed, signatures));
    changed = restart;
    changed.prior.reset();
    CHECK(!VerifyRestartEvidence(keys, changed, signatures));
    auto swapped = signatures;
    swapped.markerWitness.reset();
    CHECK(!VerifyRestartEvidence(keys, restart, swapped));
    swapped = signatures;
    swapped.markerWitness = SignRecord(observer, EncodeMarkerWitness(prior, Issuer));
    CHECK(!VerifyRestartEvidence(keys, restart, swapped));
    swapped = signatures;
    swapped.materializationWitness = signatures.claimedIntent;
    CHECK(!VerifyRestartEvidence(keys, restart, swapped));
    changed = restart;
    ++changed.intent->grant.target.root.ordinal;
    changed.witness->grant = changed.intent->grant;
    swapped = signatures;
    swapped.claimedIntent = SignRecord(owner, EncodeClaimedIntent(*changed.intent, Issuer));
    swapped.materializationWitness = SignRecord(observer, EncodeCommitWitness(*changed.witness, Issuer));
    CHECK(!VerifyRestartEvidence(keys, changed, swapped));
    changed = restart;
    changed.witness->observedAt = spent.spentAt + 1;
    swapped = signatures;
    swapped.materializationWitness = SignRecord(observer, EncodeCommitWitness(*changed.witness, Issuer));
    CHECK(!VerifyRestartEvidence(keys, changed, swapped));

    restart.spent.binding.purpose = Purpose::RecordRestartMarker;
    restart.spent.binding.marker.reset();
    restart.prior.reset();
    signatures.spentApproval = SignRecord(spender, EncodeSpentApproval(restart.spent, Issuer));
    CHECK(!VerifyRestartEvidence(keys, restart, signatures));
    signatures.markerWitness.reset();
    CHECK(VerifyRestartEvidence(keys, restart, signatures));

    auto legacySpent = restart.spent;
    legacySpent.binding.purpose = Purpose::ClearRecovered;
    AcknowledgedLegacyChild const child{Root,
        {{7, 14}, Root.root, grant.original, 1, 85, 87}, Timeline, "canonical inventory"};
    PreSpentLegacyReview legacy{legacySpent, {}, Issuer, {}, child};
    LegacyEvidenceSignatures legacySignatures{
        SignRecord(spender, EncodeSpentApproval(legacySpent, Issuer)),
        SignRecord(legacyObserver, EncodeLegacyChildWitness(child, Issuer))};
    CHECK(VerifyLegacyEvidence(keys, legacy, legacySignatures));
    ++legacy.child->child.receiptSerial;
    CHECK(!VerifyLegacyEvidence(keys, legacy, legacySignatures));
    legacy.child = child;
    auto const childFromWrongRole = SignRecord(markerWriter, EncodeLegacyChildWitness(child, Issuer));
    CHECK(!VerifyLegacyEvidence(keys, legacy, {legacySignatures.spentApproval, childFromWrongRole}));
    ++legacy.child->timeline[0];
    auto const childOnWrongTimeline = SignRecord(legacyObserver, EncodeLegacyChildWitness(*legacy.child, Issuer));
    CHECK(!VerifyLegacyEvidence(keys, legacy, {legacySignatures.spentApproval, childOnWrongTimeline}));
    legacy.child.reset();
    legacySignatures.childWitness.reset();
    CHECK(!VerifyLegacyEvidence(keys, legacy, legacySignatures));

    legacy.spent.binding.purpose = Purpose::ClearUnchanged;
    CHECK(!VerifyLegacyEvidence(keys, legacy, legacySignatures));
    legacySignatures.spentApproval = SignRecord(spender, EncodeSpentApproval(legacy.spent, Issuer));
    CHECK(VerifyLegacyEvidence(keys, legacy, legacySignatures));
    CHECK(!VerifyLegacyEvidence(keys, legacy, {signatures.spentApproval, std::nullopt}));
}

template<class Proof, class Encode>
void SignReview(FixtureSigner const& signer, Proof& proof, Encode encode)
{
    auto const signedReview = SignRecord(signer, encode(proof.spent.binding, proof.review, proof.issuer));
    proof.spent.binding.reviewDigest = proof.review.binding.digest = signedReview.digest;
    proof.signature = signedReview.bytes;
}

void AuthenticateStatus()
{
    FixtureSigner reviewer(11), spender(12), owner(13), observer(14), markerWriter(15), legacyObserver(16);
    auto const key = reviewer.Pinned();
    AuthorityEvidenceKeys const keys{
        spender.Pinned(), owner.Pinned(), observer.Pinned(), markerWriter.Pinned(), legacyObserver.Pinned()};
    Materialization const grant{Root, {43, 45, 47, 49, 51, 53, {71}}, {55}, {101, 102}, {101}, {57}, 59};
    ClaimedIntent const intent{grant, IntentId, ExecutionId, Timeline, 10, 20, 30};
    CommitWitness const witness{grant, IntentId, ExecutionId, Timeline, CommitOutcome::Acknowledged, 25};
    ExecutionLease const lease{{{69}, 71, 73}, {75}, Timeline};
    RecordedRestartGrantMarker const marker{Root.scope, Root.root, grant.sealAllocator, grant.journalDigest,
        {63}, "earlier-operator"};
    std::string const operatorId = "reviewed-operator";
    InventoryReviewBinding const bound{Root.scope, Root.root, grant.original, {},
        operatorId, Resolution::VerifiedRecovered, {67}};

    for (auto const purpose : {Purpose::RecordRestartMarker, Purpose::ClearRestart})
    {
        GatewayRequest const request{Root, purpose, ApprovalId};
        PreSpentRestartReview proof{
            {{Root, purpose, operatorId, ApprovalId, bound.digest, {}}, lease, 31, 32, 40},
            {bound, grant.sealAllocator, grant.sealed, grant.journalDigest, {}, grant.planSerial},
            Issuer, {}, intent, witness, {}};
        if (purpose == Purpose::ClearRestart)
        {
            proof.spent.binding.marker = marker;
            proof.prior = AcknowledgedMarker{marker, {64}, Timeline};
        }
        auto const sign = [&](PreSpentRestartReview& bundle)
        {
            SignReview(reviewer, bundle, EncodeRestartReview);
            RestartEvidenceSignatures result{
                SignRecord(spender, EncodeSpentApproval(bundle.spent, Issuer)),
                SignRecord(owner, EncodeClaimedIntent(*bundle.intent, Issuer)),
                SignRecord(observer, EncodeCommitWitness(*bundle.witness, Issuer)), {}};
            if (bundle.prior)
                result.markerWitness = SignRecord(markerWriter, EncodeMarkerWitness(*bundle.prior, Issuer));
            return result;
        };
        auto const signatures = sign(proof);
        auto const expected = AuthenticateRecoveryStatusAttempt(request, key, keys, proof, signatures);
        CHECK(expected && expected->approved == proof.spent.binding && expected->execution == lease &&
            expected->original == grant.original && expected->journal == grant && !expected->child);
        CHECK(!AuthenticateRecoveryStatusAttempt(request, spender.Pinned(), keys, proof, signatures));
        auto wrongRequest = request;
        wrongRequest.purpose = Purpose::ClearRecovered;
        CHECK(!AuthenticateRecoveryStatusAttempt(wrongRequest, key, keys, proof, signatures));
        wrongRequest = request;
        ++wrongRequest.approval[0];
        CHECK(!AuthenticateRecoveryStatusAttempt(wrongRequest, key, keys, proof, signatures));
        wrongRequest = request;
        ++wrongRequest.target.scope.epoch[0];
        CHECK(!AuthenticateRecoveryStatusAttempt(wrongRequest, key, keys, proof, signatures));
        auto changed = proof;
        ++changed.spent.lease.transaction.serial;
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, signatures));
        changed = proof;
        changed.signature.clear();
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, signatures));

        changed = proof;
        ++changed.review.binding.original.stampRevision;
        auto changedSignatures = sign(changed);
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, changedSignatures));
        changed = proof;
        ++changed.review.planSerial;
        changedSignatures = sign(changed);
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, changedSignatures));
        if (changed.prior)
        {
            changed = proof;
            ++changed.prior->marker.selectionDigest[0];
            changed.spent.binding.marker = changed.prior->marker;
            changedSignatures = sign(changed);
            CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, changedSignatures));
        }
    }

    for (auto const purpose : {Purpose::ClearUnchanged, Purpose::ClearRecovered})
    {
        GatewayRequest const request{Root, purpose, ApprovalId};
        PreSpentLegacyReview proof{
            {{Root, purpose, operatorId, ApprovalId, bound.digest, {}}, lease, 31, 32, 40},
            {bound, grant.sealAllocator, {}, {}}, Issuer, {}, {}};
        if (purpose == Purpose::ClearRecovered)
        {
            proof.review.binding.recovery = InventoryReviewBinding::Child{
                {7, 14}, Root.root, grant.original, 1, 85, 87};
            std::string inventory;
            CHECK(ReviewEncoding::AppendInventory(inventory, proof.review.expected));
            proof.child = AcknowledgedLegacyChild{Root, *proof.review.binding.recovery, Timeline, inventory};
        }
        else
            proof.review.binding.resolution = Resolution::VerifiedUnchanged;
        auto const sign = [&](PreSpentLegacyReview& bundle)
        {
            SignReview(reviewer, bundle, EncodeLegacyReview);
            LegacyEvidenceSignatures result{SignRecord(spender, EncodeSpentApproval(bundle.spent, Issuer)), {}};
            if (bundle.child)
                result.childWitness = SignRecord(legacyObserver, EncodeLegacyChildWitness(*bundle.child, Issuer));
            return result;
        };
        auto const signatures = sign(proof);
        auto const expected = AuthenticateRecoveryStatusAttempt(request, key, keys, proof, signatures);
        CHECK(expected && expected->approved == proof.spent.binding && expected->execution == lease &&
            expected->original == grant.original && expected->child == proof.review.binding.recovery &&
            !expected->journal);
        auto changed = proof;
        ++changed.review.binding.original.stampRevision;
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, signatures));
        changed = proof;
        ++changed.spent.expiresAt;
        CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, signatures));
        if (changed.child)
        {
            changed = proof;
            ++changed.child->child.receiptSerial;
            auto const mismatchedChild = sign(changed);
            CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, mismatchedChild));
            changed = proof;
            changed.child->inventoryBytes.push_back('x');
            auto const mismatchedInventory = sign(changed);
            CHECK(!AuthenticateRecoveryStatusAttempt(request, key, keys, changed, mismatchedInventory));
        }
    }
}

void RetainedTermination()
{
    FixtureSigner terminalSigner(21), spendSigner(22);
    auto const terminalKey = terminalSigner.Pinned();
    auto const wrongKey = spendSigner.Pinned();
    ReviewIssuer const spendIssuer{{52}, 2};
    ExecutionLease const lease{{{69}, 71, 73}, {75}, Timeline};
    MySqlRecoveryPrimary const primary{Timeline, "d8685f46-ac73-45af-807f-090e2e24055d"};
    PhysicalRecoveryIdentity const observation{lease, primary, 81, 83, 85};
    SpentApproval const spend{{Root, Purpose::ClearUnchanged, "reviewed-operator", ApprovalId, {67}, {}},
        lease, 31, 32, 40};
    auto const witness = BindTerminalRecoveryWitness(observation, spend, spendIssuer, 41);
    CHECK(witness.has_value());
    if (!witness)
        return;
    auto const bytes = EncodeTerminalRecoveryWitness(*witness, Issuer);
    auto const signature = SignRecord(terminalSigner, bytes);
    CHECK(VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, spendIssuer, primary, 41));
    CHECK(VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, spendIssuer, primary, 1000));
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, spendIssuer, primary, 40));
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, wrongKey, spend, spendIssuer, primary, 41));
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, Issuer, primary, 41));
    CHECK(!BindTerminalRecoveryWitness(observation, spend, spendIssuer, spend.spentAt - 1));

    auto const wrongDomain = SignRecord(terminalSigner, EncodeSpentApproval(spend, Issuer));
    CHECK(!VerifyTerminalRecoveryWitness(*witness, wrongDomain, terminalKey, spend, spendIssuer, primary, 41));
    auto changedPrimary = primary;
    changedPrimary.serverUuid[0] = 'f';
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, spendIssuer, changedPrimary, 41));
    changedPrimary = primary;
    ++changedPrimary.timeline[0];
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, spend, spendIssuer, changedPrimary, 41));
    for (auto const& changedThread : {&PhysicalRecoveryIdentity::workerThread,
            &PhysicalRecoveryIdentity::observerThread, &PhysicalRecoveryIdentity::observerConnection})
    {
        auto changedWitness = *witness;
        ++(changedWitness.physical.*changedThread);
        CHECK(!VerifyTerminalRecoveryWitness(changedWitness, signature, terminalKey, spend, spendIssuer, primary, 41));
    }

    auto changedSpend = spend;
    ++changedSpend.binding.target.root.ordinal;
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, changedSpend, spendIssuer, primary, 41));
    changedSpend = spend;
    changedSpend.binding.purpose = Purpose::ClearRecovered;
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, changedSpend, spendIssuer, primary, 41));
    changedSpend = spend;
    ++changedSpend.expiresAt;
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, changedSpend, spendIssuer, primary, 41));
    changedSpend = spend;
    ++changedSpend.lease.transaction.serial;
    CHECK(!BindTerminalRecoveryWitness(observation, changedSpend, spendIssuer, 41));
    changedSpend = spend;
    ++changedSpend.lease.executor[0];
    CHECK(!VerifyTerminalRecoveryWitness(*witness, signature, terminalKey, changedSpend, spendIssuer, primary, 41));
    auto invalid = observation;
    invalid.observerConnection = lease.transaction.connection;
    CHECK(!BindTerminalRecoveryWitness(invalid, spend, spendIssuer, 41));
    invalid = observation;
    invalid.observerThread = invalid.workerThread;
    CHECK(!BindTerminalRecoveryWitness(invalid, spend, spendIssuer, 41));
    invalid = observation;
    invalid.workerThread = 0;
    CHECK(!BindTerminalRecoveryWitness(invalid, spend, spendIssuer, 41));
}
}

int main()
{
    ReviewBytes();
    AuthorityRecords();
    ProviderHandoffs();
    AuthenticateStatus();
    RetainedTermination();
    std::cout << "gateway signature verification: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
