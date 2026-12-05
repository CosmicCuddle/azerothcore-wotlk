// TEST-ONLY (CS03-IP, CS01 #80 7445056183): inputs that #216's exact recovery proof policy accepts today and that a
// boundary implementing #213 must refuse. Each GAP check passes while the gap is present. The disposable-MySQL case
// that shows the same gap end to end is named beside it (Core #213 child, JOURNAL_BOUNDARY_FIXTURES.md).
//
// The Composed function at the end is a test-only illustration of the missing cross-checks, not a proposed
// implementation: it shows that the GAP inputs are distinguishable from the genuine ones with data the policy already
// receives.
//
// run: python3 tests/pb59/test_readback_request.py --compiler g++ --test recovery_proof_policy_gaps.cpp
#include "PB59RecoveryProofPolicy.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

constexpr RootIdentity Root{{9, 3, {29}}, {7, 13}};
constexpr RootIdentity OtherRoot{{9, 3, {29}}, {7, 14}};
constexpr ClearanceDigest Timeline{19}, IntentId{23}, ExecutionId{29}, ApprovalId{37}, ReviewDigest{41}, MarkerId{43};
constexpr ExecutionLease Lease{{{94}, 19, 27}, {37}, Timeline};
constexpr std::uint64_t Now = 60;

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "recovery proof gaps line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

Materialization Locked(RootIdentity target = Root)
{
    return {target, {45, 20, 21, 22, 23, 24, {17, 18}}, {91}, {101, 102, 103}, {101, 103}, {71}, 77};
}

RecordedRestartGrantMarker Marker(RootIdentity target = Root)
{
    return {target.scope, target.root, {91}, {71}, MarkerId, "marker-operator"};
}

bool Genuine(Materialization const& locked, ClearanceDigest const& timeline = Timeline)
{
    return MatchesMaterialization(locked, timeline, Now,
        ClaimedIntent{locked, IntentId, ExecutionId, timeline, 10, 20, 30},
        CommitWitness{locked, IntentId, ExecutionId, timeline, CommitOutcome::Acknowledged, 25});
}

// An approval store that issues each binding once, as in #216's fixture.
std::optional<SpentApproval> Spend(ApprovalBinding const& binding, ExecutionLease const& lease = Lease)
{
    return SpentApproval{binding, lease, 41, 50, 80};
}

bool Approved(ApprovalBinding const& request, std::optional<RecordedRestartGrantMarker> const& locked,
    ExecutionLease const& lease = Lease)
{
    return MatchesSpentApproval(request, lease, Now, locked, Spend(request, lease));
}

ApprovalBinding Request(Purpose purpose, std::optional<RecordedRestartGrantMarker> marker, RootIdentity target = Root)
{
    return {target, purpose, "reviewed-operator", ApprovalId, ReviewDigest, std::move(marker)};
}

// G1. The legacy purposes require only that no marker is locked. Nothing in their inputs says whether the root has a
// grant set or journal, or where the recovery child came from.
// Disposable: DEFECT_writer_raw_child_clears_legacy (the writer forges the child; no marker exists).
void LegacyPurposesSeeNoGrantState()
{
    for (auto purpose : {Purpose::ClearRecovered, Purpose::ClearUnchanged})
        CHECK(Approved(Request(purpose, std::nullopt), std::nullopt));   // GAP: no grant-set or child input
}

// G2. ClearRestart accepts any locked marker whose approval differs from the clearance approval. Nothing shows that
// the marker's own approval was ever issued or spent for RecordRestartMarker, or that its operator was attested.
// Disposable: DEFECT_operator_raw_marker_clears (the operator inserts the marker; approval A is never read).
void RestartMarkerProvenanceUnchecked()
{
    auto raw = Marker();
    raw.markerApproval = ClearanceDigest{0xF6};   // never issued by any approval store
    raw.operatorId = "any-name-the-inserter-chose";
    CHECK(Genuine(Locked()) && Approved(Request(Purpose::ClearRestart, raw), raw));   // GAP
}

// G3. The two checks share no inputs, so nothing binds them to the same root, timeline or selection.
void ProofsNotCrossBound()
{
    // A genuine witness for root 13, and a spent clearance approval and locked marker for root 14.
    CHECK(Genuine(Locked(Root)) &&
        Approved(Request(Purpose::ClearRestart, Marker(OtherRoot), OtherRoot), Marker(OtherRoot)));   // GAP
    // The marker's selection or seal differs from the journal the witness covers.
    auto selection = Marker();
    selection.selectionDigest = ClearanceDigest{72};
    CHECK(Genuine(Locked()) && Approved(Request(Purpose::ClearRestart, selection), selection));   // GAP
    auto seal = Marker();
    seal.sealAllocator = AllocatorIncarnation{92};
    CHECK(Genuine(Locked()) && Approved(Request(Purpose::ClearRestart, seal), seal));   // GAP
    // The witness is checked against one timeline while the lease attests another.
    ExecutionLease otherTimeline = Lease;
    otherTimeline.timeline = ClearanceDigest{20};
    CHECK(Genuine(Locked(), Timeline) &&
        Approved(Request(Purpose::ClearRestart, Marker()), Marker(), otherTimeline));   // GAP
}

// G4. Replay is entirely the provider's job (CS01 #68 7445324052 item 3): the same receipt matches on the same lease
// as often as it is presented, and one approval ID matches under two different purposes or roots.
void ReplayLeftToProvider()
{
    auto const request = Request(Purpose::ClearRestart, Marker());
    auto const receipt = Spend(request);
    CHECK(MatchesSpentApproval(request, Lease, Now, Marker(), receipt) &&
        MatchesSpentApproval(request, Lease, Now, Marker(), receipt));   // GAP: same lease, same receipt, twice
    auto const unchanged = Request(Purpose::ClearUnchanged, std::nullopt);
    auto const recovered = Request(Purpose::ClearRecovered, std::nullopt);
    auto const otherRoot = Request(Purpose::ClearUnchanged, std::nullopt, OtherRoot);
    CHECK(unchanged.approval == recovered.approval && unchanged.approval == otherRoot.approval &&
        Approved(unchanged, std::nullopt) && Approved(recovered, std::nullopt) &&
        Approved(otherRoot, std::nullopt));   // GAP: one approval ID, three purposes or roots
}

// G5. reviewDigest is compared only to itself. No input binds it to the locked journal bytes, the selected rows or
// the expected inventory, so one approval matches a different, equally witnessed materialization of the same root.
// Disposable: DEFECT_approval_not_bound_to_expected_inventory (the inventory changes; approval C still clears).
void ReviewDigestUnbound()
{
    auto other = Locked();
    other.selected = {101};
    other.journalDigest = ClearanceDigest{72};
    auto const request = Request(Purpose::ClearRestart, Marker());
    CHECK(Genuine(Locked()) && Genuine(other) && Approved(request, Marker()));   // GAP: reviewDigest binds neither
}

// Test-only illustration: the cross-checks G3 lacks, on inputs the policy already receives.
bool Composed(Materialization const& locked, ClearanceDigest const& timeline, ApprovalBinding const& request,
    RecordedRestartGrantMarker const& marker, ExecutionLease const& lease)
{
    return Genuine(locked, timeline) && Approved(request, marker, lease) && lease.timeline == timeline &&
        request.target == locked.target && marker.scope == locked.target.scope && marker.root == locked.target.root &&
        marker.selectionDigest == locked.journalDigest && marker.sealAllocator == locked.sealAllocator;
}

void ComposedRefusesG3()
{
    auto const request = Request(Purpose::ClearRestart, Marker());
    CHECK(Composed(Locked(), Timeline, request, Marker(), Lease));
    CHECK(!Composed(Locked(), Timeline, Request(Purpose::ClearRestart, Marker(OtherRoot), OtherRoot),
        Marker(OtherRoot), Lease));
    auto selection = Marker();
    selection.selectionDigest = ClearanceDigest{72};
    CHECK(!Composed(Locked(), Timeline, Request(Purpose::ClearRestart, selection), selection, Lease));
    auto seal = Marker();
    seal.sealAllocator = AllocatorIncarnation{92};
    CHECK(!Composed(Locked(), Timeline, Request(Purpose::ClearRestart, seal), seal, Lease));
    ExecutionLease otherTimeline = Lease;
    otherTimeline.timeline = ClearanceDigest{20};
    CHECK(!Composed(Locked(), Timeline, request, Marker(), otherTimeline));
}
}

int main()
{
    LegacyPurposesSeeNoGrantState();
    RestartMarkerProvenanceUnchecked();
    ProofsNotCrossBound();
    ReplayLeftToProvider();
    ReviewDigestUnbound();
    ComposedRefusesG3();
    std::cout << "recovery proof gaps: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
