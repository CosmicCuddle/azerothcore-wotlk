#include "PB59RestartRecoveryGateway.h"
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Recovery;
using Scalar = std::optional<std::uint64_t>;
namespace MarkerSql = RestartGrantMarkerStatement;

constexpr StoreScope Scope{9, 3, {29}};
constexpr Attempt Root{7, 13};
constexpr AllocatorIncarnation OldAllocator{91};
constexpr ClearanceTransaction Transaction{{94}, 19, 27};
constexpr std::array Originals{17u, 18u};
constexpr std::array Candidates{101u, 102u, 103u};
constexpr ClearanceDigest Approval{1, 2, 3}, NewApproval{6, 7, 8}, SelectionDigest{4, 5, 6};
constexpr RestartGrantMarkerRequest Request{Scope, Root, Approval};
constexpr std::uint64_t PlanSerial = 77;

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "restart recovery line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

void AddItem(InventoryReadbackRows& rows, std::uint32_t item, std::uint8_t slot, std::uint32_t count = 1)
{
    rows.links.push_back({45, 0, slot, item});
    rows.instances.push_back({item, 3081, 45, 0, 0, count, 0, "-1 0 0", 7, "0 0", -2, 123, 9, std::string()});
}

enum class Fault
{
    None, NoOpen, StaleGeneration, NoRoot, NoApproval, NoSeal, NoSelection, NoScan, ThrowDuringScan,
    PrincipalChanged, ConnectionChanged, StatementCount, AuthorityLostAfterInsert, AckApplied, AckNotApplied
};

struct Transport
{
    explicit Transport(bool& marker) : storedMarker(marker)
    {
        AddItem(review.expectedInventory, 17, 0, 5);
        AddItem(review.expectedInventory, 18, 1, 2);
        AddItem(review.expectedInventory, 76, 2, 6);
        AddSelected(101, 3);
        observation.rows = review.expectedInventory;
    }

    void AddSelected(std::uint32_t item, std::uint8_t slot)
    {
        AddItem(review.expectedInventory, item, slot);
        AddItem(selection.rows, item, slot);
    }

    ReviewedRestartGrant review{{Scope, Root, {45, 20, 21, 22, 23, 24, {17, 18}}, {},
        "approved-operator", Resolution::VerifiedRecovered, Approval}, OldAllocator,
        {101, 102, 103}, SelectionDigest, {}, PlanSerial};
    CommittedGrantSelection selection{Scope, Root, OldAllocator, SelectionDigest, {}, PlanSerial};
    WholeInventoryObservation observation;
    ClearanceTransaction current = Transaction;
    Fault fault = Fault::None;
    bool& storedMarker;
    bool* consumedApproval = nullptr;
    ClearanceDigest authorized = Approval;
    std::string_view principal = "approved-operator";
    bool open = false, hasWrite = false, storeLocked = false;
    unsigned children = 0, rootReads = 0, opens = 0, scans = 0, writes = 0, commits = 0, abandons = 0;
    std::uint32_t foreignOriginal = 0;
    std::vector<std::uint32_t> lookup;

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        CHECK(scope == Scope && !open);
        ++opens;
        if (fault == Fault::NoOpen)
            return std::nullopt;
        open = true;
        return current;
    }
    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        return open ? std::optional(current) : std::nullopt;
    }
    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& tx) noexcept
    {
        CHECK(open && tx == current);
        return principal;
    }
    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& tx,
        RestartGrantMarkerRequest const& request)
    {
        CHECK(open && tx == current && storeLocked);
        if (fault == Fault::NoApproval || request.approval != authorized ||
            (consumedApproval && std::exchange(*consumedApproval, true)))
            return std::nullopt;
        if (fault == Fault::PrincipalChanged)
            principal = "replacement-operator";
        return review;
    }
    std::optional<CommittedGrantSelection> ReadLockedGrantSelection(ClearanceTransaction const& tx,
        StoreScope const& scope, Attempt root)
    {
        CHECK(open && tx == current && storeLocked && scope == Scope && root == Root);
        if (fault == Fault::NoSelection)
            return std::nullopt;
        return selection;
    }
    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& tx,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        CHECK(open && tx == current && storeLocked && owner == 45 && !writes);
        ++scans;
        lookup.assign(keys.begin(), keys.end());
        if (fault == Fault::NoScan)
            return std::nullopt;
        if (fault == Fault::ThrowDuringScan)
            throw std::runtime_error("bad inventory rows");
        if (fault == Fault::ConnectionChanged)
            ++current.connection;
        return observation;
    }

    Scalar ReadInteger(ClearanceTransaction const& tx, std::string_view sql,
        std::span<ClearanceParameter const> params) noexcept
    {
        CHECK(open && tx == current && !writes);
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(params.size()));
        CHECK(std::get<std::uint64_t>(params[0]) == Scope.installation);
        CHECK(std::get<std::uint64_t>(params[1]) == Scope.realm);
        if (sql == Statement::LockStore)
        {
            CHECK(!storeLocked && std::get<std::uint64_t>(params[2]) == Format);
            CHECK(std::get<RestoreEpoch>(params[3]) == Scope.epoch);
            storeLocked = true;
            return fault == Fault::StaleGeneration ? Root.generation + 1 : Root.generation;
        }
        CHECK(storeLocked);
        if (sql == GrantStatement::IsActiveOriginal)
            return std::get<std::uint64_t>(params[2]) == foreignOriginal;
        CHECK(std::get<std::uint64_t>(params[2]) == Root.generation);
        CHECK(std::get<std::uint64_t>(params[3]) == Root.ordinal);
        if (sql == GrantStatement::LockRoot)
        {
            ++rootReads;
            CHECK((std::ranges::equal(params.subspan(4),
                std::array{ClearanceParameter(45u), ClearanceParameter(20u), ClearanceParameter(21u),
                    ClearanceParameter(22u), ClearanceParameter(23u), ClearanceParameter(24u),
                    ClearanceParameter(Originals.size())})));
            return fault == Fault::NoRoot ? std::nullopt : Scalar(Root.ordinal);
        }
        if (sql == ClearanceStatement::CountChildren)
            return children;
        if (sql == MarkerSql::IsRecorded)
            return storedMarker;
        if (sql == GrantStatement::CountOriginals || sql == GrantStatement::CountActiveOriginals)
            return Originals.size();
        if (sql == GrantStatement::LockOriginalAt)
            return Originals.at(std::get<std::uint64_t>(params.back()));
        if (sql == GrantStatement::LockSet)
        {
            if (fault == Fault::NoSeal || std::get<AllocatorIncarnation>(params.back()) != OldAllocator)
                return std::nullopt;
            return Candidates.size();
        }
        if (sql == GrantStatement::CountCandidates)
            return Candidates.size();
        if (sql == GrantStatement::LockCandidateAt)
            return Candidates.at(std::get<std::uint64_t>(params.back()));
        CHECK(false);
        return std::nullopt;
    }

    Scalar Execute(ClearanceTransaction const& tx, std::string_view sql,
        std::span<ClearanceParameter const> params) noexcept
    {
        CHECK(open && tx == current && storeLocked && scans == 1 && !writes);
        CHECK(sql == MarkerSql::Insert && !storedMarker);
        CHECK((std::ranges::equal(params, std::array{
            ClearanceParameter(Scope.installation), ClearanceParameter(Scope.realm),
            ClearanceParameter(Root.generation), ClearanceParameter(Root.ordinal),
            ClearanceParameter(Scope.epoch), ClearanceParameter(OldAllocator), ClearanceParameter(SelectionDigest),
            ClearanceParameter(Approval), ClearanceParameter(principal)})));
        ++writes;
        if (fault == Fault::StatementCount)
            return 0;
        if (fault == Fault::AuthorityLostAfterInsert)
            principal = "reassigned";
        hasWrite = true;
        return 1;
    }
    bool CommitDurably(ClearanceTransaction const& tx) noexcept
    {
        CHECK(open && tx == current && hasWrite && !storedMarker);
        ++commits;
        storedMarker = fault != Fault::AckNotApplied;
        open = hasWrite = false;
        return fault != Fault::AckApplied && fault != Fault::AckNotApplied;
    }
    void Abandon() noexcept
    {
        ++abandons;
        open = hasWrite = false;
    }
};

static_assert(RestartGrantMarkerTransport<Transport>);

template<class Configure>
void Reject(Configure configure)
{
    bool storedMarker = false;
    Transport transport(storedMarker);
    configure(transport);
    RestartGrantMarker marker(transport);
    CHECK(marker.Record(Request) == RestartGrantMarkerStatus::Unconfirmed);
    CHECK(!transport.writes && !transport.commits && transport.abandons == 1 && !storedMarker);
}

void ProofAndRejection()
{
    Reject([](auto& t) { ++t.review.binding.scope.epoch[0]; });
    Reject([](auto& t) { ++t.review.binding.root.ordinal; });
    Reject([](auto& t) { ++t.review.binding.digest[0]; });
    Reject([](auto& t) { t.review.binding.resolution = Resolution::VerifiedUnchanged; });
    Reject([](auto& t) { t.review.binding.operatorId.clear(); });
    Reject([](auto& t) { t.review.binding.operatorId = "other operator"; });
    Reject([](auto& t) { t.review.binding.original.items[1] = 17; });
    Reject([](auto& t) { t.review.binding.original.items[1] = 99; });
    Reject([](auto& t) { ++t.review.sealAllocator[0]; });
    Reject([](auto& t) { t.review.sealedCandidates.pop_back(); });
    Reject([](auto& t) { std::ranges::reverse(t.review.sealedCandidates); });
    Reject([](auto& t) { t.children = 1; });
    Reject([](auto& t) { t.foreignOriginal = 101; });
    Reject([](auto& t) { ++t.selection.scope.epoch[0]; });
    Reject([](auto& t) { ++t.selection.root.ordinal; });
    Reject([](auto& t) { ++t.selection.sealAllocator[0]; });
    Reject([](auto& t) { ++t.selection.digest[0]; });
    Reject([](auto& t) { t.selection.planSerial = 0; });
    Reject([](auto& t) { ++t.selection.planSerial; });
    Reject([](auto& t) { t.review.planSerial = 0; });
    Reject([](auto& t) { t.selection.rows = {}; });
    Reject([](auto& t) { t.selection.rows.links[0].item = t.selection.rows.instances[0].guid = 104; });
    Reject([](auto& t) { AddItem(t.selection.rows, 101, 4); });
    Reject([](auto& t) { t.selection.rows.instances[0].count = 2; });
    Reject([](auto& t) { ++t.selection.rows.links[0].owner; });
    Reject([](auto& t)
    {
        AddItem(t.selection.rows, 102, 4); // Authenticated report and actual inventory both lack this selected item.
    });
    Reject([](auto& t)
    {
        AddItem(t.review.expectedInventory, 102, 4);
        t.observation.rows = t.review.expectedInventory;
    });
    Reject([](auto& t)
    {
        ++t.review.expectedInventory.instances.back().durability;
        t.observation.rows = t.review.expectedInventory;
    });
    Reject([](auto& t)
    {
        ++t.review.expectedInventory.links.back().slot;
        t.observation.rows = t.review.expectedInventory;
    });
    Reject([](auto& t)
    {
        t.review.expectedInventory.gifts.push_back({101, 45, 3081, 6});
        t.observation.rows = t.review.expectedInventory;
    });
    Reject([](auto& t) { t.observation.externalReferences.push_back(103); });
    Reject([](auto& t) { t.observation.rows.instances.pop_back(); });
    for (auto fault : {Fault::NoOpen, Fault::StaleGeneration, Fault::NoRoot, Fault::NoApproval, Fault::NoSeal,
        Fault::NoSelection, Fault::NoScan, Fault::ThrowDuringScan, Fault::PrincipalChanged, Fault::ConnectionChanged})
        Reject([fault](auto& t) { t.fault = fault; });
}

void CommitAndReplay()
{
    for (auto fault : {Fault::None, Fault::StatementCount, Fault::AuthorityLostAfterInsert, Fault::AckApplied,
            Fault::AckNotApplied})
    {
        bool storedMarker = false;
        Transport transport(storedMarker);
        transport.fault = fault;
        bool approvalUsed = false;
        transport.consumedApproval = &approvalUsed;
        std::ranges::reverse(transport.observation.rows.links);
        std::ranges::reverse(transport.observation.rows.instances);
        RestartGrantMarker marker(transport);
        bool const success = fault == Fault::None;
        CHECK(marker.Record(Request) ==
            (success ? RestartGrantMarkerStatus::RecordedDurably : RestartGrantMarkerStatus::Unconfirmed));
        CHECK(std::ranges::equal(transport.lookup, std::array{17u, 18u, 76u, 101u, 102u, 103u}));
        CHECK(transport.writes == 1 && transport.abandons == unsigned(!success));
        CHECK(storedMarker == (success || fault == Fault::AckApplied));
        CHECK(transport.commits == unsigned(success || fault == Fault::AckApplied || fault == Fault::AckNotApplied));
        CHECK(marker.Record(Request) == RestartGrantMarkerStatus::Refused && transport.opens == 1);

        Transport sameApproval(storedMarker);
        sameApproval.consumedApproval = &approvalUsed;
        ++sameApproval.current.connection;
        RestartGrantMarker refused(sameApproval);
        CHECK(refused.Record(Request) == RestartGrantMarkerStatus::Unconfirmed);
        CHECK(!sameApproval.rootReads && !sameApproval.scans && !sameApproval.writes && !sameApproval.commits);

        if (storedMarker)
        {
            Transport replay(storedMarker);
            ++replay.current.connection;
            replay.authorized = replay.review.binding.digest = NewApproval;
            RestartGrantMarker fresh(replay);
            CHECK(fresh.Record({Scope, Root, NewApproval}) == RestartGrantMarkerStatus::Unconfirmed);
            CHECK(replay.rootReads == 1 && !replay.scans && !replay.writes && !replay.commits && storedMarker);
        }
    }
}

void InvalidRequestAndCompleteSelection()
{
    bool storedMarker = false;
    Transport invalid(storedMarker);
    RestartGrantMarker refused(invalid);
    CHECK(refused.Record({Scope, Root, {}}) == RestartGrantMarkerStatus::Refused);
    CHECK(!invalid.opens && !invalid.writes && !storedMarker);

    Transport complete(storedMarker);
    complete.AddSelected(102, 4);
    complete.AddSelected(103, 5);
    complete.observation.rows = complete.review.expectedInventory;
    std::ranges::reverse(complete.selection.rows.links);
    RestartGrantMarker marker(complete);
    CHECK(marker.Record(Request) == RestartGrantMarkerStatus::RecordedDurably);
    CHECK(storedMarker && complete.writes == 1 && complete.commits == 1);
}

constexpr RestartGrantClearanceRequest ClearRequest{Scope, Root, NewApproval};

struct ClearanceTransport : Transport
{
    ClearanceTransport(bool& marker, bool& custody) : Transport(marker), custodyHeld(custody)
    {
        review.binding.digest = NewApproval;
    }

    RecordedRestartGrantMarker approvedMarker{Scope, Root, OldAllocator, SelectionDigest, Approval, "marker operator"};
    RecordedRestartGrantMarker lockedMarker = approvedMarker;
    bool& custodyHeld;
    bool approved = true, approvalUsed = false;
    unsigned markerReads = 0;

    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& tx) noexcept
    {
        CHECK(open && tx == current);
        return principal;
    }

    std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(ClearanceTransaction const& tx,
        RestartGrantClearanceRequest const& request)
    {
        CHECK(open && tx == current && storeLocked && !rootReads);
        if (!approved || request.scope != Scope || request.root != Root || request.approval != NewApproval ||
            std::exchange(approvalUsed, true))
            return std::nullopt;
        return ReviewedRestartGrantClearance{review, approvedMarker};
    }

    std::optional<RecordedRestartGrantMarker> ReadLockedRestartMarker(ClearanceTransaction const& tx,
        StoreScope const& scope, Attempt root)
    {
        CHECK(open && tx == current && storeLocked && rootReads == 2 && scope == Scope && root == Root && !scans);
        ++markerReads;
        return storedMarker ? std::optional(lockedMarker) : std::nullopt;
    }

    Scalar ReadInteger(ClearanceTransaction const& tx, std::string_view sql,
        std::span<ClearanceParameter const> params) noexcept
    {
        if (sql != ClearanceStatement::LockRoot)
            return Transport::ReadInteger(tx, sql, params);
        CHECK(rootReads == 0);
        return Transport::ReadInteger(tx, GrantStatement::LockRoot, params) == Root.ordinal && custodyHeld
            ? Scalar(1) : std::nullopt;
    }

    Scalar Execute(ClearanceTransaction const& tx, std::string_view sql,
        std::span<ClearanceParameter const> params) noexcept
    {
        CHECK(open && tx == current && storeLocked && markerReads == 1 && scans == 1 && custodyHeld);
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(params.size()));
        constexpr std::array scope{ClearanceParameter(Scope.installation), ClearanceParameter(Scope.realm),
            ClearanceParameter(Root.generation), ClearanceParameter(Root.ordinal)};
        switch (++writes)
        {
            case 1:
                CHECK(sql == ClearanceStatement::RecordClearance);
                CHECK((std::ranges::equal(params.first(3), std::array{
                    ClearanceParameter(principal), ClearanceParameter(3u), ClearanceParameter(NewApproval)})));
                CHECK(std::ranges::equal(params.subspan(3, 4), scope));
                CHECK((std::ranges::equal(params.subspan(7), std::array{
                    ClearanceParameter(45u), ClearanceParameter(20u), ClearanceParameter(21u)})));
                if (fault == Fault::AuthorityLostAfterInsert)
                    principal = "reassigned";
                return 1;
            case 2:
                CHECK(sql == ClearanceStatement::ReleaseItems && std::ranges::equal(params, scope));
                return Originals.size();
            case 3:
                CHECK(sql == ClearanceStatement::ReleaseOwner && std::ranges::equal(params.first(4), scope) &&
                    std::get<std::uint64_t>(params.back()) == 45);
                return fault == Fault::StatementCount ? 0 : 1;
        }
        CHECK(false);
        return std::nullopt;
    }

    bool CommitDurably(ClearanceTransaction const& tx) noexcept
    {
        CHECK(open && tx == current && writes == 3 && storedMarker && custodyHeld);
        ++commits;
        custodyHeld = fault == Fault::AckNotApplied;
        open = false;
        return fault != Fault::AckApplied && fault != Fault::AckNotApplied;
    }
};

static_assert(RestartGrantClearanceTransport<ClearanceTransport>);

template<class Configure>
void RejectClearance(Configure configure)
{
    bool storedMarker = true, custodyHeld = true;
    ClearanceTransport transport(storedMarker, custodyHeld);
    configure(transport);
    RestartGrantClearance clearance(transport);
    CHECK(clearance.Clear(ClearRequest) == ClearanceStatus::Unconfirmed);
    CHECK(!transport.writes && !transport.commits && transport.abandons == 1 && custodyHeld);
}

void FreshClearanceProof()
{
    RejectClearance([](auto& t) { t.approved = false; });
    RejectClearance([](auto& t) { t.approvalUsed = true; });
    RejectClearance([](auto& t) { t.approvedMarker.markerApproval = NewApproval; });
    RejectClearance([](auto& t) { t.storedMarker = false; });
    RejectClearance([](auto& t) { ++t.lockedMarker.scope.epoch[0]; });
    RejectClearance([](auto& t) { ++t.lockedMarker.markerApproval[0]; });
    RejectClearance([](auto& t) { ++t.lockedMarker.selectionDigest[0]; });
    RejectClearance([](auto& t) { t.lockedMarker.operatorId = "another marker operator"; });
    RejectClearance([](auto& t) { t.selection.planSerial = 0; });
    RejectClearance([](auto& t) { ++t.selection.planSerial; });
    RejectClearance([](auto& t) { t.review.planSerial = 0; });
    RejectClearance([](auto& t) { t.children = 1; });
    RejectClearance([](auto& t) { t.foreignOriginal = 101; });
    RejectClearance([](auto& t) { t.principal = "another clearance operator"; });
    RejectClearance([](auto& t) { t.fault = Fault::ConnectionChanged; });
    RejectClearance([](auto& t) { t.fault = Fault::ThrowDuringScan; });
    RejectClearance([](auto& t) { t.observation.rows.instances.erase(t.observation.rows.instances.begin()); });
    RejectClearance([](auto& t) { AddItem(t.observation.rows, 102, 4); });
    RejectClearance([](auto& t) { t.observation.externalReferences.push_back(103); });
    RejectClearance([](auto& t)
    {
        ++t.review.expectedInventory.instances.back().durability;
        t.observation.rows = t.review.expectedInventory;
    });
}

void ClearanceCommitAndReplay()
{
    for (auto fault : {Fault::None, Fault::StatementCount, Fault::AuthorityLostAfterInsert,
            Fault::AckApplied, Fault::AckNotApplied})
    {
        bool storedMarker = true, custodyHeld = true;
        ClearanceTransport transport(storedMarker, custodyHeld);
        transport.fault = fault;
        bool const committed = fault == Fault::None || fault == Fault::AckApplied;
        RestartGrantClearance clearance(transport);
        CHECK(clearance.Clear(ClearRequest) ==
            (fault == Fault::None ? ClearanceStatus::ClearedDurably : ClearanceStatus::Unconfirmed));
        CHECK(std::ranges::equal(transport.lookup, std::array{17u, 18u, 76u, 101u, 102u, 103u}));
        CHECK(transport.writes == (fault == Fault::AuthorityLostAfterInsert ? 1 : 3));
        CHECK(transport.commits == unsigned(committed || fault == Fault::AckNotApplied));
        CHECK(transport.abandons == unsigned(fault != Fault::None));
        CHECK(storedMarker && custodyHeld == !committed);
        CHECK(clearance.Clear(ClearRequest) == ClearanceStatus::Refused && transport.opens == 1);
        if (committed)
        {
            ClearanceTransport fresh(storedMarker, custodyHeld);
            ++fresh.current.connection;
            RestartGrantClearance alreadyCleared(fresh);
            CHECK(alreadyCleared.Clear(ClearRequest) == ClearanceStatus::Unconfirmed);
            CHECK(!fresh.markerReads && !fresh.scans && !fresh.writes && !fresh.commits);
        }
    }

    bool storedMarker = true, custodyHeld = true;
    ClearanceTransport complete(storedMarker, custodyHeld);
    complete.AddSelected(102, 4);
    complete.AddSelected(103, 5);
    complete.observation.rows = complete.review.expectedInventory;
    RestartGrantClearance clearance(complete);
    CHECK(clearance.Clear(ClearRequest) == ClearanceStatus::ClearedDurably);
    CHECK(storedMarker && !custodyHeld && complete.commits == 1);
}

namespace Proof = PB59::Custody::RecoveryProof;
constexpr ClearanceDigest MarkerId{80}, ClearanceId{81}, Executor{82}, Timeline{83}, Issuer{84}, Intent{85}, RunId{86};
constexpr Proof::GatewayRequest MarkGateway{{Scope, Root}, Proof::Purpose::RecordRestartMarker, MarkerId};
constexpr Proof::GatewayRequest ClearGateway{{Scope, Root}, Proof::Purpose::ClearRestart, ClearanceId};

template<class Database>
struct GatewayLease : Database
{
    using Database::Database;
    ClearanceDigest timeline = Timeline;
    bool attested = false, allowedToOpen = false;
    std::atomic<bool> ownerClaimed{false};
    std::uint64_t deadlineClock = 50;

    bool TryClaimOwner() noexcept { return !ownerClaimed.exchange(true, std::memory_order_relaxed); }

    std::optional<Proof::ExecutionLease> Attest(Proof::RootIdentity const&, Proof::Purpose) noexcept
    {
        CHECK(!this->open && !attested);
        attested = true;
        return CurrentExecution();
    }

    std::optional<Proof::ExecutionLease> CurrentExecution() noexcept
    {
        return attested ? std::optional(Proof::ExecutionLease{this->current, Executor, timeline}) : std::nullopt;
    }

    std::optional<std::string_view> Operator() noexcept { return this->principal; }
    std::uint64_t Now() noexcept { return deadlineClock; }

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        CHECK(attested && allowedToOpen);
        return Database::Open(scope);
    }

    std::optional<RecordedRestartGrantMarker> ReadLockedRestartMarker(ClearanceTransaction const& tx,
        StoreScope const& scope, Attempt root)
    {
        if constexpr (std::same_as<Database, ClearanceTransport>)
            return Database::ReadLockedRestartMarker(tx, scope, root);
        CHECK(false);
        return std::nullopt;
    }

    bool CommitDurably(ClearanceTransaction const& tx) noexcept
    {
        auto const result = Database::CommitDurably(tx);
        attested = false;
        return result;
    }

    void Abandon() noexcept
    {
        if (std::exchange(attested, false))
            Database::Abandon();
    }
};

struct AuthorityFixture
{
    std::set<ClearanceDigest> spentIds;
    std::optional<Proof::AcknowledgedMarker> prior;
    std::optional<Proof::PreSpentRestartReview> offered;
    std::string signedBytes;
    ClearanceDigest signedDigest{};
    bool const* open = nullptr;
    bool* allowOpen = nullptr;
    unsigned spendCalls = 0, verifications = 0, publications = 0;
    bool publish = true, terminated = true;
    std::latch* spendEntered = nullptr;
    std::latch* resumeSpend = nullptr;

    template<class Lease>
    void Offer(Lease& lease, Proof::GatewayRequest const& request)
    {
        auto const& reviewed = lease.review;
        auto const marker = prior ? std::optional(prior->marker) : std::nullopt;
        Proof::ApprovalBinding binding{request.target, request.purpose, reviewed.binding.operatorId,
            request.approval, reviewed.binding.digest, marker};
        Proof::Materialization materialization{request.target, reviewed.binding.original,
            reviewed.sealAllocator, reviewed.sealedCandidates, {101}, reviewed.selectionDigest, reviewed.planSerial};
        Proof::ClaimedIntent intent{materialization, Intent, RunId, Timeline, 10, 20, 30};
        Proof::CommitWitness witness{materialization, Intent, RunId, Timeline, Proof::CommitOutcome::Acknowledged, 25};
        offered = Proof::PreSpentRestartReview{
            {std::move(binding), {lease.current, Executor, lease.timeline}, 40, 45, 60},
            reviewed, {Issuer, 4}, "fixture signature", std::move(intent), std::move(witness), prior};
        signedBytes = Proof::EncodeRestartReview(offered->spent.binding, offered->review, offered->issuer).value_or("");
        signedDigest = offered->spent.binding.reviewDigest;
        CHECK(!signedBytes.empty());
        open = &lease.open;
        allowOpen = &lease.allowedToOpen;
    }

    std::optional<Proof::PreSpentRestartReview> Spend(Proof::GatewayRequest const& request,
        Proof::ExecutionLease const&)
    {
        CHECK(open && !*open);
        ++spendCalls;
        if (spendCalls == 1 && spendEntered && resumeSpend)
        {
            spendEntered->count_down();
            resumeSpend->wait();
        }
        if (offered && spentIds.insert(request.approval).second)
            return offered;
        return std::nullopt;
    }

    bool VerifyReview(Proof::ReviewIssuer const& issuer, std::string_view bytes, std::string_view signature,
        ClearanceDigest const& digest)
    {
        CHECK(open && !*open);
        ++verifications;
        bool const valid = issuer.issuer == Issuer && issuer.keyVersion == 4 && signature == "fixture signature" &&
            bytes == signedBytes && digest == signedDigest;
        *allowOpen = valid;
        return valid;
    }

    bool PublishMarker(Proof::AcknowledgedMarker const& marker)
    {
        CHECK(open && !*open && !prior);
        ++publications;
        if (publish)
            prior = marker;
        return publish;
    }

    bool ConfirmTerminated(Proof::ExecutionLease const&)
    {
        CHECK(open && !*open);
        return terminated;
    }
};

using MarkLease = GatewayLease<Transport>;
using ClearLease = GatewayLease<ClearanceTransport>;
using MarkAdapter = Proof::RestartRecoveryGateway<AuthorityFixture, MarkLease>;
template<class Gateway>
concept HasRawExecute = requires(Gateway& g) { g.Execute(Transaction, MarkerSql::Insert, {}); };
static_assert(!HasRawExecute<MarkAdapter>);

void GatewayCommitAndReplay()
{
    bool storedMarker = false, custodyHeld = true;
    AuthorityFixture authority;
    MarkLease markerLease(storedMarker);
    authority.Offer(markerLease, MarkGateway);
    Proof::RestartRecoveryGateway mark(authority, markerLease);
    CHECK(mark.Run(MarkGateway) == Proof::GatewayResult::RecordedDurably);
    CHECK(storedMarker && authority.prior && authority.publications == 1 && markerLease.commits == 1);
    CHECK(mark.Run(MarkGateway) == Proof::GatewayResult::Refused && authority.spendCalls == 1);
    MarkLease replayLease(storedMarker);
    authority.open = &replayLease.open;
    authority.allowOpen = &replayLease.allowedToOpen;
    Proof::RestartRecoveryGateway replay(authority, replayLease);
    CHECK(replay.Run(MarkGateway) == Proof::GatewayResult::Refused && !replayLease.opens);

    ClearLease clearLease(storedMarker, custodyHeld);
    clearLease.lockedMarker = authority.prior.value_or(Proof::AcknowledgedMarker{}).marker;
    ++clearLease.current.serial;
    ClearLease stolenLease(storedMarker, custodyHeld);
    ++stolenLease.current.serial;
    auto stolen = ClearGateway;
    stolen.approval = MarkerId;
    authority.Offer(stolenLease, stolen);
    Proof::RestartRecoveryGateway crossPurpose(authority, stolenLease);
    CHECK(crossPurpose.Run(stolen) == Proof::GatewayResult::Refused && !stolenLease.opens && custodyHeld);
    authority.Offer(clearLease, ClearGateway);
    Proof::RestartRecoveryGateway clear(authority, clearLease);
    CHECK(clear.Run(ClearGateway) == Proof::GatewayResult::ClearedDurably);
    CHECK(storedMarker && !custodyHeld && clearLease.commits == 1 && clearLease.writes == 3);
}

void GatewayConcurrentOwnership()
{
    bool storedMarker = false;
    MarkLease lease(storedMarker);
    AuthorityFixture authority;
    authority.Offer(lease, MarkGateway);
    std::latch entered(1), resume(1);
    authority.spendEntered = &entered;
    authority.resumeSpend = &resume;
    MarkAdapter first(authority, lease), alias(authority, lease);
    Proof::GatewayResult winner = Proof::GatewayResult::Refused;
    std::thread worker([&] { winner = first.Run(MarkGateway); });
    entered.wait();
    CHECK(first.Run(MarkGateway) == Proof::GatewayResult::Refused);
    CHECK(alias.Run(MarkGateway) == Proof::GatewayResult::Refused);
    CHECK(lease.attested && !lease.opens && !lease.abandons && authority.spendCalls == 1);
    resume.count_down();
    worker.join();
    CHECK(winner == Proof::GatewayResult::RecordedDurably);
    CHECK(lease.opens == 1 && lease.commits == 1 && authority.spentIds.size() == 1);
}

void GatewayClosureRequiresIndependentFence()
{
    bool stored = false;
    MarkLease lease(stored);
    AuthorityFixture authority;
    authority.Offer(lease, MarkGateway);
    authority.terminated = false;
    MarkAdapter gateway(authority, lease);
    CHECK(gateway.Run(MarkGateway) == Proof::GatewayResult::Unconfirmed);
    CHECK(stored && lease.commits == 1 && !authority.publications && !authority.prior);
}

template<class Alter>
void GatewayRefuses(Alter alter, bool opens)
{
    bool storedMarker = false;
    AuthorityFixture authority;
    MarkLease lease(storedMarker);
    authority.Offer(lease, MarkGateway);
    auto request = MarkGateway;
    alter(authority, lease, request);
    Proof::RestartRecoveryGateway gateway(authority, lease);
    CHECK(gateway.Run(request) == (opens ? Proof::GatewayResult::Unconfirmed : Proof::GatewayResult::Refused));
    CHECK(lease.opens == unsigned(opens) && !storedMarker && !lease.writes && !lease.commits &&
        !authority.publications);
}

void GatewayRefusesUnverifiedEvidence()
{
    GatewayRefuses([](auto&, auto&, auto& request) { ++request.target.root.ordinal; }, false);
    GatewayRefuses([](auto&, auto&, auto& request) { request.purpose = Proof::Purpose::ClearRestart; }, false);
    GatewayRefuses([](auto&, auto&, auto& request) { request.purpose = Proof::Purpose::ClearRecovered; }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { ++a.offered->spent.binding.reviewDigest[0]; }, false);
    GatewayRefuses([](auto& a, auto&, auto&)
    {
        a.offered->spent.binding.reviewDigest = a.offered->review.binding.digest = NewApproval;
    }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { a.offered->signature = "invalid"; }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { ++a.offered->issuer.keyVersion; }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { ++a.offered->review.expectedInventory.instances[0].durability; }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { a.offered->witness.reset(); }, false);
    GatewayRefuses([](auto&, auto& l, auto&) { ++l.timeline[0]; }, false);
    GatewayRefuses([](auto&, auto& l, auto&) { l.deadlineClock = 60; }, false);
    GatewayRefuses([](auto& a, auto&, auto&) { ++a.offered->intent->grant.target.root.ordinal; }, true);
    GatewayRefuses([](auto& a, auto&, auto&) { a.offered->witness->outcome = Proof::CommitOutcome::Unknown; }, true);
    GatewayRefuses([](auto&, auto& l, auto&) { ++l.selection.digest[0]; }, true);
    GatewayRefuses([](auto&, auto& l, auto&) { l.observation.externalReferences.push_back(103); }, true);
}

void GatewayClearanceOutcomes()
{
    for (auto fault : {Fault::NoRoot, Fault::StatementCount, Fault::AuthorityLostAfterInsert,
        Fault::AckApplied, Fault::AckNotApplied})
    {
        bool storedMarker = true, custodyHeld = true;
        AuthorityFixture authority;
        ClearLease lease(storedMarker, custodyHeld);
        authority.prior = Proof::AcknowledgedMarker{lease.lockedMarker, MarkerId, Timeline};
        lease.fault = fault;
        authority.Offer(lease, ClearGateway);
        Proof::RestartRecoveryGateway clear(authority, lease);
        CHECK(clear.Run(ClearGateway) == Proof::GatewayResult::Unconfirmed);
        CHECK(storedMarker && custodyHeld == (fault != Fault::AckApplied));
        CHECK(lease.abandons == unsigned(fault != Fault::AckApplied && fault != Fault::AckNotApplied) &&
            !lease.attested);
        CHECK(clear.Run(ClearGateway) == Proof::GatewayResult::Refused && authority.spendCalls == 1);
    }
}

void CanonicalReview()
{
    bool storedMarker = false;
    MarkLease lease(storedMarker);
    AuthorityFixture authority;
    authority.Offer(lease, MarkGateway);
    auto const expected = authority.signedBytes;
    auto& proof = *authority.offered;
    auto encode = [&] { return Proof::EncodeRestartReview(proof.spent.binding, proof.review, proof.issuer); };
    std::ranges::reverse(proof.review.expectedInventory.links);
    std::ranges::reverse(proof.review.expectedInventory.instances);
    CHECK(encode() == expected);
    proof.review.expectedInventory.instances.front().text.reset();
    CHECK(encode().has_value() && encode() != expected);
    proof.review.expectedInventory.instances.front().text = std::string();
    CHECK(encode() == expected);
    proof.review.expectedInventory.links.push_back(proof.review.expectedInventory.links.front());
    proof.review.expectedInventory.instances.push_back(proof.review.expectedInventory.instances.front());
    CHECK(!encode());
}

void GatewayRetainsOnUnknownCommit()
{
    for (auto fault : {Fault::None, Fault::AckApplied, Fault::AckNotApplied})
    {
        bool storedMarker = false, custodyHeld = true;
        AuthorityFixture authority;
        authority.publish = false;
        MarkLease markLease(storedMarker);
        markLease.fault = fault;
        authority.Offer(markLease, MarkGateway);
        Proof::RestartRecoveryGateway mark(authority, markLease);
        CHECK(mark.Run(MarkGateway) == Proof::GatewayResult::Unconfirmed);
        CHECK(storedMarker == (fault != Fault::AckNotApplied) && !authority.prior);
        CHECK(authority.publications == unsigned(fault == Fault::None));
        CHECK(mark.Run(MarkGateway) == Proof::GatewayResult::Refused);

        if (!storedMarker)
            continue;
        ClearLease clearLease(storedMarker, custodyHeld);
        authority.prior = Proof::AcknowledgedMarker{clearLease.lockedMarker, MarkerId, Timeline};
        authority.Offer(clearLease, ClearGateway);
        authority.prior.reset();
        authority.offered->prior.reset(); // There is a marker in MySQL only.
        Proof::RestartRecoveryGateway clear(authority, clearLease);
        CHECK(clear.Run(ClearGateway) == Proof::GatewayResult::Refused);
        CHECK(custodyHeld && !clearLease.opens && !clearLease.writes && !clearLease.commits);
    }
}
}

int main()
{
    ProofAndRejection();
    CommitAndReplay();
    InvalidRequestAndCompleteSelection();
    std::cout << "restart grant marker: " << checks << " checks, " << failures << " failures\n";
    auto const markerChecks = checks, markerFailures = failures;
    FreshClearanceProof();
    ClearanceCommitAndReplay();
    std::cout << "restart grant clearance: " << checks - markerChecks << " checks, " <<
        failures - markerFailures << " failures\n";
    auto const gatewayChecks = checks, gatewayFailures = failures;
    GatewayCommitAndReplay();
    GatewayConcurrentOwnership();
    GatewayClosureRequiresIndependentFence();
    GatewayRefusesUnverifiedEvidence();
    GatewayClearanceOutcomes();
    CanonicalReview();
    GatewayRetainsOnUnknownCommit();
    std::cout << "restart recovery gateway: " << checks - gatewayChecks << " checks, " <<
        failures - gatewayFailures << " failures\n";
    return failures ? 1 : 0;
}
