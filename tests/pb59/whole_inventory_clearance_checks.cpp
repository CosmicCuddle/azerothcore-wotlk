#include "PB59WholeInventoryClearance.h"
#include <iostream>
#include <stdexcept>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Recovery;
namespace Sql = ClearanceStatement;

using Result = std::optional<std::uint64_t>;
constexpr StoreScope Scope{9, 3, {11}};
constexpr Attempt Root{7, 13}, Child{7, 16};
constexpr ClearanceTransaction Transaction{{91}, 19, 26};
constexpr std::array Originals{71u, 72u, 73u};
constexpr std::array Recovered{72u, 71u};
constexpr std::array Grants{201u, 202u};

unsigned checks = 0, failures = 0;
void Check(bool ok, char const* expression, int line)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::cerr << "whole inventory line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

ClearanceRequest Request(bool recovered = true)
{
    ClearanceRequest request{Scope, Root, {45, 21, 31, 25, 41, 18, Originals}, {}, "test-operator",
        Resolution::VerifiedUnchanged, {17, 19, 23}};
    if (recovered)
    {
        request.resolution = Resolution::VerifiedRecovered;
        request.recovery.emplace(ClearanceRecovery{Child, {Root, {45, 21, 31, 38, 41, 44, Recovered}, 4, 6, 52}});
    }
    return request;
}

void AddItem(InventoryReadbackRows& rows, std::uint32_t item, std::uint8_t slot)
{
    rows.links.push_back({45, 0, slot, item});
    rows.instances.push_back({item, 3081, 45, 0, 0, 5, -1, {}, 0, "0 0", -2, 123, 9, std::string("original")});
}

enum class Fault
{
    None, NoOpen, NoReview, NoCatalog, NoScan, ScopeChangesDuringReview, RestartDuringCatalog, RestartDuringScan,
    ReconnectDuringScan, NewTransactionDuringScan, ReconnectDuringWrite, RestartBeforeCommit,
    LostCommitAck, ThrowDuringScan
};

struct Transport
{
    explicit Transport(bool recovered = true) : request(Request(recovered)),
        review{InventoryReviewBinding::Capture(request), Transaction.allocator, {}, {}},
        catalog(Grants.begin(), Grants.end())
    {
        AddItem(review.expected, 71, 0);
        AddItem(review.expected, 72, 1);
        AddItem(review.expected, 73, 2); // Original omitted by the recovery child's write set.
        AddItem(review.expected, 80, 3); // Unrelated owner inventory is part of the reviewed baseline.
        review.expected.gifts.push_back({73, 45, 244, 8});
        for (std::size_t index = 0; index < Grants.size(); ++index)
        {
            auto const item = Grants[index];
            review.grants.push_back({item, recovered ? GrantDisposition::InInventory : GrantDisposition::Absent});
            if (recovered)
                AddItem(review.expected, item, static_cast<std::uint8_t>(4 + index));
        }
        observation.rows = review.expected;
        std::ranges::reverse(observation.rows.links);
        std::ranges::reverse(observation.rows.instances);
    }

    ClearanceRequest request;
    WholeInventoryReview review;
    std::vector<std::uint64_t> catalog;
    AllocatorIncarnation catalogAllocator = Transaction.allocator;
    std::optional<std::uint64_t> sealedCount;
    std::optional<std::size_t> missingCandidate;
    WholeInventoryObservation observation;
    ClearanceTransaction current = Transaction;
    Fault fault = Fault::None;
    bool open = false, durable = false, scanned = false;
    unsigned opens = 0, reads = 0, writes = 0, commits = 0, abandons = 0;
    std::vector<std::uint32_t> lookup;

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        ++opens;
        CHECK(scope == Scope && !open);
        if (fault == Fault::NoOpen)
            return std::nullopt;
        open = true;
        return current;
    }

    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        return open ? std::optional(current) : std::nullopt;
    }

    void CheckTransaction(ClearanceTransaction const& transaction) noexcept
    {
        CHECK(open && transaction == Transaction && transaction == current);
    }

    Result ReadInteger(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        CheckTransaction(transaction);
        CHECK(writes == 0);
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(parameters.size()));
        ++reads;
        if (sql == Statement::LockStore)
            return Root.generation;
        if (sql == Sql::LockRoot || sql == Sql::LockChild)
            return 1;
        if (sql == Sql::CountChildren)
            return request.recovery.has_value();
        if (sql == Sql::CountMembers)
            return std::get<std::uint64_t>(parameters[3]) == Child.ordinal ? Recovered.size() : Originals.size();
        if (sql == Sql::LockActiveOwner)
            return request.original.ownerGuid;
        if (sql == Sql::CountActiveOwners)
            return 0;
        if (sql == Sql::CountActiveItems)
            return std::get<std::uint64_t>(parameters[3]) == Child.ordinal ? 0 : Originals.size();
        if (sql == GrantStatement::LockSet || sql == GrantStatement::CountCandidates ||
            sql == GrantStatement::LockCandidateAt)
        {
            CHECK(std::get<std::uint64_t>(parameters[0]) == Scope.installation);
            CHECK(std::get<std::uint64_t>(parameters[1]) == Scope.realm);
            CHECK(std::get<std::uint64_t>(parameters[2]) == Root.generation);
            CHECK(std::get<std::uint64_t>(parameters[3]) == Root.ordinal);
            if (sql == GrantStatement::LockSet)
            {
                if (fault == Fault::NoCatalog ||
                    std::get<AllocatorIncarnation>(parameters.back()) != catalogAllocator)
                    return std::nullopt;
                return sealedCount.value_or(catalog.size());
            }
            if (sql == GrantStatement::CountCandidates)
                return catalog.size();
            auto const position = std::get<std::uint64_t>(parameters[4]);
            if (fault == Fault::RestartDuringCatalog)
                ++current.allocator[0];
            if (position == missingCandidate || position >= catalog.size())
                return std::nullopt;
            return catalog[position];
        }
        auto const position = std::get<std::uint64_t>(parameters.back());
        if (sql == Sql::LockRootMember && position < Originals.size())
            return Originals[position];
        if (sql == Sql::LockChildMember && position < Recovered.size())
            return Recovered[position];
        CHECK(false);
        return std::nullopt;
    }

    std::optional<WholeInventoryReview> ReadAuthenticatedReview(ClearanceTransaction const& transaction,
        InventoryReviewBinding const& binding)
    {
        CheckTransaction(transaction);
        CHECK(binding == InventoryReviewBinding::Capture(request));
        CHECK(reads == (request.recovery ? 15u : 9u));
        if (fault == Fault::NoReview)
            return std::nullopt;
        if (fault == Fault::ScopeChangesDuringReview)
            open = false;
        return review;
    }

    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        CheckTransaction(transaction);
        CHECK(owner == request.original.ownerGuid && writes == 0);
        scanned = true;
        lookup.assign(keys.begin(), keys.end());
        if (fault == Fault::NoScan)
            return std::nullopt;
        if (fault == Fault::ThrowDuringScan)
            throw std::runtime_error("malformed inventory result");
        if (fault == Fault::RestartDuringScan)
            ++current.allocator[0];
        if (fault == Fault::ReconnectDuringScan)
            ++current.connection;
        if (fault == Fault::NewTransactionDuringScan)
            ++current.serial;
        return observation;
    }

    Result Execute(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const>) noexcept
    {
        CheckTransaction(transaction);
        CHECK(scanned && writes < 3);
        ++writes;
        if (writes == 1)
            CHECK(sql == Sql::RecordClearance);
        if (writes == 2)
            CHECK(sql == Sql::ReleaseItems);
        if (writes == 3)
            CHECK(sql == Sql::ReleaseOwner);

        if (fault == Fault::ReconnectDuringWrite)
            ++current.connection;
        if (fault == Fault::RestartBeforeCommit && writes == 3)
            ++current.allocator[0];
        return sql == Sql::ReleaseItems ? Originals.size() : 1;
    }

    bool CommitDurably(ClearanceTransaction const& transaction) noexcept
    {
        CheckTransaction(transaction);
        CHECK(writes == 3);
        ++commits;
        durable = true;
        open = false;
        return fault != Fault::LostCommitAck;
    }

    void Abandon() noexcept
    {
        ++abandons;
        open = false;
    }
};

static_assert(WholeInventoryTransport<Transport>);

void Refused(Transport& transport)
{
    WholeInventoryClearance clearance(transport, Scope);
    CHECK(clearance.Clear(transport.request) == ClearanceStatus::Unconfirmed);
    CHECK(transport.writes == 0 && transport.commits == 0 && transport.abandons == 1 && !transport.durable);
    CHECK(clearance.Clear(transport.request) == ClearanceStatus::Refused);
    CHECK(transport.opens == 1);
}

template<class Change>
void Reject(Change change)
{
    Transport transport;
    change(transport);
    Refused(transport);
}

void Success()
{
    for (bool recovered : {false, true})
    {
        Transport transport(recovered);
        WholeInventoryClearance clearance(transport, Scope);
        CHECK(clearance.Clear(transport.request) == ClearanceStatus::ClearedDurably);
        CHECK(transport.writes == 3 && transport.commits == 1 && transport.abandons == 0 && transport.durable);
        CHECK(std::ranges::equal(transport.lookup, std::array{71u, 72u, 73u, 80u, 201u, 202u}));
        CHECK(clearance.Clear(transport.request) == ClearanceStatus::Refused && transport.opens == 1);
    }

    Transport large;
    for (std::uint8_t i = 6; i < 81; ++i)
        AddItem(large.review.expected, 900u + i, i);
    large.observation.rows = large.review.expected;
    WholeInventoryClearance clearance(large, Scope);
    CHECK(clearance.Clear(large.request) == ClearanceStatus::ClearedDurably);
    CHECK(large.lookup.size() == 81);

    Transport noGrants(false);
    noGrants.review.grants.clear();
    noGrants.catalog.clear();
    WholeInventoryClearance noGrantsClearance(noGrants, Scope);
    CHECK(noGrantsClearance.Clear(noGrants.request) == ClearanceStatus::ClearedDurably);
    CHECK(std::ranges::equal(noGrants.lookup, std::array{71u, 72u, 73u, 80u}));

    Transport manyGrants(false);
    manyGrants.review.grants.clear();
    manyGrants.catalog.clear();
    for (std::uint32_t guid = 200; guid < 265; ++guid)
    {
        manyGrants.review.grants.push_back({guid, GrantDisposition::Absent});
        manyGrants.catalog.push_back(guid);
    }
    WholeInventoryClearance manyGrantsClearance(manyGrants, Scope);
    CHECK(manyGrantsClearance.Clear(manyGrants.request) == ClearanceStatus::ClearedDurably);
    CHECK(manyGrants.lookup.size() == 69 && manyGrants.lookup.back() == 264);
}

void RejectStaleOrIncompleteEvidence()
{
    Reject([](auto& t) { ++t.review.binding.scope.epoch[0]; });
    Reject([](auto& t) { ++t.review.binding.scope.installation; });
    Reject([](auto& t) { ++t.review.binding.root.generation; });
    Reject([](auto& t) { ++t.review.binding.root.ordinal; });
    Reject([](auto& t) { ++t.review.binding.original.ownerIncarnation; });
    Reject([](auto& t) { ++t.review.binding.original.sessionIncarnation; });
    Reject([](auto& t) { ++t.review.binding.original.ticket; });
    Reject([](auto& t) { ++t.review.binding.original.stampRevision; });
    Reject([](auto& t) { std::ranges::reverse(t.review.binding.original.items); });
    Reject([](auto& t) { std::ranges::reverse(t.review.binding.recovery->writes.items); });
    Reject([](auto& t) { ++t.review.binding.recovery->receiptSlot; });
    Reject([](auto& t) { ++t.review.binding.recovery->receiptSerial; });
    Reject([](auto& t) { ++t.review.binding.recovery->saveSequence; });
    Reject([](auto& t) { t.review.binding.recovery.reset(); });
    Reject([](auto& t) { t.review.binding.operatorId = "different-operator"; });
    Reject([](auto& t) { t.review.binding.resolution = Resolution::VerifiedUnchanged; });
    Reject([](auto& t) { ++t.review.binding.digest[0]; });
    Reject([](auto& t) { ++t.review.allocator[0]; });
    Reject([](auto& t) { ++t.catalogAllocator[0]; });
    Reject([](auto& t) { t.review.grants.erase(t.review.grants.begin()); });
    Reject([](auto& t) { t.catalog.push_back(209); });
    Reject([](auto& t) { t.catalog.front() = 202; t.review.grants.front().item = 202; });
    Reject([](auto& t) { t.catalog.front() = 71; t.review.grants.front().item = 71; });
    Reject([](auto& t) { t.catalog.front() = 0; t.review.grants.front().item = 0; });
    Reject([](auto& t) { std::ranges::reverse(t.catalog); });
    Reject([](auto& t) { t.catalog.back() = 0x100000000ULL; });
    Reject([](auto& t) { t.sealedCount = 1; });
    Reject([](auto& t) { t.sealedCount = 3; });
    Reject([](auto& t) { t.sealedCount = MaximumGrantCandidates + 1; });
    Reject([](auto& t) { t.missingCandidate = 0; });
    Reject([](auto& t) { t.review.grants.front().disposition = GrantDisposition::Unresolved; });
    Reject([](auto& t) { t.review.grants.back().disposition = GrantDisposition::Absent; });
    Reject([](auto& t) { t.review.grants.front().disposition = GrantDisposition::Absent; });

    Transport unchanged(false);
    for (std::size_t index = 0; index < unchanged.review.grants.size(); ++index)
    {
        auto& grant = unchanged.review.grants[index];
        grant.disposition = GrantDisposition::InInventory;
        AddItem(unchanged.review.expected, grant.item, static_cast<std::uint8_t>(4 + index));
    }
    unchanged.observation.rows = unchanged.review.expected;
    Refused(unchanged);

    Transport unsealed(false);
    unsealed.review.grants.clear();
    unsealed.catalog.clear();
    unsealed.fault = Fault::NoCatalog;
    Refused(unsealed);
}

void RejectMatchingMixedGrants()
{
    for (auto missing : Grants)
    {
        Transport transport;
        for (auto& grant : transport.review.grants)
            if (grant.item == missing)
                grant.disposition = GrantDisposition::Absent;
        auto& rows = transport.review.expected;
        std::erase_if(rows.links, [&](auto const& row) { return row.item == missing; });
        std::erase_if(rows.instances, [&](auto const& row) { return row.guid == missing; });
        transport.observation.rows = rows;
        std::ranges::reverse(transport.review.grants);

        // The observed snapshot exactly matches the authenticated report.
        // The operator must still retain the entire protected root.
        Refused(transport);
        CHECK(transport.scanned);
        CHECK(std::ranges::equal(transport.lookup, std::array{71u, 72u, 73u, 80u, 201u, 202u}));
    }
}

void RejectBadRows()
{
    Reject([](auto& t) { t.observation.rows.links.pop_back(); });
    Reject([](auto& t) { t.observation.rows.instances.pop_back(); });
    Reject([](auto& t) { t.observation.rows.gifts.clear(); });
    Reject([](auto& t) { t.observation.rows.links.push_back(t.observation.rows.links.front()); });
    Reject([](auto& t) { AddItem(t.observation.rows, 89, 6); });
    Reject([](auto& t)
    {
        auto& links = t.observation.rows.links;
        auto const grant = std::ranges::find(links, 201u, &InventoryReadbackLink::item);
        CHECK(grant != links.end());
        if (grant != links.end())
            grant->owner = 504;
    });
    Reject([](auto& t) { t.observation.rows.gifts.push_back({201, 504, 244, 8}); });
    Reject([](auto& t) { t.observation.externalReferences.push_back(201); });
    Reject([](auto& t) { t.observation.rows.links.front().owner = 504; });
    Reject([](auto& t)
    {
        auto& links = t.observation.rows.links;
        auto const original = std::ranges::find(links, 73u, &InventoryReadbackLink::item);
        if (original != links.end())
            original->slot = 31;
    });
    Reject([](auto& t)
    {
        auto& rows = t.observation.rows.instances;
        std::ranges::find(rows, 73u, &InventoryReadbackInstance::guid)->count += 3;
    });
    Reject([](auto& t) { t.observation.rows.instances.front().charges.emplace(); }); // NULL differs from empty.
    Reject([](auto& t) { ++t.observation.rows.gifts.front().flags; });
    Reject([](auto& t) { ++t.observation.rows.gifts.front().entry; });
    Reject([](auto& t)
    {
        std::erase_if(t.review.expected.links, [](auto const& row) { return row.item == 73; });
        std::erase_if(t.review.expected.instances, [](auto const& row) { return row.guid == 73; });
        t.review.expected.gifts.clear();
        t.observation.rows = t.review.expected; // Even matching snapshots omit an original.
    });
    Reject([](auto& t)
    {
        t.review.expected.links[1].slot = t.review.expected.links[0].slot;
        t.observation.rows = t.review.expected;
    });
    Reject([](auto& t)
    {
        t.review.expected.links.push_back(t.review.expected.links.front());
        t.review.expected.instances.push_back(t.review.expected.instances.front());
        t.observation.rows = t.review.expected;
    });
    Reject([](auto& t)
    {
        t.review.expected.instances.front().owner = 504;
        t.observation.rows = t.review.expected;
    });
}

void Transactions()
{
    for (auto fault : {Fault::NoOpen, Fault::NoReview, Fault::NoCatalog, Fault::NoScan, Fault::ScopeChangesDuringReview,
            Fault::RestartDuringCatalog, Fault::RestartDuringScan, Fault::ReconnectDuringScan,
            Fault::NewTransactionDuringScan,
            Fault::ThrowDuringScan})
        Reject([fault](auto& t) { t.fault = fault; });

    Reject([](auto& t) { t.current = {}; });

    for (auto [fault, writes, commits, durable] : {
            std::tuple{Fault::ReconnectDuringWrite, 1u, 0u, false},
            std::tuple{Fault::RestartBeforeCommit, 3u, 0u, false},
            std::tuple{Fault::LostCommitAck, 3u, 1u, true}})
    {
        Transport transport;
        transport.fault = fault;
        WholeInventoryClearance clearance(transport, Scope);
        CHECK(clearance.Clear(transport.request) == ClearanceStatus::Unconfirmed);
        CHECK(transport.writes == writes && transport.commits == commits && transport.abandons == 1);
        CHECK(transport.durable == durable);
        CHECK(clearance.Clear(transport.request) == ClearanceStatus::Refused && transport.opens == 1);
    }
}
}

int main()
{
    Success();
    RejectStaleOrIncompleteEvidence();
    RejectMatchingMixedGrants();
    RejectBadRows();
    Transactions();
    std::cout << "whole inventory clearance: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
