#include "PB59RestartGrantMarker.h"
#include <iostream>
#include <stdexcept>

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

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "restart marker line " << line << " " << expression << '\n';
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
        {101, 102, 103}, SelectionDigest, {}};
    CommittedGrantSelection selection{Scope, Root, OldAllocator, SelectionDigest, {}};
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
}

int main()
{
    ProofAndRejection();
    CommitAndReplay();
    InvalidRequestAndCompleteSelection();
    std::cout << "restart grant marker: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
