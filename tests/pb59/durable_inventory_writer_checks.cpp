#include "PB59DurableInventoryWriter.h"
#include <iostream>
#include <memory>

namespace
{
using namespace PB59::Custody;
namespace SQL = InventoryWriterStatement;
using Scalar = std::optional<std::uint64_t>;

constexpr StoreScope Scope{9, 4, {17}};
constexpr InventoryWriterTransaction Witness{{22}, 81, 5, 19};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "durable writer line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

enum class Fault
{
    None, Open, LedgerMissing, Generation, StoreLocked, FootprintMissing, FootprintReplaced,
    ReadMissing, ReadMalformed, ReadReplaced, StageFailed, StageReplaced, CommitFailed, AckLost
};

struct ItemHistory
{
    std::uint32_t item;
    bool unresolved;
};

struct Session
{
    struct Mutation
    {
        std::unique_ptr<const unsigned> id;
    };

    InventoryWriterTransaction current = Witness;
    InventoryWriteFootprint footprint{{89, 45, 89}, {201, 71, 95, 201}};
    std::optional<StoreScope> observedScope;
    std::optional<std::uint32_t> heldOwner, unresolvedOwner, activeOriginal;
    std::optional<ItemHistory> originalHistory, candidateHistory;
    std::uint64_t durableGeneration = Witness.generation;
    Fault fault = Fault::None;
    std::vector<std::string_view> queries;
    std::vector<std::uint32_t> ownersChecked, originalsChecked, candidatesChecked;
    unsigned opened = 0, inspected = 0, staged = 0, commits = 0, abandons = 0;
    unsigned concurrentMarkerRefusals = 0;
    unsigned const* inspectedPayload = nullptr;
    bool running = false, sharedLock = false, durable = false;

    void TryConcurrentMarker()
    {
        // This simulates the exclusive lock needed for both sealing a grant
        // and clearing a root. A contested marker cannot change the ledger.
        if (sharedLock)
            ++concurrentMarkerRefusals;
        else
            CHECK(false);
    }

    std::optional<InventoryWriterTransaction> OpenInventoryWrite(StoreScope const& scope) noexcept
    {
        ++opened;
        observedScope = scope;
        if (fault == Fault::Open || fault == Fault::LedgerMissing)
            return std::nullopt;
        running = true;
        return current;
    }

    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() noexcept
    {
        return running ? std::optional(current) : std::nullopt;
    }

    std::optional<InventoryWriteFootprint> InspectFootprint(InventoryWriterTransaction const& transaction,
        Mutation const& mutation) noexcept
    {
        ++inspected;
        CHECK(running && sharedLock && transaction == current);
        CHECK(queries.size() == 1 && queries.front() == SQL::LockGeneration);
        CHECK(mutation.id && *mutation.id == 91);
        inspectedPayload = mutation.id.get();
        TryConcurrentMarker();
        if (fault == Fault::FootprintMissing)
            return std::nullopt;
        if (fault == Fault::FootprintReplaced)
            ++current.sequence;
        return footprint;
    }

    Scalar ReadInteger(InventoryWriterTransaction const& transaction, std::string_view sql,
        std::span<Parameter const> parameters) noexcept
    {
        CHECK(running && transaction == current && observedScope == Scope);
        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(parameters.size()));
        CHECK(sql.find("FOR SHARE NOWAIT") != std::string_view::npos);
        CHECK(sql.find("SKIP LOCKED") == std::string_view::npos);
        CHECK(std::get<std::uint64_t>(parameters[0]) == Scope.installation);
        CHECK(std::get<std::uint64_t>(parameters[1]) == Scope.realm);
        queries.push_back(sql);

        if (sql == SQL::LockGeneration)
        {
            CHECK(parameters.size() == 4 && inspected == 0 && !sharedLock);
            CHECK(std::get<std::uint64_t>(parameters[2]) == Format);
            CHECK(std::get<RestoreEpoch>(parameters[3]) == Scope.epoch);
            if (fault == Fault::StoreLocked)
                return std::nullopt;
            sharedLock = true;
            return fault == Fault::Generation ? durableGeneration + 1 : durableGeneration;
        }

        CHECK(inspected == 1 && sharedLock);
        auto const key = static_cast<std::uint32_t>(std::get<std::uint64_t>(parameters[2]));
        if (sql == SQL::OwnerHeld || sql == SQL::OriginalHeld)
        {
            CHECK(parameters.size() == 6);
            CHECK(std::ranges::equal(parameters.first(3), parameters.last(3)));
        }

        if (sql == SQL::OwnerHeld)
        {
            ownersChecked.push_back(key);
            CHECK(sql.find("pb59_custody_active_owner") != std::string_view::npos);
            CHECK(sql.find("kind = 1 AND cleared_at IS NULL") != std::string_view::npos);
            return heldOwner == key || unresolvedOwner == key;
        }

        if (sql == SQL::OriginalHeld)
        {
            originalsChecked.push_back(key);
            CHECK(sql.find("pb59_custody_active_item") != std::string_view::npos);
            CHECK(sql.find("m.ordinal = r.ordinal") != std::string_view::npos);
            CHECK(sql.find("r.kind = 1 AND r.cleared_at IS NULL") != std::string_view::npos);
            return activeOriginal == key || (originalHistory && originalHistory->item == key &&
                originalHistory->unresolved);
        }

        CHECK(sql == SQL::CandidateHeld && parameters.size() == 3);
        CHECK(sql.find("pb59_custody_grant_candidate") != std::string_view::npos);
        CHECK(sql.find("g.generation = r.generation") != std::string_view::npos);
        CHECK(sql.find("g.ordinal = r.ordinal") != std::string_view::npos);
        CHECK(sql.find("r.kind = 1 AND r.cleared_at IS NULL") != std::string_view::npos);
        candidatesChecked.push_back(key);
        if (fault == Fault::ReadMissing)
            return std::nullopt;
        if (fault == Fault::ReadMalformed)
            return 2;
        if (fault == Fault::ReadReplaced)
            ++current.sequence;
        return candidateHistory && candidateHistory->item == key && candidateHistory->unresolved;
    }

    bool StageInventoryWrite(InventoryWriterTransaction const& transaction, Mutation const& mutation,
        InventoryWriteFootprint const& keys) noexcept
    {
        ++staged;
        CHECK(running && sharedLock && transaction == current && mutation.id.get() == inspectedPayload);
        CHECK(keys.owners == ownersChecked);
        CHECK(keys.items == originalsChecked && keys.items == candidatesChecked);
        TryConcurrentMarker();
        if (fault == Fault::StageReplaced)
            ++current.sequence;
        return fault != Fault::StageFailed;
    }

    bool CommitDurably(InventoryWriterTransaction const& transaction) noexcept
    {
        ++commits;
        CHECK(running && sharedLock && transaction == current && staged == 1);
        TryConcurrentMarker();
        if (fault == Fault::CommitFailed)
            return false;
        durable = true;
        running = sharedLock = false;
        return fault != Fault::AckLost;
    }

    void Abandon() noexcept
    {
        ++abandons;
        running = sharedLock = false;
    }
};

static_assert(InventoryWriterSession<Session>);

Session::Mutation Plan() { return {std::make_unique<const unsigned>(91)}; }

InventoryWriteStatus Run(Session& session)
{
    DurableInventoryWriter writer(session, Scope);
    auto result = writer.Run(Plan());
    CHECK(writer.Run(Plan()) == InventoryWriteStatus::Refused && session.opened == 1);
    CHECK(!session.running && !session.sharedLock);
    return result;
}

void HappyPath()
{
    Session session;
    session.candidateHistory = ItemHistory{201, false};
    session.originalHistory = ItemHistory{71, false};
    CHECK(Run(session) == InventoryWriteStatus::Committed);
    CHECK(session.ownersChecked == std::vector<std::uint32_t>({45, 89}));
    CHECK(session.originalsChecked == std::vector<std::uint32_t>({71, 95, 201}));
    CHECK(session.candidatesChecked == session.originalsChecked);
    CHECK(session.staged == 1 && session.commits == 1 && session.abandons == 0 && session.durable);
    CHECK(session.concurrentMarkerRefusals == 3);

    Session emptyItems;
    emptyItems.footprint.items.clear();
    CHECK(Run(emptyItems) == InventoryWriteStatus::Committed);
    CHECK(emptyItems.ownersChecked == std::vector<std::uint32_t>({45, 89}));
    CHECK(emptyItems.originalsChecked.empty() && emptyItems.candidatesChecked.empty());
}

template<class Setup>
void Refuse(InventoryWriteStatus reason, Setup setup)
{
    Session session;
    setup(session);
    CHECK(Run(session) == reason);
    CHECK(!session.staged && !session.commits && !session.durable && session.abandons == 1);
}

void CustodyAndUnknown()
{
    using enum InventoryWriteStatus;
    Refuse(OwnerHeld, [](auto& s) { s.heldOwner = 89; });
    Refuse(OwnerHeld, [](auto& s) { s.unresolvedOwner = 45; });
    Refuse(OriginalHeld, [](auto& s) { s.activeOriginal = 95; });
    Refuse(OriginalHeld, [](auto& s) { s.originalHistory = ItemHistory{71, true}; });
    Refuse(CandidateHeld, [](auto& s) { s.candidateHistory = ItemHistory{201, true}; });

    Refuse(Refused, [](auto& s) { s.footprint.items.push_back(0); });
    Refuse(Refused, [](auto& s) { s.footprint.owners.push_back(0); });
    Refuse(Refused, [](auto& s) { s.footprint.owners.clear(); });
    Refuse(Refused, [](auto& s) { s.current = {}; });

    for (auto fault : {Fault::Open, Fault::LedgerMissing, Fault::Generation, Fault::StoreLocked,
            Fault::FootprintMissing, Fault::FootprintReplaced, Fault::ReadMissing, Fault::ReadMalformed,
            Fault::ReadReplaced})
        Refuse(Refused, [fault](auto& s) { s.fault = fault; });

    Session invalid;
    DurableInventoryWriter writer(invalid, StoreScope{});
    CHECK(writer.Run(Plan()) == Refused && invalid.opened == 0 && invalid.abandons == 0);
}

void Unconfirmed()
{
    for (auto fault : {Fault::StageFailed, Fault::StageReplaced, Fault::CommitFailed, Fault::AckLost})
    {
        Session session;
        session.fault = fault;
        CHECK(Run(session) == InventoryWriteStatus::Unconfirmed);
        CHECK(session.staged == 1 && session.abandons == 1);
        CHECK(session.commits == (fault == Fault::AckLost || fault == Fault::CommitFailed ? 1u : 0u));
        CHECK(session.durable == (fault == Fault::AckLost));
    }
}
}

int main()
{
    HappyPath();
    CustodyAndUnknown();
    Unconfirmed();
    std::cout << "durable writer admission: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
