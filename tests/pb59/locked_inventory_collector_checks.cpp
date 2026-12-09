#include "PB59MySqlRecoveryStatusOwner.h"
#include "PB59CallerBoundRecoveryStatus.h"
#include "PB59MySqlRestartGrantClearance.h"
#include "PB59SignedTerminalRecovery.h"
#include "fixtures/PB59Ed25519Fixture.h"
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace InventoryCollector;
namespace Status = RecoveryProof;
namespace Snapshot = Status::UnchangedSnapshotDetail;
namespace Restart = Status::RestartSnapshotDetail;

constexpr ClearanceTransaction Transaction{{17}, 61, 9};
constexpr std::string_view PrimaryUuid = "555555555555555555555555555555555555";
constexpr std::uint32_t Owner = 45;
constexpr std::uint32_t ForeignItem = 200, OrphanItem = 201, MissingItem = 202;

enum class Fault
{
    None, WrongThread, LostGuard, NewConnection, MissingRecoveryColumn, FailedRead, WrongField, WrongType,
    Overflow, EarlyEnd, Truncation, BadLength, Warning, CloseError, ZeroOwnerItem, BadCursor, MissingOwnerLink,
    ChangedOwnerLink, WrongKey, InvalidReference, MissingBinary, WrongParameterCount
};

enum class StatusCase
{
    Inventory, Held, Cleared, PartialAudit, WrongDigest, WrongEpoch, WrongGeneration, WrongPosition, WrongItems,
    ExtraItem, Child, Marker, JournalHeader, JournalMember, ReadWrite, Reconnect
};

enum class ChildCase
{
    None, Exact, Missing, Extra, WrongRoot, WrongAttempt, WrongOwner, WrongReceipt, WrongSave, OutOfOrder, WrongMember,
    ActiveOwner, ActiveItem, PartialAudit
};

enum class RestartCase
{
    None, Exact, MissingMarker, WrongMarker, InvalidMarker, WrongEpoch, WrongAllocator, OldFormat, NoPlan,
    MissingMember, ExtraMember, WrongPosition, AlteredPayload, RehashedPayload, WrongPayloadOwner, OutsideSeal
};

enum class ObserverFault
{
    None, Grant, FenceAtGrant, Identity, Engine, NoReadOnly, FinalIdentity, Rollback, FenceAtRollback, FenceAtClose
};

using WireRow = std::vector<std::optional<std::string>>;
struct FakeStatement
{
    MYSQL* handle = nullptr;
    std::string sql;
    std::vector<std::uint64_t> parameters;
    std::vector<std::string> identity;
    std::vector<WireRow> rows;
    std::array<MYSQL_FIELD, Snapshot::ChildColumns.size()> fields{};
    std::array<std::string, Snapshot::ChildColumns.size()> names;
    std::array<MYSQL_BIND, Snapshot::ChildColumns.size()> bindings{};
    unsigned width = 0;
    std::size_t cursor = 0;
    bool affected = false;
    bool scalar = false;
};

MYSQL connection{}, replacement{}, worker{}, terminalObserver{};
MYSQL_RES metadata{};
FakeStatement* current = nullptr;
Fault fault = Fault::None;
StatusCase statusCase = StatusCase::Inventory;
ChildCase childCase = ChildCase::None;
RestartCase restartCase = RestartCase::None;
ObserverFault observerFault = ObserverFault::None;
bool recordingMarker = false;
unsigned checks = 0, failures = 0, prepared = 0, closed = 0, warning = 0;
unsigned observerCloses = 0, commands = 0, identityReads = 0;
unsigned terminalReads = 0;
unsigned workerCloses = 0;
std::function<void()> onExecutionBegin;
bool workerPresent = true, terminalIncomplete = false, terminalLostAfterSnapshot = false;
unsigned nOwnerLinks = 0, ownerPages = 0;
unsigned affectedQuery;
unsigned long threadId;
bool held = true, switched = false;
std::string referenceTable, referenceKey;
std::string_view qualifiedSchema;
std::uint64_t referenceValue;
bool referenceScanned;
std::vector<std::vector<std::uint64_t>> ownerParameters;
std::set<std::uint64_t> probedItems;

void Check(bool ok, char const* expression, int line)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::cerr << "locked collector line " << line << " " << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

bool Has(std::string_view sql, std::string_view fragment)
{
    return sql.find(fragment) != std::string_view::npos;
}

struct Session
{
    MYSQL* BorrowLockedPrimary(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != Transaction || !held)
            return nullptr;
        return switched ? &replacement : &connection;
    }
};

void Reset(Fault injected = Fault::None, unsigned links = 70)
{
    CHECK(!current);
    fault = injected;
    statusCase = StatusCase::Inventory;
    childCase = ChildCase::None;
    restartCase = RestartCase::None;
    observerFault = ObserverFault::None;
    recordingMarker = false;
    prepared = closed = warning = ownerPages = 0;
    observerCloses = commands = identityReads = 0;
    terminalReads = workerCloses = 0;
    workerPresent = true;
    terminalIncomplete = terminalLostAfterSnapshot = false;
    affectedQuery = 1;
    held = true;
    switched = false;
    connection.server_status = 0;
    worker.server_status = terminalObserver.server_status = SERVER_STATUS_AUTOCOMMIT;
    nOwnerLinks = links;
    threadId = Transaction.connection;
    if (fault == Fault::WrongThread)
        ++threadId;
    referenceTable.clear();
    referenceKey.clear();
    qualifiedSchema = {};
    referenceValue = 0;
    referenceScanned = false;
    ownerParameters.clear();
    probedItems.clear();
}

template<std::size_t N>
void Project(FakeStatement& stmt, std::array<QueryColumn, N> const& columns)
{
    stmt.width = N;
    for (std::size_t index = 0; index < columns.size(); ++index)
    {
        stmt.names[index] = columns[index].name;
        auto& field = stmt.fields[index];
        field.name = stmt.names[index].data();
        field.name_length = static_cast<unsigned int>(stmt.names[index].size());
        field.type = MYSQL_TYPE_BLOB;
        field.charsetnr = 63;
        CHECK(stmt.sql.find("AS `" + stmt.names[index] + "`") != std::string::npos);
    }
}

WireRow Link(std::uint64_t key, unsigned owner)
{
    return {std::to_string(owner), "0", std::to_string(key % 128), std::to_string(key)};
}

bool HasOwnerItem(std::uint64_t key)
{
    return key >= 1 && key <= nOwnerLinks;
}

void PopulateOwnerPage(FakeStatement& stmt)
{
    CHECK(Has(stmt.sql, "ORDER BY character_inventory.item"));
    Project(stmt, LinkProjection);
    ++ownerPages;
    ownerParameters.push_back(stmt.parameters);
    bool const first = !Has(stmt.sql, "item > ?");
    CHECK(stmt.parameters.size() == (first ? 2u : 3u));
    CHECK(stmt.parameters.front() == Owner && stmt.parameters.back() == PageSize);
    if (stmt.affected && fault == Fault::ZeroOwnerItem)
        stmt.rows.push_back(Link(0, Owner));

    auto const cursor = first ? 0 : stmt.parameters[1];
    for (auto i = cursor + 1; i <= nOwnerLinks && stmt.rows.size() < PageSize; ++i)
        stmt.rows.push_back(Link(i, Owner));
    if (fault == Fault::BadCursor && !first)
        stmt.rows.front() = Link(cursor, Owner);
    if (stmt.affected && fault == Fault::Overflow)
        stmt.rows.push_back(Link(nOwnerLinks + 1, Owner));
}

void PopulateByKey(FakeStatement& stmt, std::string_view table, std::span<std::uint64_t const> keys)
{
    CHECK(stmt.parameters.back() == keys.size() + 1);
    CHECK(std::ranges::is_sorted(keys) && keys.size() <= PageSize);
    if (table == "character_inventory")
    {
        CHECK(Has(stmt.sql, " WHERE item IN ("));
        Project(stmt, LinkProjection);
        for (auto key : keys)
        {
            probedItems.insert(key);
            if (key == ForeignItem)
                stmt.rows.push_back(Link(key, Owner + 1));
            if (HasOwnerItem(key) && (fault != Fault::MissingOwnerLink || key != 1))
                stmt.rows.push_back(Link(key, Owner));
        }
        if (fault == Fault::ChangedOwnerLink && !stmt.rows.empty())
            stmt.rows.front()[2] = "254";
        if (fault == Fault::WrongKey && !stmt.rows.empty())
            stmt.rows.front()[3] = "32768";
    }
    else if (table == "item_instance")
    {
        CHECK(Has(stmt.sql, " WHERE guid IN ("));
        Project(stmt, InstanceProjection);
        for (auto key : keys)
            if (HasOwnerItem(key) || key == OrphanItem || key == ForeignItem)
                stmt.rows.push_back({std::to_string(key), "10", key == ForeignItem ? "46" : "45", "0", "0",
                    "3", "-1", {}, {}, "0 0", "-2", "123", "7", std::string("text\0x", 6)});
    }
    else
    {
        CHECK(table == "character_gifts" && Has(stmt.sql, " WHERE item_guid IN ("));
        Project(stmt, GiftProjection);
        for (auto key : keys)
            if (key == OrphanItem)
                stmt.rows.push_back({std::to_string(key), "45", "14", "2"});
    }
}

void PopulateReference(FakeStatement& stmt, std::string_view table, std::span<std::uint64_t const> keys)
{
    CHECK(stmt.parameters.back() == 1u);
    auto begin = stmt.sql.find('`') + 1;
    auto name = std::string_view(stmt.sql).substr(begin, stmt.sql.find('`', begin) - begin);
    CHECK(name != "Guid");
    Project(stmt, std::array{QueryColumn{name, 20}});
    if (table == "recovery_item")
        CHECK(name == "ItemGuid");
    if (Has(stmt.sql, "guid <> ?"))
    {
        CHECK(table == "character_inventory" && name == "bag" && !keys.empty());
        CHECK(keys.back() == Owner);
        keys = keys.first(keys.size() - 1);
    }
    if (table == referenceTable && name == referenceKey)
    {
        referenceScanned = referenceScanned || std::ranges::binary_search(keys, referenceValue);
        if (referenceScanned && std::ranges::binary_search(keys, referenceValue))
            stmt.rows.push_back({std::to_string(referenceValue)});
        if (fault == Fault::InvalidReference)
            stmt.rows.push_back({"99999"});
    }
}

std::optional<WholeInventoryObservation> Scan(std::span<std::uint32_t const> keys)
{
    Session session;
    auto result = ReadLockedMySqlInventory(session, Transaction, Owner, keys, qualifiedSchema);
    CHECK(!current && prepared == closed);
    return result;
}

Status::StartupFence constexpr StatusFence{{5, 2, {225}}, {33}, 44};
Attempt constexpr StatusRoot{6, 7};
ClearanceDigest constexpr ReviewDigest{231};
ClearanceDigest auditDigest = ReviewDigest;
ClearanceDigest constexpr PreviousReview{232};
AllocatorIncarnation constexpr RestartAllocator{75};
std::uint64_t constexpr PlanSerial = 19;

template<std::size_t N>
std::string Bytes(std::array<std::uint8_t, N> const& data)
{
    return {reinterpret_cast<char const*>(data.data()), data.size()};
}

LockedGrantJournal::Member FixtureJournal(RestartCase scenario)
{
    GrantStorageRow row;
    row.owner = scenario == RestartCase::WrongPayloadOwner ? 46 : 45;
    row.item = 200;
    row.entry = 25;
    row.charges = "0";
    row.enchantments = "0 0";
    if (scenario == RestartCase::AlteredPayload || scenario == RestartCase::RehashedPayload)
        row.flags = 1;
    return {row.item, GrantJournalCodec::Encode(row).value()};
}

ClearanceDigest FixtureDigest(RestartCase scenario = RestartCase::Exact)
{
    auto const member = FixtureJournal(scenario);
    return GrantJournalCodec::Digest(StatusFence.scope, StatusRoot, RestartAllocator,
        std::span(&member, 1), GrantJournalFormat, PlanSerial).value();
}

bool PopulateRestartEvidence(FakeStatement& stmt, std::string_view table)
{
    if (table == "pb59_custody_grant_set")
    {
        CHECK(stmt.parameters.back() == 2);
        Project(stmt, Restart::SealColumns);
        stmt.rows = {{Bytes(RestartAllocator), "2"}};
    }
    else if (table == "pb59_custody_grant_candidate")
    {
        CHECK(stmt.parameters.back() == 3 && Has(stmt.sql, "ORDER BY pb59_custody_grant_candidate.`position`"));
        Project(stmt, Restart::CandidateColumns);
        stmt.rows = restartCase == RestartCase::OutsideSeal
            ? std::vector<WireRow>{{"0", "201"}, {"1", "202"}}
            : std::vector<WireRow>{{"0", "200"}, {"1", "201"}};
    }
    else if (table == "pb59_custody_grant_write_set")
    {
        CHECK(stmt.parameters.back() == 2);
        Project(stmt, Restart::JournalColumns);
        stmt.rows = {{Bytes(restartCase == RestartCase::WrongEpoch ? RestoreEpoch{18} : StatusFence.scope.epoch),
            Bytes(restartCase == RestartCase::WrongAllocator ? AllocatorIncarnation{19} : RestartAllocator),
            Bytes(FixtureDigest(restartCase == RestartCase::RehashedPayload ? restartCase : RestartCase::Exact)),
            restartCase == RestartCase::OldFormat ? "1" : "2", "1", restartCase == RestartCase::NoPlan ? "0" : "19"}};
    }
    else if (table == "pb59_custody_grant_write_member")
    {
        CHECK(stmt.parameters.back() == 2 && Has(stmt.sql, "ORDER BY pb59_custody_grant_write_member.`position`"));
        Project(stmt, Restart::JournalMemberColumns);
        if (restartCase != RestartCase::MissingMember)
            stmt.rows = {{restartCase == RestartCase::WrongPosition ? "1" : "0", "200",
                FixtureJournal(restartCase).payload}};
        if (restartCase == RestartCase::ExtraMember)
            stmt.rows.push_back({"1", "201", FixtureJournal(RestartCase::Exact).payload});
    }
    else if (table == "pb59_custody_restart_marker")
    {
        CHECK(stmt.parameters.back() == 2);
        Project(stmt, Restart::MarkerColumns);
        auto const digest = recordingMarker ? ReviewDigest : PreviousReview;
        if (restartCase != RestartCase::MissingMarker)
            stmt.rows = {{Bytes(StatusFence.scope.epoch), Bytes(RestartAllocator), Bytes(FixtureDigest()),
                Bytes(restartCase == RestartCase::WrongMarker ? ClearanceDigest{99} : digest),
                restartCase == RestartCase::InvalidMarker ? "" : "fixture-operator"}};
    }
    else
        return false;
    return true;
}

void PopulateStatus(FakeStatement& stmt, std::string_view table)
{
    if (table == "pb59_custody_store")
    {
        CHECK(stmt.parameters == std::vector<std::uint64_t>{5, 2, 2});
        Project(stmt, Snapshot::StoreColumns);
        stmt.rows.push_back({statusCase == StatusCase::WrongGeneration ? "5" : "8", "1",
            statusCase == StatusCase::WrongEpoch ? Bytes(RestoreEpoch{12}) : Bytes(StatusFence.scope.epoch)});
        return;
    }
    CHECK(stmt.parameters.size() == 5 && stmt.parameters[0] == 5 && stmt.parameters[1] == 2 &&
        stmt.parameters[2] == 6);
    bool const childKeys = stmt.parameters[3] == 8;
    CHECK(stmt.parameters[3] == 7 || (childKeys && childCase != ChildCase::None &&
        (table == "pb59_custody_member" || table == "pb59_custody_active_owner" ||
            table == "pb59_custody_active_item")));
    if (restartCase != RestartCase::None && PopulateRestartEvidence(stmt, table))
        return;
    bool const hasAudit = statusCase == StatusCase::Cleared || statusCase == StatusCase::PartialAudit ||
        statusCase == StatusCase::WrongDigest;
    if (table == "pb59_custody_attempt" && !Has(stmt.sql, "AND root_generation = ?"))
    {
        CHECK(stmt.parameters.back() == 2);
        Project(stmt, Snapshot::RootColumns);
        WireRow root{"1", {}, {}, "45", "44", "43", "42", "41", "40", "2", {}, {}, {}, {}, {}, {}, {}};
        if (hasAudit)
        {
            root[13] = "2026-12-05 00:00:00.000000";
            root[14] = "fixture-operator";
            root[15] = restartCase != RestartCase::None ? "3" : childCase != ChildCase::None ? "2" : "1";
            if (statusCase != StatusCase::PartialAudit)
                root[16] = statusCase == StatusCase::WrongDigest ? Bytes(ClearanceDigest{192}) : Bytes(auditDigest);
        }
        stmt.rows.push_back(std::move(root));
    }
    else if (table == "pb59_custody_attempt" && childCase != ChildCase::None)
    {
        CHECK(stmt.parameters.back() == 2 && Has(stmt.sql, "AND root_generation = ? AND root_ordinal = ?"));
        Project(stmt, Snapshot::ChildColumns);
        WireRow child{"2", "6", childCase == ChildCase::WrongRoot ? "9" : "7",
            childCase == ChildCase::WrongOwner ? "46" : "45", "44", "43", "52", "51", "50", "2",
            "4", childCase == ChildCase::WrongReceipt ? "13" : "12", childCase == ChildCase::WrongSave ? "87" : "89",
            {}, {}, {}, {}, "6", childCase == ChildCase::WrongAttempt ? "7" : "8"};
        if (childCase == ChildCase::PartialAudit)
            child[14] = "fixture-operator";
        if (childCase != ChildCase::Missing)
            stmt.rows.push_back(child);
        if (childCase == ChildCase::Extra)
        {
            child.back() = "9";
            stmt.rows.push_back(std::move(child));
        }
    }
    else if (table == "pb59_custody_member")
    {
        CHECK(stmt.parameters.back() == 3 && Has(stmt.sql, "ORDER BY pb59_custody_member.`position`"));
        Project(stmt, Snapshot::MemberColumns);
        if (childKeys)
            stmt.rows = {{childCase == ChildCase::OutOfOrder ? "1" : "0",
                childCase == ChildCase::WrongMember ? "202" : "101"}, {"1", "100"}};
        else
            stmt.rows = {{statusCase == StatusCase::WrongPosition ? "1" : "0", "100"},
                {"1", statusCase == StatusCase::WrongItems ? "202" : "101"}};
        if (statusCase == StatusCase::ExtraItem)
            stmt.rows.push_back({"2", "102"});
    }
    else if (table == "pb59_custody_active_owner")
    {
        CHECK(stmt.parameters.back() == (childKeys ? 1u : 2u));
        Project(stmt, Snapshot::OwnerColumn);
        if (childKeys ? childCase == ChildCase::ActiveOwner : !hasAudit)
            stmt.rows.push_back({"45"});
    }
    else if (table == "pb59_custody_active_item")
    {
        CHECK(stmt.parameters.back() == (childKeys ? 1 : MaximumMembers + 1));
        Project(stmt, Snapshot::ItemColumn);
        if (childKeys && childCase == ChildCase::ActiveItem)
            stmt.rows.push_back({"101"});
        if (!childKeys && !hasAudit)
            stmt.rows = {{"101"}, {"100"}};
    }
    else
    {
        CHECK(stmt.parameters.back() == 1);
        Project(stmt, Snapshot::ArtifactColumn);
        if ((table == "pb59_custody_attempt" && statusCase == StatusCase::Child) ||
            (table == "pb59_custody_restart_marker" && statusCase == StatusCase::Marker) ||
            (table == "pb59_custody_grant_write_set" && statusCase == StatusCase::JournalHeader) ||
            (table == "pb59_custody_grant_write_member" && statusCase == StatusCase::JournalMember))
            stmt.rows.push_back({"8"});
    }
}

struct StatusSession : Session
{
    Status::ReconciliationAttempt expected{
        {{StatusFence.scope, StatusRoot}, Status::Purpose::ClearUnchanged, "fixture-operator", {1}, ReviewDigest, {}},
        {45, 44, 43, 42, 41, 40, {100, 101}}, {}, {}, {{{18}, 62, 10}, {22}, StatusFence.timeline}};
    bool terminal = true;
    ClearanceTransaction observer = Transaction;

    [[nodiscard]] std::optional<Status::StartupFence> CurrentStatusFence() noexcept
    {
        return held ? std::optional(StatusFence) : std::nullopt;
    }
    [[nodiscard]] MYSQL* BorrowReadOnlyStatus(ClearanceTransaction const& transaction) noexcept
    {
        return BorrowLockedPrimary(transaction);
    }
    [[nodiscard]] std::optional<Status::ReconciliationAttempt> ReadAuthenticatedAttempt(Status::GatewayRequest const&)
    {
        return expected;
    }
    [[nodiscard]] bool ExecutionFencedAndTerminal(Status::ReconciliationAttempt const&) { return terminal; }
    [[nodiscard]] std::optional<Status::CustodyStatusSnapshot> ReadPrimarySnapshot(
        Status::ReconciliationAttempt const& attempt)
    {
        auto const purpose = attempt.approved.purpose;
        std::optional<Status::CustodyStatusSnapshot> result;
        if (purpose == Status::Purpose::ClearUnchanged)
            result = Status::ReadNativeUnchangedRecoverySnapshot(*this, observer, StatusFence, attempt);
        else if (purpose == Status::Purpose::ClearRecovered)
            result = Status::ReadNativeLegacyRecoverySnapshot(*this, observer, StatusFence, attempt);
        else
            result = Status::ReadNativeRestartRecoverySnapshot(*this, observer, StatusFence, attempt);
        CHECK(!current && prepared == closed);
        return result;
    }
};

void ResetStatus(StatusCase scenario, Fault injected = Fault::None)
{
    Reset(injected);
    statusCase = scenario;
    auditDigest = ReviewDigest;
    connection.server_status = SERVER_STATUS_IN_TRANS;
    if (scenario != StatusCase::ReadWrite)
        connection.server_status |= SERVER_STATUS_IN_TRANS_READONLY;
}

void CheckRecoverySnapshot()
{
    using Result = Status::ReconciliationResult;
    StatusSession session;
    Status::RecoveryStatusReader reader(session);
    Status::GatewayRequest const query{session.expected.approved.target, session.expected.approved.purpose,
        session.expected.approved.approval};
    ResetStatus(StatusCase::Held);
    CHECK(reader.Inspect(query) == Result::StillHeld && prepared == 9);
    ResetStatus(StatusCase::Cleared);
    CHECK(reader.Inspect(query) == Result::MatchingDurableSuccess && prepared == 9);
    for (auto scenario : {StatusCase::PartialAudit, StatusCase::WrongDigest, StatusCase::WrongEpoch,
            StatusCase::WrongGeneration, StatusCase::WrongPosition, StatusCase::WrongItems, StatusCase::ExtraItem,
            StatusCase::Child, StatusCase::Marker, StatusCase::JournalHeader, StatusCase::JournalMember,
            StatusCase::ReadWrite, StatusCase::Reconnect})
    {
        ResetStatus(scenario);
        CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown);
    }
    for (auto injected : {Fault::WrongThread, Fault::LostGuard, Fault::NewConnection, Fault::WrongField,
            Fault::Truncation, Fault::BadLength, Fault::Warning, Fault::CloseError})
    {
        ResetStatus(StatusCase::Cleared, injected);
        CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown);
    }
    ResetStatus(StatusCase::Held);
    session.terminal = false;
    CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown && prepared == 0);
    session.terminal = true;
    session.observer.connection = session.expected.execution.transaction.connection;
    CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown && prepared == 0);
    session.observer = Transaction;
    auto wrong = session.expected;
    wrong.approved.purpose = Status::Purpose::ClearRecovered;
    CHECK(!session.ReadPrimarySnapshot(wrong) && prepared == 0);
}

void CheckRecoveredSnapshot()
{
    using Result = Status::ReconciliationResult;
    StatusSession session;
    session.expected.approved.purpose = Status::Purpose::ClearRecovered;
    session.expected.child = InventoryReviewBinding::Child{{6, 8}, StatusRoot,
        {45, 44, 43, 52, 51, 50, {101, 100}}, 4, 12, 89};
    Status::RecoveryStatusReader reader(session);
    Status::GatewayRequest const query{session.expected.approved.target, session.expected.approved.purpose,
        session.expected.approved.approval};

    ResetStatus(StatusCase::Held);
    childCase = ChildCase::Exact;
    CHECK(reader.Inspect(query) == Result::StillHeld && prepared == 12);
    ResetStatus(StatusCase::Cleared);
    childCase = ChildCase::Exact;
    CHECK(reader.Inspect(query) == Result::MatchingDurableSuccess && prepared == 12);
    for (auto scenario : {ChildCase::Missing, ChildCase::Extra, ChildCase::WrongRoot, ChildCase::WrongAttempt,
            ChildCase::WrongOwner, ChildCase::WrongReceipt, ChildCase::WrongSave, ChildCase::OutOfOrder,
            ChildCase::WrongMember, ChildCase::ActiveOwner, ChildCase::ActiveItem, ChildCase::PartialAudit})
    {
        ResetStatus(StatusCase::Cleared);
        childCase = scenario;
        CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown);
    }
    for (auto artifact : {StatusCase::Marker, StatusCase::JournalHeader, StatusCase::JournalMember})
    {
        ResetStatus(artifact);
        childCase = ChildCase::Exact;
        CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown);
    }
    ResetStatus(StatusCase::Cleared, Fault::LostGuard);
    childCase = ChildCase::Exact;
    affectedQuery = 5;
    CHECK(reader.Inspect(query) == Result::ConflictingOrUnknown);
}

void CheckRestartSnapshot()
{
    using Result = Status::ReconciliationResult;
    StatusSession session;
    auto const& target = session.expected.approved.target;
    session.expected.journal = Status::Materialization{target, session.expected.original, RestartAllocator,
        {200, 201}, {200}, FixtureDigest(), PlanSerial};
    session.expected.approved.purpose = Status::Purpose::RecordRestartMarker;
    Status::RecoveryStatusReader reader(session);
    Status::GatewayRequest request{target, session.expected.approved.purpose, session.expected.approved.approval};

    ResetStatus(StatusCase::Held);
    restartCase = RestartCase::Exact;
    recordingMarker = true;
    CHECK(reader.Inspect(request) == Result::MatchingDurableSuccess && prepared == 11);
    ResetStatus(StatusCase::Held);
    restartCase = RestartCase::MissingMarker;
    recordingMarker = true;
    CHECK(reader.Inspect(request) == Result::StillHeld && prepared == 11);

    request.purpose = session.expected.approved.purpose = Status::Purpose::ClearRestart;
    session.expected.approved.marker = RecordedRestartGrantMarker{
        StatusFence.scope, StatusRoot, RestartAllocator, FixtureDigest(), PreviousReview, "fixture-operator"};
    ResetStatus(StatusCase::Held);
    restartCase = RestartCase::Exact;
    CHECK(reader.Inspect(request) == Result::StillHeld && prepared == 11);
    ResetStatus(StatusCase::Cleared);
    restartCase = RestartCase::Exact;
    CHECK(reader.Inspect(request) == Result::MatchingDurableSuccess && prepared == 11);

    for (auto scenario : {RestartCase::MissingMarker, RestartCase::WrongMarker, RestartCase::InvalidMarker,
            RestartCase::WrongEpoch, RestartCase::WrongAllocator, RestartCase::OldFormat, RestartCase::NoPlan,
            RestartCase::MissingMember, RestartCase::ExtraMember, RestartCase::WrongPosition,
            RestartCase::AlteredPayload, RestartCase::RehashedPayload, RestartCase::WrongPayloadOwner,
            RestartCase::OutsideSeal})
    {
        ResetStatus(StatusCase::Cleared);
        restartCase = scenario;
        CHECK(reader.Inspect(request) == Result::ConflictingOrUnknown);
    }
    ResetStatus(StatusCase::Child);
    restartCase = RestartCase::Exact;
    CHECK(reader.Inspect(request) == Result::ConflictingOrUnknown && prepared == 4);
    ResetStatus(StatusCase::Cleared, Fault::LostGuard);
    restartCase = RestartCase::Exact;
    affectedQuery = 8;
    CHECK(reader.Inspect(request) == Result::ConflictingOrUnknown);
}

struct ObserverAuthority
{
    unsigned audits = 0;

    [[nodiscard]] std::optional<Status::StartupFence> CurrentStatusFence() noexcept
    {
        return held ? std::optional(StatusFence) : std::nullopt;
    }

    [[nodiscard]] GrantIsolation CheckReadOnlyGrantAndSchema(Status::MySqlCustodyObserverSettings const& settings)
        noexcept
    {
        ++audits;
        CHECK(settings.fence == StatusFence && settings.connectionId == Transaction.connection);
        if (observerFault == ObserverFault::FenceAtGrant)
            held = false;
        return observerFault == ObserverFault::Grant ? GrantIsolation::Refused : GrantIsolation::Accepted;
    }
};

void CheckOwnedStatusSnapshot()
{
    StatusSession legacy;
    auto restart = legacy.expected;
    restart.approved.purpose = Status::Purpose::RecordRestartMarker;
    restart.journal = Status::Materialization{restart.approved.target, restart.original, RestartAllocator,
        {200, 201}, {200}, FixtureDigest(), PlanSerial};
    auto const read = [&](Status::ReconciliationAttempt const& attempt, bool expect, unsigned expectedCommands,
        unsigned expectedAudits = 1)
    {
        ObserverAuthority authority;
        connection.server_status = SERVER_STATUS_AUTOCOMMIT;
        Status::MySqlRecoveryStatusSession session{MySqlCustodyConnection::Connection(&connection),
            {StatusFence, Transaction.connection, "test_custody", std::string(PrimaryUuid),
                "observer@local", "status_role"},
            Transaction, authority};
        auto const snapshot = session.ReadPrimaryStatusSnapshot(attempt, StatusFence);
        CHECK(snapshot.has_value() == expect);
        if (snapshot)
            CHECK(snapshot->target == attempt.approved.target && snapshot->journal == attempt.journal);
        CHECK(authority.audits == expectedAudits && commands == expectedCommands);
        CHECK(observerCloses == 1 && prepared == closed && !current);
        auto const statementCount = prepared;
        CHECK(!session.ReadPrimaryStatusSnapshot(attempt, StatusFence));
        CHECK(observerCloses == 1 && prepared == statementCount);
    };
    ResetStatus(StatusCase::Held);
    read(legacy.expected, true, 3);
    CHECK(identityReads == 3);
    ResetStatus(StatusCase::Held);
    restartCase = RestartCase::Exact;
    recordingMarker = true;
    read(restart, true, 3);
    CHECK(identityReads == 3);

    for (auto const& [scenario, expectedCommands] : {std::pair{ObserverFault::Grant, 0u},
            std::pair{ObserverFault::FenceAtGrant, 0u}, std::pair{ObserverFault::Identity, 0u},
            std::pair{ObserverFault::Engine, 2u},
            std::pair{ObserverFault::NoReadOnly, 2u}, std::pair{ObserverFault::FinalIdentity, 2u},
            std::pair{ObserverFault::Rollback, 3u}, std::pair{ObserverFault::FenceAtRollback, 3u},
            std::pair{ObserverFault::FenceAtClose, 3u}})
    {
        ResetStatus(StatusCase::Held);
        observerFault = scenario;
        read(legacy.expected, false, expectedCommands);
    }
    ResetStatus(StatusCase::Held, Fault::LostGuard);
    affectedQuery = 4;
    read(legacy.expected, false, 2);
    ResetStatus(StatusCase::Reconnect);
    read(legacy.expected, false, 0);
    ResetStatus(StatusCase::Held);
    auto sameConnection = legacy.expected;
    sameConnection.execution.transaction.connection = Transaction.connection;
    read(sameConnection, false, 0, 0);
}

enum class StatusOwnerCase
{
    Success, WrongCaller, RevokedCaller, NoReceipt, WrongReceipt, NoBind, LiveWorker, Incomplete,
    SharedObserver, StaleObserver, LostTerminal, ExpiredGrant, FutureGrant, ChangedGrant, ChangedSession,
    WrongGrant, WrongBundle, Cleared
};

struct StatusRecords : ObserverAuthority
{
    Status::SignedStatusEvidence evidence;
    Status::RecoveryStatusReadGrant grant;
    StatusOwnerCase scenario;
    unsigned evidenceReads = 0;
    std::array<std::optional<Status::SignedTerminalRecoveryEvidence>, 2> terminalEvidence{};
    unsigned terminalEvidenceReads = 0;
    Status::RecoverySettlementAuthority* revokeDuringObservation = nullptr;

    [[nodiscard]] std::optional<Status::RecoveryStatusCaller> CurrentStatusCaller() noexcept
    {
        auto caller = grant.caller;
        if (scenario == StatusOwnerCase::WrongCaller)
            ++caller.principal[0];
        if (scenario == StatusOwnerCase::ChangedSession && evidenceReads)
            ++caller.session[0];
        return caller;
    }

    [[nodiscard]] std::uint64_t StatusTime() noexcept { return 50; }

    [[nodiscard]] std::optional<Status::RecoveryStatusReadGrant> ReadCurrentStatusGrant(
        Status::RecoveryStatusCaller const&, Status::GatewayRequest const&, Status::StartupFence const&) noexcept
    {
        if (scenario == StatusOwnerCase::RevokedCaller && observerCloses)
            return std::nullopt;
        auto current = grant;
        if (scenario == StatusOwnerCase::ChangedGrant && evidenceReads)
            ++current.revision[0];
        return current;
    }

    [[nodiscard]] std::optional<Status::SignedStatusEvidence> ReadSignedStatusEvidence(
        Status::RecoveryStatusReadGrant const& presented,
        Status::StartupFence const&)
    {
        ++evidenceReads;
        CHECK(presented == grant);
        return evidence;
    }

    [[nodiscard]] std::optional<Status::SignedTerminalRecoveryEvidence> ReadSignedTerminalEvidence(
        Status::RecoveryStatusReadGrant const& presented, Status::StartupFence const&)
    {
        CHECK(presented == grant);
        auto const index = terminalEvidenceReads++;
        if (index == 1 && revokeDuringObservation)
            revokeDuringObservation->Revoke();
        return index < terminalEvidence.size() ? terminalEvidence[index] : std::nullopt;
    }
};

static_assert(!Status::DurableStatusOwner<
    Status::MySqlRecoveryStatusOwner<Status::CallerBoundRecoveryStatusProvider<StatusRecords>>>);

void CheckSettlementRevocation(Status::RecoverySettlementGrant const& grant)
{
    using namespace Status;
    RecoverySettlementAuthority authority(grant, [] { return 50; });
    auto lease = authority.Acquire(grant.target);
    CHECK(lease.has_value());
    std::promise<void> ready;
    auto started = ready.get_future();
    auto revoker = std::async(std::launch::async, [&]
    {
        ready.set_value();
        authority.Revoke();
    });
    started.wait();
    CHECK(revoker.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    CHECK(lease && lease->Current());
    lease.reset();
    revoker.get();
    CHECK(!authority.Acquire(grant.target));
}

void CheckRetainedStatusOwner(StatusRecords const& baseRecords, Status::SpentApproval const& spend,
    Status::DurableApprovalLedger const& ledger, Status::MySqlRecoveryPrimary const& primary,
    Status::PinnedEvidenceKey const& reviewKey, Status::AuthorityEvidenceKeys const& keys,
    Status::TerminalRecoveryWitness const& witness, char const* ledgerPath, StatusCase snapshot)
{
    using namespace Status;
    auto const& request = baseRecords.grant.request;
    Test::Ed25519Fixture const terminalSigner(23);
    auto const issuer = keys.spentApproval.identity;
    ReviewIssuer const terminalIssuer{{72}, 1};
    auto const terminalKey = terminalSigner.Pinned(terminalIssuer);
    CHECK(terminalKey.has_value());
    if (!terminalKey)
        return;
    auto const sign = [&](TerminalRecoveryWitness const& proof)
    {
        auto const bytes = EncodeTerminalRecoveryWitness(proof, terminalIssuer);
        CHECK(bytes.has_value());
        auto const payload = bytes.value_or("");
        return SignedTerminalRecoveryEvidence{
            proof, {terminalIssuer, terminalSigner.Sign(payload), EvidenceDigest(payload).value_or(ClearanceDigest{})}};
    };
    auto const exact = sign(witness);
    auto const observed = snapshot == StatusCase::Cleared ? ReconciliationResult::MatchingDurableSuccess :
        ReconciliationResult::StillHeld;
    auto const run = [&](std::optional<SignedTerminalRecoveryEvidence> first,
        std::optional<SignedTerminalRecoveryEvidence> second, DurableApprovalLedger const& store,
        ReconciliationResult result, unsigned expectedReads, unsigned expectedSnapshots,
        StatusOwnerCase scenario = StatusOwnerCase::Success)
    {
        ResetStatus(snapshot);
        auditDigest = spend.binding.reviewDigest;
        connection.server_status = SERVER_STATUS_AUTOCOMMIT;
        terminalIncomplete = true;
        StatusRecords records{{}, baseRecords.evidence, baseRecords.grant, scenario};
        records.terminalEvidence = {std::move(first), std::move(second)};
        CallerBoundRecoveryStatusProvider authority(records);
        MySqlRecoveryStatusOwner owner(authority, *terminalKey, MySqlCustodyConnection::Connection(&connection),
            {StatusFence, Transaction.connection, "test_custody", primary.serverUuid, "observer@local", "status_role"},
            Transaction);
        CHECK(owner.Inspect(request, store, request.purpose, reviewKey, keys) == result);
        CHECK(records.terminalEvidenceReads == expectedReads && records.audits == expectedSnapshots);
        CHECK(observerCloses == 1 && terminalReads == 0 && !current);
        CHECK(owner.Inspect(request, store, request.purpose, reviewKey, keys) ==
            ReconciliationResult::ConflictingOrUnknown);
        CHECK(observerCloses == 1 && records.terminalEvidenceReads == expectedReads);
    };

    constexpr auto unknown = ReconciliationResult::ConflictingOrUnknown;
    run(exact, exact, ledger, observed, 2, 1);
    run(std::nullopt, exact, ledger, unknown, 1, 0);
    run(exact, std::nullopt, ledger, unknown, 2, 1);
    run(exact, exact, ledger, unknown, 1, 1, StatusOwnerCase::RevokedCaller);

    auto changed = witness;
    ++changed.observedAt;
    run(exact, sign(changed), ledger, unknown, 2, 1);
    changed = witness;
    changed.observedAt = 51;
    run(sign(changed), exact, ledger, unknown, 1, 0);
    changed = witness;
    changed.physical.observerConnection = Transaction.connection;
    run(sign(changed), exact, ledger, unknown, 1, 0);
    changed = witness;
    changed.physical.primary.serverUuid[0] = '8';
    run(sign(changed), exact, ledger, unknown, 1, 0);

    auto otherSpend = spend;
    ++otherSpend.expiresAt;
    auto const otherWitness = BindTerminalRecoveryWitness(witness.physical, otherSpend, issuer, witness.observedAt);
    CHECK(otherWitness.has_value());
    if (otherWitness)
        run(sign(*otherWitness), exact, ledger, unknown, 1, 0);
    auto badSignature = exact;
    badSignature.signature.bytes.clear();
    run(std::move(badSignature), exact, ledger, unknown, 1, 0);

    DurableApprovalLedger const noReceipt("", {61});
    run(exact, exact, noReceipt, unknown, 0, 0);

    using Result = ApprovalReconciliation;
    auto const canonical = EncodeSpentApproval(spend, issuer).value_or("");
    auto const digest = EvidenceDigest(canonical).value_or(ClearanceDigest{});
    RecoverySettlementGrant const grant{{baseRecords.grant.caller, request, StatusFence, digest}, 49, 51};
    CheckSettlementRevocation(grant);
    auto const settle = [&](RecoverySettlementAuthority& settlement, SpentApproval const& requestedSpend,
        Result expected, unsigned evidenceReads, bool revoke = false, bool hasTerminalEvidence = true,
        StatusOwnerCase scenario = StatusOwnerCase::Success)
    {
        ResetStatus(snapshot);
        auditDigest = spend.binding.reviewDigest;
        connection.server_status = SERVER_STATUS_AUTOCOMMIT;
        StatusRecords records{{}, baseRecords.evidence, baseRecords.grant, scenario};
        if (hasTerminalEvidence)
            records.terminalEvidence = {exact, exact};
        if (revoke)
            records.revokeDuringObservation = &settlement;
        CallerBoundRecoveryStatusProvider authority(records);
        MySqlRecoveryStatusOwner owner(authority, *terminalKey, MySqlCustodyConnection::Connection(&connection),
            {StatusFence, Transaction.connection, "test_custody", primary.serverUuid, "observer@local", "status_role"},
            Transaction);
        CHECK(owner.Settle(requestedSpend, ledger, settlement, request.purpose, reviewKey, keys) == expected);
        CHECK(observerCloses == 1 && records.evidenceReads == evidenceReads);
        CHECK(owner.Settle(spend, ledger, settlement, request.purpose, reviewKey, keys) == Result::Refused);
        CHECK(observerCloses == 1 && records.evidenceReads == evidenceReads);
    };

    RecoverySettlementAuthority valid(grant, [] { return 50; });
    RecoverySettlementAuthority expired(grant, [] { return 51; });
    settle(expired, spend, Result::Refused, 0);
    for (auto mutation : {0, 1, 2, 3})
    {
        auto mismatch = grant;
        switch (mutation)
        {
            case 0: ++mismatch.target.caller.session[0]; break;
            case 1: ++mismatch.target.request.approval[0]; break;
            case 2: ++mismatch.target.fence.token; break;
            case 3: ++mismatch.target.spendDigest[0]; break;
        }
        RecoverySettlementAuthority wrong(mismatch, [] { return 50; });
        settle(wrong, spend, Result::Refused, 0);
    }
    settle(valid, otherSpend, Result::Refused, 0);
    settle(valid, spend, Result::Refused, 1, false, false);
    settle(valid, spend, Result::Refused, 1, false, true, StatusOwnerCase::RevokedCaller);
    RecoverySettlementAuthority revoked(grant, [] { return 50; });
    settle(revoked, spend, Result::Refused, 1, true);
    RecoverySettlementAuthority expiredDuringObservation(grant, [] { return observerCloses ? 51 : 50; });
    settle(expiredDuringObservation, spend, Result::Refused, 1);
    CHECK(ledger.Read(spend, issuer) == ApprovalSpendStatus::ExactPendingSpend);

    sqlite3* raw = nullptr;
    auto const opened = sqlite3_open_v2(ledgerPath, &raw, SQLITE_OPEN_READONLY, nullptr);
    {
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> blocker(raw, sqlite3_close);
        CHECK(opened == SQLITE_OK);
        if (opened == SQLITE_OK)
        {
            CHECK(sqlite3_exec(blocker.get(), "BEGIN; SELECT 1 FROM approval_spend", nullptr, nullptr, nullptr) ==
                SQLITE_OK);
            settle(valid, spend, Result::Unconfirmed, 1);
        }
    }
    CHECK(ledger.Read(spend, issuer) == ApprovalSpendStatus::ExactPendingSpend);
    settle(valid, spend, Result::Committed, 1);
    auto const disposition = snapshot == StatusCase::Cleared ? ApprovalSpendStatus::ExactSuccess :
        ApprovalSpendStatus::ExactStillHeld;
    CHECK(ledger.Read(spend, issuer) == disposition);
    settle(valid, spend, Result::AlreadyRecorded, 0);
    settle(expired, spend, Result::Refused, 0);
}

void CheckNativeStatusOwner(char const* ledgerPath)
{
    using namespace Status;
    DurableApprovalLedger const ledger(ledgerPath, {61});
    ReviewIssuer const issuer{{71}, 1};
    Test::Ed25519Fixture const reviewer(18), spender(19);
    auto const reviewKey = reviewer.Pinned(issuer).value_or(PinnedEvidenceKey{});
    AuthorityEvidenceKeys const keys{spender.Pinned(issuer).value_or(PinnedEvidenceKey{}), {}, {}, {}, {}};
    StatusSession fixture;
    auto const& original = fixture.expected.original;
    auto const& target = fixture.expected.approved.target;
    auto const& execution = fixture.expected.execution;
    std::string const operatorId = "fixture-operator";

    for (auto const scenario : {StatusOwnerCase::Success, StatusOwnerCase::WrongCaller, StatusOwnerCase::RevokedCaller,
            StatusOwnerCase::NoReceipt, StatusOwnerCase::WrongReceipt, StatusOwnerCase::NoBind,
            StatusOwnerCase::LiveWorker, StatusOwnerCase::Incomplete, StatusOwnerCase::SharedObserver,
            StatusOwnerCase::StaleObserver, StatusOwnerCase::LostTerminal, StatusOwnerCase::ExpiredGrant,
            StatusOwnerCase::FutureGrant, StatusOwnerCase::ChangedGrant, StatusOwnerCase::ChangedSession,
            StatusOwnerCase::WrongGrant, StatusOwnerCase::WrongBundle, StatusOwnerCase::Cleared})
    {
        auto const snapshot = scenario == StatusOwnerCase::Cleared ? StatusCase::Cleared : StatusCase::Held;
        ResetStatus(snapshot);
        auto const purpose = Purpose::ClearUnchanged;
        GatewayRequest const request{target, purpose, {1, static_cast<std::uint8_t>(scenario)}};
        SpentApproval spend{{target, purpose, operatorId, request.approval, {4}, {}}, execution, 31, 32, 40};
        WholeInventoryReview review{{target.scope, target.root, original, {}, operatorId,
            Resolution::VerifiedUnchanged, spend.binding.reviewDigest}, {}, {}, {}};
        auto const reviewed = EncodeLegacyReview(spend.binding, review, issuer).value_or("");
        spend.binding.reviewDigest = review.binding.digest = EvidenceDigest(reviewed).value_or(ClearanceDigest{});
        auditDigest = spend.binding.reviewDigest;
        if (scenario != StatusOwnerCase::NoReceipt)
            CHECK(ledger.TrySpend(spend, issuer) == ApprovalSpend::Committed);
        if (scenario == StatusOwnerCase::WrongReceipt)
            ++spend.expiresAt;
        if (scenario == StatusOwnerCase::WrongBundle)
            ++spend.binding.target.root.ordinal;
        auto const spentBytes = EncodeSpentApproval(spend, issuer).value_or("");
        SignedLegacyStatusEvidence evidence{{spend, std::move(review), issuer, reviewer.Sign(reviewed), {}},
            {{issuer, spender.Sign(spentBytes), EvidenceDigest(spentBytes).value_or(ClearanceDigest{})}, {}}};
        RecoveryStatusReadGrant grant{{{13}, {15}}, request, {17}, 49, 51};
        if (scenario == StatusOwnerCase::ExpiredGrant)
            grant.validUntil = 50;
        if (scenario == StatusOwnerCase::FutureGrant)
            grant.validFrom = 51;
        if (scenario == StatusOwnerCase::WrongGrant)
            ++grant.request.approval[0];
        StatusRecords records{{}, std::move(evidence), grant, scenario};
        CallerBoundRecoveryStatusProvider authority(records);
        auto const primary = MySqlRecoveryPrimary{StatusFence.timeline, std::string(PrimaryUuid)};
        MySqlCustodyConnection executor(MySqlCustodyConnection::Connection{&worker});
        MySqlRecoveryFence physical(MySqlCustodyConnection::Connection{&terminalObserver}, primary);
        if (scenario != StatusOwnerCase::NoBind)
            CHECK(physical.Bind(executor, execution, primary));
        workerPresent = scenario == StatusOwnerCase::LiveWorker;
        terminalIncomplete = scenario == StatusOwnerCase::Incomplete;
        terminalLostAfterSnapshot = scenario == StatusOwnerCase::LostTerminal;
        if (!workerPresent)
            executor.Close();

        connection.server_status = SERVER_STATUS_AUTOCOMMIT;
        auto observer = Transaction;
        if (scenario == StatusOwnerCase::SharedObserver)
            observer.connection = 63;
        if (scenario == StatusOwnerCase::StaleObserver)
            observerFault = ObserverFault::FinalIdentity;
        MySqlRecoveryStatusOwner owner(authority, physical, MySqlCustodyConnection::Connection(&connection),
            {StatusFence, observer.connection, "test_custody", primary.serverUuid, "observer@local", "status_role"},
            observer);
        auto const result = owner.Inspect(request, ledger, purpose, reviewKey, keys);
        if (scenario == StatusOwnerCase::Cleared)
            CHECK(result == ReconciliationResult::MatchingDurableSuccess);
        else
            CHECK(result == (scenario == StatusOwnerCase::Success ? ReconciliationResult::StillHeld :
                ReconciliationResult::ConflictingOrUnknown));
        CHECK(observerCloses == 1 && !current);
        auto const snapshotExpected = scenario == StatusOwnerCase::Success || scenario == StatusOwnerCase::Cleared ||
            scenario == StatusOwnerCase::StaleObserver || scenario == StatusOwnerCase::LostTerminal ||
            scenario == StatusOwnerCase::RevokedCaller;
        CHECK(records.audits == (snapshotExpected ? 1u : 0u));
        auto const lookupExpected = scenario != StatusOwnerCase::WrongCaller &&
            scenario != StatusOwnerCase::ExpiredGrant && scenario != StatusOwnerCase::FutureGrant &&
            scenario != StatusOwnerCase::WrongGrant;
        CHECK(records.evidenceReads == (lookupExpected ? 1u : 0u));
        CHECK(owner.Inspect(request, ledger, purpose, reviewKey, keys) == ReconciliationResult::ConflictingOrUnknown);
        CHECK(observerCloses == 1 && (scenario != StatusOwnerCase::Success || terminalReads == 3));
        if (scenario == StatusOwnerCase::Success || scenario == StatusOwnerCase::Cleared)
        {
            auto const observed = physical.ObserveTermination(execution, primary, observer.connection);
            auto const witness = observed ? BindTerminalRecoveryWitness(*observed, spend, issuer, 41) : std::nullopt;
            auto const bytes = witness ? EncodeTerminalRecoveryWitness(*witness, issuer) : std::nullopt;
            CHECK(observed && witness && bytes);
            if (witness && bytes)
            {
                Test::Ed25519Fixture const terminalSigner(23);
                auto const terminalKey = terminalSigner.Pinned(issuer);
                AuthorityEvidenceSignature const signature{
                    issuer, terminalSigner.Sign(*bytes), EvidenceDigest(*bytes).value_or(ClearanceDigest{})};
                terminalIncomplete = true;
                CHECK(!physical.ObserveTermination(execution, primary, observer.connection));
                CHECK(terminalKey &&
                    VerifyTerminalRecoveryWitness(*witness, signature, *terminalKey, spend, issuer, primary, 50));
                CheckRetainedStatusOwner(records, spend, ledger, primary, reviewKey, keys, *witness, ledgerPath, snapshot);
            }
        }
    }
}

struct ExecutionRecords
{
    std::optional<Status::SignedRestartRecoveryEvidence> retained;
    std::uint64_t time = 35;
    std::optional<Status::SignedRestartRecoveryEvidence> prior = std::nullopt;

    bool LeaseAttested(ClearanceTransaction const&, StoreScope const&) noexcept { return true; }
    bool ClearanceLeaseAttested(ClearanceTransaction const&, StoreScope const&) noexcept { return true; }
    std::uint64_t ExecutionTime() noexcept { return time; }
    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const&) noexcept
    {
        return "fixture-operator";
    }
    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& transaction) noexcept
    {
        return CurrentRecoveryOperator(transaction);
    }
    std::optional<Status::SignedRestartRecoveryEvidence> ReadDurablyRetainedRestartEvidence(
        Status::GatewayRequest const&, Status::ExecutionLease const&)
    {
        CHECK(commands == 0 && prepared == 0);
        return retained;
    }
    std::optional<Status::SignedRestartRecoveryEvidence> ReadDurablyRetainedMarkerEvidence(
        Status::GatewayRequest const& request)
    {
        CHECK(request.purpose == Status::Purpose::RecordRestartMarker && commands == 0);
        return prior;
    }
};

bool SeedMarkerDisposition(char const* ledgerPath, ClearanceDigest const& approval, Status::ReconciliationResult state)
{
    // The MySQL double stops at BEGIN. Seed only the disposition inside this disposable fixture.
    sqlite3* raw = nullptr;
    auto const opened = sqlite3_open_v2(ledgerPath, &raw, SQLITE_OPEN_READWRITE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    if (opened != SQLITE_OK)
        return false;
    sqlite3_stmt* statement = nullptr;
    auto const compiled = sqlite3_prepare_v2(db.get(),
        "INSERT INTO approval_resolution SELECT approval_id, evidence, ?2 FROM approval_spend WHERE approval_id = ?1 "
        "ON CONFLICT (approval_id) DO UPDATE SET outcome = excluded.outcome", -1, &statement, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> write(statement, sqlite3_finalize);
    return compiled == SQLITE_OK &&
        sqlite3_bind_blob(write.get(), 1, approval.data(), static_cast<int>(approval.size()), SQLITE_STATIC) ==
            SQLITE_OK &&
        sqlite3_bind_int(write.get(), 2, static_cast<int>(state)) == SQLITE_OK &&
        sqlite3_step(write.get()) == SQLITE_DONE && sqlite3_changes(db.get()) == 1;
}

void CheckRestartExecutionAdmission(char const* ledgerPath)
{
    using namespace Status;
    DurableApprovalLedger const ledger(ledgerPath, {61});
    Test::Ed25519Fixture const reviewer(27), spender(28), claimer(29), committer(30), markerSigner(31);
    ReviewIssuer const reviewerId{{80}, 1}, spendId{{81}, 1}, claimId{{82}, 1}, commitId{{83}, 1}, markerId{{84}, 1};
    AuthorityEvidenceKeys const keys{spender.Pinned(spendId).value(), claimer.Pinned(claimId).value(),
        committer.Pinned(commitId).value(), markerSigner.Pinned(markerId).value(), {}};
    auto const reviewKey = reviewer.Pinned(reviewerId).value();
    MySqlRestartExecutionAuthority const authority{ledger, reviewKey, keys};
    auto const sign = [](Test::Ed25519Fixture const& signer, ReviewIssuer const& issuer,
        std::optional<std::string> const& encoding)
    {
        CHECK(encoding.has_value());
        auto const bytes = encoding.value_or("");
        auto const digest = EvidenceDigest(bytes).value_or(ClearanceDigest{});
        return AuthorityEvidenceSignature{issuer, signer.Sign(bytes), digest};
    };
    StatusSession fixture;
    Materialization const grant{{StatusFence.scope, StatusRoot}, fixture.expected.original,
        RestartAllocator, {200, 201}, {200}, FixtureDigest(), PlanSerial};
    MySqlRecoveryPrimary const primary{StatusFence.timeline, std::string(PrimaryUuid)};
    std::optional<SignedRestartRecoveryEvidence> recordedMarker;
    for (auto const purpose : {Purpose::RecordRestartMarker, Purpose::ClearRestart})
    {
        bool const clear = purpose == Purpose::ClearRestart;
        auto const serial = static_cast<std::uint8_t>(purpose);
        ExecutionLease const execution{{{17}, 62, serial}, {serial}, StatusFence.timeline};
        MySqlRestartGrantMarkerSettings const settings{StatusFence.scope, execution.transaction,
            {"test_custody", "test_characters", "executor@local", "restart_role", 1, 1}};
        GatewayRequest const request{grant.target, purpose, {12, static_cast<std::uint8_t>(purpose)}};
        InventoryReviewBinding const inventory{grant.target.scope, grant.target.root, grant.original, {},
            "fixture-operator", Resolution::VerifiedRecovered, {4}};
        PreSpentRestartReview proof{
            {{grant.target, purpose, "fixture-operator", request.approval, {4}, {}}, execution, 31, 32, 40},
            {inventory, grant.sealAllocator, grant.sealed, grant.journalDigest, {}, grant.planSerial},
            reviewerId, {}, ClaimedIntent{grant, {87}, {88}, execution.timeline, 10, 20, 30},
            CommitWitness{grant, {87}, {88}, execution.timeline, CommitOutcome::Acknowledged, 25}, {}};
        if (clear)
        {
            auto const& marker = recordedMarker->proof.spent.binding;
            proof.spent.binding.marker = RecordedRestartGrantMarker{grant.target.scope, grant.target.root,
                grant.sealAllocator, grant.journalDigest, marker.reviewDigest, marker.operatorId};
            proof.prior = AcknowledgedMarker{*proof.spent.binding.marker, marker.approval, execution.timeline};
        }
        auto const reviewEncoding = EncodeRestartReview(proof.spent.binding, proof.review, reviewerId);
        auto const review = sign(reviewer, reviewerId, reviewEncoding);
        proof.spent.binding.reviewDigest = proof.review.binding.digest = review.digest;
        proof.signature = review.bytes;
        SignedRestartRecoveryEvidence const evidence{proof,
            {sign(spender, spendId, EncodeSpentApproval(proof.spent, spendId)),
                sign(claimer, claimId, EncodeClaimedIntent(*proof.intent, claimId)),
                sign(committer, commitId, EncodeCommitWitness(*proof.witness, commitId)),
                clear ? std::optional(sign(markerSigner, markerId, EncodeMarkerWitness(*proof.prior, markerId))) :
                    std::nullopt}};
        CHECK(AuthenticateRecoveryStatusAttempt(request, reviewKey, keys, proof, evidence.signatures).has_value());

        auto availableMarker = recordedMarker;
        auto run = [&](ExecutionRecords records, GatewayRequest const& target, ExecutionLease const& lease,
            bool isWorkerPresent, unsigned expectedBegins)
        {
            records.prior = availableMarker;
            ResetStatus(StatusCase::Held);
            workerPresent = isWorkerPresent;
            unsigned begins = 0;
            onExecutionBegin = [&]
            {
                ++begins;
                CHECK(terminalReads == 1);
                CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::ExactPendingSpend);
            };
            MySqlRecoveryFence fence(MySqlCustodyConnection::Connection{&terminalObserver}, primary);
            MySqlRestartFenceBinding const binding{fence, lease, primary};
            if (clear)
                CHECK(ClearMySqlRestartGrant(MySqlCustodyConnection::Connection{&worker}, settings, records,
                    target, binding, authority) == ClearanceStatus::Unconfirmed);
            else
                CHECK(RecordMySqlRestartGrantMarker(MySqlCustodyConnection::Connection{&worker}, settings, records,
                    target, binding, authority) == RestartGrantMarkerStatus::Unconfirmed);
            onExecutionBegin = {};
            CHECK(begins == expectedBegins && workerCloses == 1);
        };
        run({}, request, execution, true, 0);
        auto invalid = evidence;
        invalid.signatures.spentApproval.bytes.clear();
        run({invalid}, request, execution, true, 0);
        invalid = evidence;
        invalid.proof.signature.clear();
        run({invalid}, request, execution, true, 0);
        auto wrongRequest = request;
        ++wrongRequest.approval[0];
        run({evidence}, wrongRequest, execution, true, 0);
        wrongRequest = request;
        wrongRequest.purpose = clear ? Purpose::RecordRestartMarker : Purpose::ClearRestart;
        run({evidence}, wrongRequest, execution, true, 0);
        auto wrongLease = execution;
        ++wrongLease.executor[0];
        run({evidence}, request, wrongLease, true, 0);
        run({evidence, 40}, request, execution, true, 0);
        run({evidence}, request, execution, false, 0);
        CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::Absent);

        if (clear)
        {
            auto const& marker = recordedMarker->proof.spent;
            auto const& markerApproval = marker.binding.approval;
            CHECK(ledger.Read(marker, spendId) == ApprovalSpendStatus::ExactPendingSpend);
            run({evidence}, request, execution, true, 0);
            availableMarker.reset();
            run({evidence}, request, execution, true, 0);
            availableMarker = recordedMarker;
            CHECK(SeedMarkerDisposition(ledgerPath, markerApproval, ReconciliationResult::StillHeld));
            run({evidence}, request, execution, true, 0);
            CHECK(SeedMarkerDisposition(ledgerPath, markerApproval, ReconciliationResult::MatchingDurableSuccess));
            availableMarker->signatures.spentApproval.bytes.clear();
            run({evidence}, request, execution, true, 0);
            availableMarker = recordedMarker;
            ++availableMarker->proof.spent.expiresAt;
            availableMarker->signatures.spentApproval =
                sign(spender, spendId, EncodeSpentApproval(availableMarker->proof.spent, spendId));
            run({evidence}, request, execution, true, 0);
            availableMarker = recordedMarker;
            auto& other = *availableMarker;
            other.proof.intent->grant.selected = other.proof.witness->grant.selected = {201};
            other.signatures.claimedIntent = sign(claimer, claimId, EncodeClaimedIntent(*other.proof.intent, claimId));
            other.signatures.materializationWitness =
                sign(committer, commitId, EncodeCommitWitness(*other.proof.witness, commitId));
            run({evidence}, request, execution, true, 0);
            CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::Absent);
            availableMarker = recordedMarker;
        }

        {
            sqlite3* raw = nullptr;
            auto const opened = sqlite3_open_v2(ledgerPath, &raw, SQLITE_OPEN_READONLY, nullptr);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> blocker(raw, sqlite3_close);
            CHECK(opened == SQLITE_OK);
            if (opened == SQLITE_OK)
            {
                CHECK(sqlite3_exec(blocker.get(), "BEGIN; SELECT 1 FROM approval_spend", nullptr, nullptr, nullptr) ==
                    SQLITE_OK);
                run({evidence}, request, execution, true, 0);
            }
        }
        CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::Absent);
        run({evidence}, request, execution, true, 1);
        CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::ExactPendingSpend);
        run({evidence}, request, execution, true, 0);
        CHECK(ledger.Read(proof.spent, spendId) == ApprovalSpendStatus::ExactPendingSpend);
        if (!clear)
            recordedMarker = evidence;
    }
}
}

extern "C"
{
unsigned long STDCALL mysql_thread_id(MYSQL* db)
{
    if (db == &worker)
        return 62;
    if (db == &terminalObserver)
        return 63;
    return threadId;
}
unsigned int STDCALL mysql_errno(MYSQL*) { return 0; }
unsigned int STDCALL mysql_warning_count(MYSQL*) { return warning; }
auto STDCALL mysql_more_results(MYSQL*) -> decltype(mysql_more_results(nullptr)) { return false; }
int STDCALL mysql_get_option(MYSQL*, mysql_option option, void const* value)
{
    CHECK(option == MYSQL_OPT_RECONNECT);
    using ClientBool = decltype(mysql_more_results(nullptr));
    *static_cast<ClientBool*>(const_cast<void*>(value)) = statusCase == StatusCase::Reconnect;
    return 0;
}

void STDCALL mysql_close(MYSQL* db)
{
    CHECK((db == &connection || db == &worker || db == &terminalObserver) && !current);
    if (db == &worker)
        ++workerCloses;
    if (db != &connection)
        return;
    ++observerCloses;
    if (observerFault == ObserverFault::FenceAtClose)
        held = false;
}

int STDCALL mysql_query(MYSQL* db, char const* sql)
{
    CHECK((db == &connection || (onExecutionBegin && db == &worker)) && !current);
    ++commands;
    std::string_view const command(sql);
    if (command == "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
        return 0;
    if (command == "START TRANSACTION READ WRITE" && onExecutionBegin)
    {
        onExecutionBegin();
        return 1;
    }
    if (command == "START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY")
    {
        db->server_status |= SERVER_STATUS_IN_TRANS;
        if (observerFault != ObserverFault::NoReadOnly)
            db->server_status |= SERVER_STATUS_IN_TRANS_READONLY;
        return 0;
    }
    CHECK(command == "ROLLBACK");
    if (observerFault == ObserverFault::Rollback)
        return 1;
    db->server_status &= ~(SERVER_STATUS_IN_TRANS | SERVER_STATUS_IN_TRANS_READONLY);
    if (observerFault == ObserverFault::FenceAtRollback)
        held = false;
    return 0;
}

unsigned int STDCALL mysql_field_count(MYSQL*) { return 0; }
auto STDCALL mysql_affected_rows(MYSQL*) -> decltype(mysql_affected_rows(nullptr)) { return 0; }
auto STDCALL mysql_stmt_affected_rows(MYSQL_STMT*) -> decltype(mysql_stmt_affected_rows(nullptr))
{
    CHECK(false);
    return 0;
}
auto STDCALL mysql_commit(MYSQL*) -> decltype(mysql_commit(nullptr))
{
    CHECK(false);
    return 1;
}

MYSQL_STMT* STDCALL mysql_stmt_init(MYSQL* db)
{
    CHECK((db == &connection || db == &worker || db == &terminalObserver) && !current);
    current = new FakeStatement;
    current->handle = db;
    ++prepared;
    current->affected = prepared == affectedQuery;
    return reinterpret_cast<MYSQL_STMT*>(current);
}

int STDCALL mysql_stmt_prepare(MYSQL_STMT* statement, char const* sql, unsigned long length)
{
    CHECK(reinterpret_cast<FakeStatement*>(statement) == current);
    current->sql.assign(sql, length);
    CHECK(current->sql.starts_with("SELECT "));
    if (current->sql == "SELECT CONNECTION_ID()" || current->sql == "SELECT PS_CURRENT_THREAD_ID()" ||
        current->sql.starts_with("SELECT CASE WHEN CAST(DATABASE() AS BINARY)") ||
        current->sql.starts_with("SELECT COUNT(*) FROM information_schema.tables") ||
        current->sql.starts_with("SELECT CASE WHEN CAST(@@global.server_uuid AS BINARY)"))
    {
        current->scalar = true;
        return 0;
    }
    CHECK(statusCase == StatusCase::Inventory
        ? current->sql.ends_with("LIMIT ? FOR SHARE NOWAIT")
        : current->sql.ends_with("LIMIT ?") && !Has(current->sql, "FOR SHARE") && !Has(current->sql, "FOR UPDATE"));
    if (!qualifiedSchema.empty())
        CHECK(Has(current->sql, " FROM `" + std::string(qualifiedSchema) + "`."));
    CHECK(!Has(current->sql, "SKIP LOCKED"));
    if (fault == Fault::MissingRecoveryColumn && Has(current->sql, " FROM recovery_item "))
        return 1;
    return 0;
}

unsigned long STDCALL mysql_stmt_param_count(MYSQL_STMT*)
{
    auto count = static_cast<unsigned long>(std::ranges::count(current->sql, '?'));
    return fault == Fault::WrongParameterCount ? count + 1 : count;
}

auto STDCALL mysql_stmt_bind_param(MYSQL_STMT* statement, MYSQL_BIND* binds)
    -> decltype(mysql_stmt_bind_param(nullptr, nullptr))
{
    auto const count = mysql_stmt_param_count(statement);
    for (unsigned long i = 0; i < count; ++i)
    {
        bool const identity = current->scalar && (current->handle == &connection ? i < 4 : i == 0);
        if (identity)
        {
            CHECK(binds[i].buffer_type == (current->handle == &connection ? MYSQL_TYPE_BLOB : MYSQL_TYPE_STRING) &&
                binds[i].buffer);
            current->identity.emplace_back(static_cast<char const*>(binds[i].buffer), binds[i].buffer_length);
            continue;
        }
        CHECK(binds[i].buffer_type == MYSQL_TYPE_LONGLONG && binds[i].is_unsigned && binds[i].buffer);
        current->parameters.push_back(*static_cast<std::uint64_t const*>(binds[i].buffer));
    }
    return false;
}

#if MYSQL_VERSION_ID >= 80300
bool STDCALL mysql_stmt_bind_named_param(MYSQL_STMT* statement, MYSQL_BIND* binds, unsigned count, char const** names)
{
    CHECK(count == mysql_stmt_param_count(statement) && !names);
    return mysql_stmt_bind_param(statement, binds);
}
#endif

int STDCALL mysql_stmt_execute(MYSQL_STMT*)
{
    if (fault == Fault::FailedRead)
        return 1;
    if (fault == Fault::Warning)
        warning = 1;

    auto& stmt = *current;
    if (stmt.scalar)
    {
        stmt.width = 1;
        if (stmt.sql == "SELECT CONNECTION_ID()")
            stmt.rows = {{std::to_string(mysql_thread_id(stmt.handle))}};
        else if (stmt.sql == "SELECT PS_CURRENT_THREAD_ID()")
            stmt.rows = {{stmt.handle == &worker ? "102" : "103"}};
        else if (stmt.handle != &connection)
        {
            CHECK(stmt.identity.size() == 1 && stmt.identity.front() == PrimaryUuid);
            if (Has(stmt.sql, "performance_schema.threads"))
            {
                CHECK(stmt.handle == &terminalObserver && stmt.parameters.size() == 8);
                ++terminalReads;
                bool const unknown = terminalIncomplete || (terminalLostAfterSnapshot && observerCloses);
                std::optional<std::string> value = unknown ? "0" : workerPresent ? "2" : "1";
                stmt.rows = {{value}};
            }
            else
            {
                CHECK(stmt.parameters == std::vector<std::uint64_t>{mysql_thread_id(stmt.handle)});
                stmt.rows = {{stmt.handle == &worker ? "102" : "103"}};
            }
        }
        else if (stmt.sql.starts_with("SELECT CASE WHEN"))
        {
            CHECK((stmt.identity == std::vector<std::string>{
                "test_custody", std::string(PrimaryUuid), "observer@local", "status_role"}));
            CHECK(stmt.parameters == std::vector<std::uint64_t>{Transaction.connection});
            ++identityReads;
            std::optional<std::string> value = "37";
            if (observerFault == ObserverFault::Identity)
                value.reset();
            if (observerFault == ObserverFault::FinalIdentity && identityReads == 3)
                value = "38";
            stmt.rows = {{value}};
        }
        else
            stmt.rows = {{observerFault == ObserverFault::Engine ? "9" : "10"}};
        return 0;
    }
    if (statusCase != StatusCase::Inventory)
    {
        auto const begin = stmt.sql.find(" FROM ") + 6;
        auto const table = std::string_view(stmt.sql).substr(begin, stmt.sql.find(' ', begin) - begin);
        PopulateStatus(stmt, table);
    }
    else if (Has(stmt.sql, " ORDER BY "))
        PopulateOwnerPage(stmt);
    else
    {
        auto const begin = stmt.sql.find(" FROM ") + 6;
        auto table = std::string_view(stmt.sql).substr(begin, stmt.sql.find(' ', begin) - begin);
        if (!qualifiedSchema.empty())
            table.remove_prefix(qualifiedSchema.size() + 3);
        auto const keys = std::span<std::uint64_t const>(stmt.parameters).first(stmt.parameters.size() - 1);
        if (stmt.parameters.back() == 1)
            PopulateReference(stmt, table, keys);
        else
            PopulateByKey(stmt, table, keys);
    }

    if (stmt.affected)
    {
        if (fault == Fault::WrongField)
            stmt.fields.front().name_length = 0;
        if (fault == Fault::WrongType)
            stmt.fields.front().type = MYSQL_TYPE_LONG;
        if (fault == Fault::MissingBinary)
            stmt.fields.front().charsetnr = 33;
    }
    return 0;
}

unsigned int STDCALL mysql_stmt_field_count(MYSQL_STMT*) { return current->width; }
int STDCALL mysql_stmt_store_result(MYSQL_STMT*) { return 0; }
auto STDCALL mysql_stmt_num_rows(MYSQL_STMT*) -> decltype(mysql_stmt_num_rows(nullptr)) { return current->rows.size(); }
MYSQL_RES* STDCALL mysql_stmt_result_metadata(MYSQL_STMT*) { return &metadata; }
unsigned int STDCALL mysql_num_fields(MYSQL_RES*) { return current->width; }
MYSQL_FIELD* STDCALL mysql_fetch_fields(MYSQL_RES*) { return current->fields.data(); }
void STDCALL mysql_free_result(MYSQL_RES* result) { CHECK(result == &metadata && current); }
unsigned int STDCALL mysql_stmt_errno(MYSQL_STMT*) { return 0; }

auto STDCALL mysql_stmt_bind_result(MYSQL_STMT*, MYSQL_BIND* binds)
    -> decltype(mysql_stmt_bind_result(nullptr, nullptr))
{
    std::copy_n(binds, current->width, current->bindings.begin());
    return false;
}

int STDCALL mysql_stmt_fetch(MYSQL_STMT*)
{
    auto& stmt = *current;
    if (stmt.affected)
    {
        switch (fault)
        {
            case Fault::LostGuard: held = false; break;
            case Fault::NewConnection: switched = true; break;
            case Fault::EarlyEnd: return MYSQL_NO_DATA;
            case Fault::Truncation: return MYSQL_DATA_TRUNCATED;
            default: break;
        }
    }
    if (stmt.cursor == stmt.rows.size())
        return MYSQL_NO_DATA;

    auto const& row = stmt.rows[stmt.cursor++];
    CHECK(row.size() == stmt.width && stmt.bindings.front().buffer);
    if (stmt.scalar)
    {
        auto& cell = stmt.bindings.front();
        CHECK(cell.buffer_type == MYSQL_TYPE_LONGLONG && cell.is_unsigned);
        *cell.error = false;
        *cell.is_null = !row.front();
        if (row.front())
            *static_cast<std::uint64_t*>(cell.buffer) = std::stoull(*row.front());
        return 0;
    }
    for (std::size_t index = 0; index < row.size(); ++index)
    {
        auto& cell = stmt.bindings[index];
        CHECK(cell.buffer_type == MYSQL_TYPE_BLOB);
        *cell.error = false;
        *cell.is_null = !row[index].has_value();
        *cell.length = row[index] ? static_cast<unsigned long>(row[index]->size()) : 0;
        if (*cell.length)
            std::memcpy(cell.buffer, row[index]->data(), std::min(*cell.length, cell.buffer_length));
    }
    if (stmt.affected && fault == Fault::BadLength)
        *stmt.bindings[0].length = stmt.bindings[0].buffer_length + 1;
    return 0;
}

auto STDCALL mysql_stmt_close(MYSQL_STMT* statement) -> decltype(mysql_stmt_close(nullptr))
{
    CHECK(reinterpret_cast<FakeStatement*>(statement) == current);
    delete current;
    current = nullptr;
    ++closed;
    return fault == Fault::CloseError;
}
}

int main(int argc, char** argv)
{
    if (argc != 2)
        return 1;
    Reset();
    auto result = Scan(std::array{ForeignItem, OrphanItem, MissingItem});
    CHECK(ownerPages == 2 && ownerParameters[1] == std::vector<std::uint64_t>({Owner, 64, 64}));
    CHECK(probedItems.size() == 73 && probedItems.contains(70) && probedItems.contains(MissingItem));
    CHECK(result && result->rows.links.size() == 71 && result->rows.instances.size() == 72);
    if (result)
    {
        CHECK(result->rows.links.back().owner == Owner + 1);
        CHECK(result->rows.gifts.size() == 1 && result->rows.gifts.front().item == OrphanItem);
        CHECK(!result->rows.instances.front().flags && !result->rows.instances.front().charges);
        CHECK(result->rows.instances.front().text == std::string("text\0x", 6));
        CHECK(result->externalReferences.empty());
    }

    Reset(Fault::None, 64);
    CHECK(Scan({}) && ownerPages == 2);
    Reset(Fault::None, 2);
    qualifiedSchema = "characters_fixture";
    CHECK(Scan(std::array{MissingItem}) && prepared > 0 && probedItems.contains(MissingItem));
    Reset(Fault::None, 2);
    qualifiedSchema = "invalid`schema";
    CHECK(!Scan({}) && prepared == 0);
    Reset(Fault::None, 0);
    CHECK(Scan({}) && prepared == 5 && ownerPages == 1);
    Reset(Fault::MissingRecoveryColumn, 0);
    CHECK(!Scan({}) && prepared == 5);
    Reset();
    CHECK(!Scan(std::array{0u}) && prepared == 0);
    Reset();
    CHECK(!Scan(std::vector<std::uint32_t>(MaximumKeys + 1, 1)) && prepared == 0);

    for (auto injected : {Fault::WrongThread, Fault::LostGuard, Fault::NewConnection, Fault::MissingRecoveryColumn,
            Fault::FailedRead, Fault::WrongField, Fault::WrongType, Fault::Overflow, Fault::EarlyEnd,
            Fault::Truncation, Fault::BadLength, Fault::Warning, Fault::CloseError, Fault::ZeroOwnerItem,
            Fault::BadCursor, Fault::MissingOwnerLink, Fault::ChangedOwnerLink, Fault::WrongKey, Fault::MissingBinary,
            Fault::WrongParameterCount})
    {
        Reset(injected);
        CHECK(!Scan(std::array{MissingItem}));
    }

    Reset(Fault::LostGuard);
    affectedQuery = 11;
    CHECK(!Scan(std::array{MissingItem}) && ownerPages == 2 && prepared == affectedQuery);

    for (auto [table, column] : {ReferenceQuery{"mail_items", "item_guid"}, {"auctionhouse", "itemguid"},
            {"guild_bank_item", "item_guid"}, {"recovery_item", "ItemGuid"}, {"character_inventory", "bag"},
            {"item_refund_instance", "item_guid"}, {"item_soulbound_trade_data", "itemGuid"},
            {"item_loot_storage", "containerGUID"}, {"character_aura", "itemGuid"}})
    {
        Reset();
        referenceTable = table;
        referenceKey = column;
        referenceValue = MissingItem;
        if (table == "character_aura")
            referenceValue |= PB59::Recovery::InventoryComparisonDetail::ItemPrefix;
        auto observation = Scan(std::array{MissingItem});
        CHECK(referenceScanned && observation && std::ranges::find(observation->externalReferences, MissingItem) !=
            observation->externalReferences.end());
    }

    Reset(Fault::InvalidReference);
    referenceTable = "mail_items";
    referenceKey = "item_guid";
    CHECK(!Scan(std::array{MissingItem}));

    Reset();
    referenceTable = "item_refund_instance";
    referenceKey = "item_guid";
    referenceValue = 1;
    auto carriedRefund = Scan({});
    CHECK(carriedRefund && carriedRefund->externalReferences.empty() && !referenceScanned);

    Reset();
    referenceTable = "recovery_item";
    referenceKey = "ItemGuid";
    referenceValue = 1;
    auto carriedWithRecovery = Scan({});
    CHECK(carriedWithRecovery && carriedWithRecovery->externalReferences == std::vector<std::uint32_t>{1});

    std::cout << "locked inventory collector: " << checks << " checks, " << failures << " failures\n";
    auto const inventoryChecks = checks, inventoryFailures = failures;
    CheckRecoverySnapshot();
    std::cout << "native unchanged recovery status: " << checks - inventoryChecks << " checks, "
        << failures - inventoryFailures << " failures\n";
    auto const unchangedChecks = checks, unchangedFailures = failures;
    CheckRecoveredSnapshot();
    std::cout << "native recovered custody status: " << checks - unchangedChecks << " checks, "
        << failures - unchangedFailures << " failures\n";
    auto const recoveredChecks = checks, recoveredFailures = failures;
    CheckRestartSnapshot();
    std::cout << "native restart recovery status: " << checks - recoveredChecks << " checks, "
        << failures - recoveredFailures << " failures\n";
    auto const restartChecks = checks, restartFailures = failures;
    CheckOwnedStatusSnapshot();
    std::cout << "owned native status snapshot: " << checks - restartChecks << " checks, "
        << failures - restartFailures << " failures\n";
    auto const snapshotChecks = checks, snapshotFailures = failures;
    CheckNativeStatusOwner(argv[1]);
    std::cout << "native recovery status owner: " << checks - snapshotChecks << " checks, "
        << failures - snapshotFailures << " failures\n";
    auto const ownerChecks = checks, ownerFailures = failures;
    CheckRestartExecutionAdmission(argv[1]);
    std::cout << "native restart execution admission: " << checks - ownerChecks << " checks, "
        << failures - ownerFailures << " failures\n";
    return failures ? 1 : 0;
}
