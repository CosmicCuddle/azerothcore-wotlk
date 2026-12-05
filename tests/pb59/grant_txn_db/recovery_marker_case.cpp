// TEST-ONLY: the recovery-marker procedure for a root whose grants may be durable (CS01 #68 7425977446 §5).
//
// CS01 chose option (a) only as a VERIFIED procedure. The marker must be its own authenticated durable action,
// bound to the same unresolved attempt and evidence, and never a hand-written SQL bypass. These cases establish
// what the exact Core marker writer (Writer::ReserveRecoveryAttempt/InsertRecovery) and the exact
// #179/#181/#182 clearance actually guarantee on a real MySQL. Applied, not-applied, partial, mismatched,
// duplicate, wrong-owner, forged and replayed markers are covered, plus a lost marker acknowledgement and a crash
// before clearance.
//
// Two processes per case. "setup" writes the root, seals the grants, materializes them with the exact #190 code,
// writes markers with the same Writer, and applies the case's fault. Then it exits, as a crash would. "clear" is a
// new process, the operator after restart. It rebuilds any marker from the database alone, tries the restarted
// writer, then runs the exact clearance. HARNESS ONLY: the grant session double, the clearance transport and the
// review, which is a fixture input.
//
// usage: recovery_marker_case <socket> <proxy socket> <version> <case> <database> <setup|clear>
#include "grant_txn_session.h"

#include "PB59MySqlWholeInventoryCollector.h"

#include <vector>

namespace Recovery = PB59::Recovery;

namespace
{
bool allOk = true;

void Check(std::string const& check, bool ok, std::string const& detail = {})
{
    allOk = allOk && ok;
    Emit(check, ok, detail);
}

std::string Repeat(char const* unit, int times)
{
    std::string text;
    for (int i = 0; i < times; ++i)
        text += unit;
    return text;
}

std::string const BaseEnchants = Repeat("0 ", 36), GrantEnchants = Repeat("0 ", 40);

struct Row
{
    std::uint32_t guid;
    std::uint8_t slot;
    std::uint32_t entry;
};
std::vector<Row> const Base{{101, 23, 19019}, {102, 24, 19020}, {103, 25, 19021}, {104, 26, 6948}};

Recovery::InventoryReadbackInstance BaseInstance(Row const& row)
{
    Recovery::InventoryReadbackInstance instance{};
    instance.guid = row.guid;
    instance.entry = row.entry;
    instance.owner = 500;
    instance.count = 1;
    instance.charges = std::string("0 0 0 0 0 ");
    instance.flags = 1u;
    instance.enchantments = BaseEnchants;
    instance.durability = 100;
    instance.text = std::string();
    return instance;
}

Recovery::InventoryReadbackInstance GrantInstance(std::size_t position)
{
    Recovery::InventoryReadbackInstance instance{};
    instance.guid = Candidates[position];
    instance.entry = 2589;
    instance.owner = 500;
    instance.count = 1;
    instance.charges = std::string("0 0 0 0 0 ");
    instance.flags = 1u;
    instance.enchantments = GrantEnchants;
    instance.randomProperty = -7;
    instance.durability = static_cast<std::uint16_t>(40 + position);
    instance.playedTime = 3;
    instance.text = std::string();
    return instance;
}

// HARNESS transport over one MySqlClearanceSession connection (as clearance_e2e_case.cpp).
class Transport final : public PB59::CustodyDb::MySqlClearanceSession
{
public:
    using MySqlClearanceSession::MySqlClearanceSession;

    WholeInventoryReview review;
    std::size_t inventoryReads = 0;

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        if (!BeginOperatorReconciliation(scope))
            return std::nullopt;
        _transaction = ClearanceTransaction{Allocator(), Thread(), ++_serial};
        return _transaction;
    }

    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        if (!Handle() || mysql_thread_id(Handle()) != Thread())
            return std::nullopt;
        return _transaction;
    }

    std::optional<WholeInventoryReview> ReadAuthenticatedReview(ClearanceTransaction const& transaction,
        InventoryReviewBinding const& binding)
    {
        if (transaction != _transaction)
            return std::nullopt;
        auto copy = review;
        copy.binding = binding;  // HARNESS: stands in for evidence the operator approved for exactly this request.
        return copy;
    }

    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        ++inventoryReads;
        struct Lender
        {
            Transport& transport;
            MYSQL* BorrowLockedPrimary(ClearanceTransaction const& current) noexcept
            {
                return transport.CurrentTransaction() == current ? transport.Handle() : nullptr;
            }
        } lender{*this};
        return ReadLockedMySqlInventory(lender, transaction, owner, keys);
    }

    std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        if (transaction != _transaction)
            return std::nullopt;
        return MySqlClearanceSession::ReadInteger(sql, parameters);
    }

    std::optional<std::uint64_t> Execute(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        if (transaction != _transaction)
            return std::nullopt;
        return MySqlClearanceSession::Execute(sql, parameters);
    }

    bool CommitDurably(ClearanceTransaction const& transaction) noexcept
    {
        return transaction == _transaction && MySqlSession::CommitDurably();
    }

    void Abandon() noexcept
    {
        _transaction.reset();
        MySqlSession::Abandon();
    }

private:
    std::optional<ClearanceTransaction> _transaction;
    std::uint64_t _serial = 0;
};

char const* Name(ClearanceStatus status)
{
    return status == ClearanceStatus::ClearedDurably ? "ClearedDurably"
        : status == ClearanceStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

char const* Name(WriteStatus status)
{
    return status == WriteStatus::InsertedDurably ? "InsertedDurably"
        : status == WriteStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

enum class Grants { Committed, LostAckApplied, LostAckNotApplied };
enum class Tamper { None, DeleteFirst, DeleteSecond, DeleteBoth, DeleteSecondLinkOnly, DeleteSecondInstanceOnly,
    InsertSecond, MoveToOtherOwner, ChangeDurability };
enum class Source { None, Database, Forged, OtherRoot, Mismatched };
using D = GrantDisposition;
using R = Resolution;

struct Scenario
{
    // setup
    Grants grants = Grants::Committed;
    int markers = 0;                 // markers the same Writer attempts after materialization
    bool markerAckLost = false;      // the runner's proxy loses the first marker's COMMIT reply
    bool markerNotApplied = false;   // ... or drops the COMMIT itself
    bool secondRoot = false;         // another owner's root and marker, to replay
    Tamper tamper = Tamper::None;
    // clear
    Source source = Source::None;
    R resolution = R::VerifiedUnchanged;
    std::array<D, 2> reviewed{D::Absent, D::Absent};
    bool expectCleared = false;      // characterization: what the exact code does today
    // CS01 #68 7429362201: what the protected-grant contract requires, where it differs or must be pinned. Reported
    // separately from the characterization and not counted as a harness failure.
    std::optional<bool> contractCleared = std::nullopt;
    // runner
    char const* proxyMode = "none";  // "none", "applied" or "not_applied"
    int proxySkip = 0;               // matching COMMITs passed through before the fault
    char const* note = "";
};

RecoveryEvidence MarkerEvidence(std::uint64_t serial)
{
    return {Root, ItemWriteEvidence{500, 11, 12, 13, 14, 16, Originals}, 0, serial, 1};
}

std::array<std::uint32_t, 3> const OtherItems{201, 202, 203};
ItemWriteEvidence OtherOriginal() { return {501, 21, 22, 23, 24, 25, OtherItems}; }

std::string Scalar(std::string const& sql)
{
    MySqlSession session(socketPath, Characters, Expected());
    auto value = session.Scalar(sql);
    return value ? *value : "<error>";
}

bool Provision()
{
    std::string links, instances;
    for (auto const& row : Base)
    {
        links += std::string(links.empty() ? "" : ", ") + "(500, 0, " + std::to_string(row.slot) + ", " +
            std::to_string(row.guid) + ")";
        instances += std::string(instances.empty() ? "" : ", ") + "(" + std::to_string(row.guid) + ", " +
            std::to_string(row.entry) + ", 500, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + BaseEnchants + "', 0, 100, 0, '')";
    }
    return Admin().Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
            "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)") &&
        Admin().Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES " + links) &&
        Admin().Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, "
            "duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " +
            instances);
}

void Setup(Scenario const& s)
{
    Check("provisioned", Provision());
    // The marker cases route the custody writer through the proxy, which passes its first COMMITs through.
    bool const markerViaProxy = s.markerAckLost || s.markerNotApplied;
    GrantSession session(markerViaProxy ? grantSocket : socketPath, Custody, Expected(), account, password);
    Writer<GrantSession> writer(session, Scope());
    bool ok = writer.AllocateGeneration() == Root.generation;
    auto forward = writer.ReserveForwardAttempt();
    ok = ok && forward && writer.InsertForward(std::move(*forward), Original()).status == WriteStatus::InsertedDurably;
    auto sealed = writer.SealGrants(GrantCaptureRequest{Scope(), Root, Original(), Allocator(), Candidates});
    ok = ok && sealed.status == WriteStatus::InsertedDurably && sealed.receipt;
    Attempt other{};
    if (ok && s.secondRoot)
    {
        auto second = writer.ReserveForwardAttempt();
        auto const written = second ? writer.InsertForward(std::move(*second), OtherOriginal()) : WriteResult{};
        ok = written.status == WriteStatus::InsertedDurably;
        other = written.attempt;
    }
    Check("root_and_seal_by_exact_writer", ok);
    if (!ok)
        return;

    // #190 materializes the grants on its own lease; only the grant cases route it through the proxy.
    {
        bool const viaProxy = s.grants != Grants::Committed;
        std::string const saved = grantSocket;
        if (!viaProxy)
            grantSocket = socketPath;
        DbSession grant({});
        ProtectedGrantWriter<DbSession> writerOfGrants(grant);
        auto const status = writerOfGrants.Run({Scope(), Root, Allocator(), Original()}, std::move(*sealed.receipt));
        grantSocket = saved;
        auto const want = s.grants == Grants::Committed ? GrantMaterializationStatus::Committed
                                                        : GrantMaterializationStatus::Unconfirmed;
        Check("grant_status", status == want, Name(status));
    }
    std::string const durable = Scalar("SELECT COUNT(*) FROM item_instance WHERE guid IN (777, 778)");
    Check("grant_rows_durable", durable == (s.grants == Grants::LostAckNotApplied ? "0" : "2"), durable);

    // Markers: only this Writer, which allocated the root's generation, can reserve one.
    for (int i = 0; i < s.markers; ++i)
    {
        auto reservation = writer.ReserveRecoveryAttempt(Root);
        auto const result = reservation ? writer.InsertRecovery(std::move(*reservation), MarkerEvidence(1 + i))
                                        : WriteResult{};
        // The first marker is durable unless the proxy faults its COMMIT. No second marker may become durable:
        // the unique root key refuses it, and after a faulted COMMIT the Writer has dropped its generation.
        if (i == 0)
            Check("marker_status", result.status == (markerViaProxy ? WriteStatus::Unconfirmed
                                                                     : WriteStatus::InsertedDurably),
                Name(result.status));
        else
            Check("second_marker_not_durable", result.status != WriteStatus::InsertedDurably, Name(result.status));
    }
    if (s.secondRoot)
    {
        RecoveryEvidence evidence{other, ItemWriteEvidence{501, 21, 22, 23, 24, 26, OtherItems}, 0, 1, 1};
        auto reservation = writer.ReserveRecoveryAttempt(other);
        auto const result = reservation ? writer.InsertRecovery(std::move(*reservation), evidence) : WriteResult{};
        Check("other_root_marker", result.status == WriteStatus::InsertedDurably, Name(result.status));
    }
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_attempt WHERE kind = 2 AND "
        "root_generation = 1 AND root_ordinal = 1");
    std::string const expected = s.markers == 0 || s.markerNotApplied ? "0" : "1";
    Check("markers_durable_for_root", markers == expected, markers);

    switch (s.tamper)
    {
        case Tamper::DeleteFirst:
            Check("tamper", Admin().Raw("DELETE FROM character_inventory WHERE item = 777") &&
                Admin().Raw("DELETE FROM item_instance WHERE guid = 777"));
            break;
        case Tamper::DeleteBoth:
            Check("tamper", Admin().Raw("DELETE FROM character_inventory WHERE item IN (777, 778)") &&
                Admin().Raw("DELETE FROM item_instance WHERE guid IN (777, 778)"));
            break;
        case Tamper::DeleteSecondLinkOnly:
            Check("tamper", Admin().Raw("DELETE FROM character_inventory WHERE item = 778"));
            break;
        case Tamper::DeleteSecondInstanceOnly:
            Check("tamper", Admin().Raw("DELETE FROM item_instance WHERE guid = 778"));
            break;
        case Tamper::InsertSecond:
            // An intervening writer creates exactly the row #190 would have created for position 1.
            Check("tamper", Admin().Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, "
                    "giftCreatorGuid, count, duration, charges, flags, enchantments, randomPropertyId, durability, "
                    "playedTime, text) VALUES (778, 2589, 500, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + GrantEnchants +
                    "', -7, 41, 3, '')") &&
                Admin().Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES (500, 0, " +
                    std::to_string(slotBase + 1) + ", 778)"));
            break;
        case Tamper::DeleteSecond:
            Check("tamper", Admin().Raw("DELETE FROM character_inventory WHERE item = 778") &&
                Admin().Raw("DELETE FROM item_instance WHERE guid = 778"));
            break;
        case Tamper::MoveToOtherOwner:
            Check("tamper", Admin().Raw("UPDATE character_inventory SET guid = 600 WHERE item IN (777, 778)") &&
                Admin().Raw("UPDATE item_instance SET owner_guid = 600 WHERE guid IN (777, 778)"));
            break;
        case Tamper::ChangeDurability:
            Check("tamper", Admin().Raw("UPDATE item_instance SET durability = 1 WHERE guid = 777"));
            break;
        case Tamper::None:
            break;
    }
}

// The operator's view of a marker, rebuilt from the database alone: the attempt row and its members.
std::optional<ClearanceRecovery> MarkerFromDatabase(Attempt root)
{
    std::string const where = " FROM pb59_custody_attempt WHERE kind = 2 AND root_generation = " +
        std::to_string(root.generation) + " AND root_ordinal = " + std::to_string(root.ordinal) +
        " ORDER BY ordinal LIMIT 1";
    auto const row = Scalar("SELECT CONCAT_WS(' ', generation, ordinal, owner_guid, owner_incarnation, "
        "session_incarnation, operation_ticket, stamp_session, stamp_revision, receipt_slot, receipt_serial, "
        "save_sequence)" + where);
    std::vector<std::uint64_t> v;
    std::size_t start = 0;
    while (start < row.size())
    {
        auto end = row.find(' ', start);
        end = end == std::string::npos ? row.size() : end;
        try
        {
            v.push_back(std::stoull(row.substr(start, end - start)));
        }
        catch (...)
        {
            return std::nullopt;
        }
        start = end + 1;
    }
    if (v.size() != 11)
        return std::nullopt;
    static std::array<std::uint32_t, 3> items{};
    for (std::size_t position = 0; position < items.size(); ++position)
    {
        auto const item = Scalar("SELECT item_guid FROM pb59_custody_member WHERE generation = " +
            std::to_string(v[0]) + " AND ordinal = " + std::to_string(v[1]) + " AND position = " +
            std::to_string(position));
        try
        {
            items[position] = static_cast<std::uint32_t>(std::stoul(item));
        }
        catch (...)
        {
            return std::nullopt;
        }
    }
    ItemWriteEvidence writes{static_cast<std::uint32_t>(v[2]), v[3], v[4], v[5], v[6], v[7], items};
    RecoveryEvidence evidence{root, writes, static_cast<std::uint16_t>(v[8]), v[9], v[10]};
    return ClearanceRecovery{{v[0], v[1]}, evidence};
}

void Clear(Scenario const& s)
{
    std::string const owned = Scalar("SELECT COUNT(*) FROM character_inventory") + "|" +
        Scalar("SELECT COUNT(*) FROM item_instance");
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    // The restarted process can't write a marker for the old root: it has no generation, and it can't allocate one
    // while custody is unresolved.
    {
        GrantSession session(socketPath, Custody, Expected(), account, password);
        Writer<GrantSession> restarted(session, Scope());
        Check("restarted_writer_cannot_reserve_marker", !restarted.ReserveRecoveryAttempt(Root));
        Check("restarted_writer_cannot_allocate_while_unresolved", !restarted.AllocateGeneration());
        Check("restarted_writer_still_cannot_reserve_marker", !restarted.ReserveRecoveryAttempt(Root));
    }

    std::optional<ClearanceRecovery> recovery;
    switch (s.source)
    {
        case Source::Database:
            recovery = MarkerFromDatabase(Root);
            Check(s.markerNotApplied ? "no_marker_in_database" : "marker_rebuilt_from_database",
                recovery.has_value() != s.markerNotApplied);
            break;
        case Source::Forged:
            recovery = ClearanceRecovery{{1, 99}, MarkerEvidence(1)};
            break;
        case Source::OtherRoot:
            recovery = MarkerFromDatabase({1, 2});
            Check("other_root_marker_rebuilt", recovery.has_value());
            break;
        case Source::Mismatched:
            recovery = MarkerFromDatabase(Root);
            if (recovery)
                ++recovery->evidence.receiptSerial;
            Check("marker_rebuilt_then_altered", recovery.has_value());
            break;
        case Source::None:
            break;
    }

    Transport transport(socketPath, Characters, Expected());
    transport.review.allocator = Allocator();
    for (auto const& row : Base)
    {
        transport.review.expected.links.push_back({500, 0, row.slot, row.guid});
        transport.review.expected.instances.push_back(BaseInstance(row));
    }
    for (std::size_t position = 0; position < Candidates.size(); ++position)
    {
        transport.review.grants.push_back({Candidates[position], s.reviewed[position]});
        if (s.reviewed[position] != D::InInventory)
            continue;
        transport.review.expected.links.push_back({500, 0, static_cast<std::uint8_t>(slotBase + position),
            Candidates[position]});
        transport.review.expected.instances.push_back(GrantInstance(position));
    }
    ClearanceDigest digest{};
    digest.fill(0xAB);
    ClearanceRequest request{Scope(), Root, Original(), recovery, "operator-1", s.resolution, digest};
    WholeInventoryClearance<Transport> clearance(transport, Scope());
    auto const status = clearance.Clear(request);
    // Refused: rejected before the clearance transaction opened. Unconfirmed: rolled back inside it.
    Check(s.expectCleared ? "cleared_durably" : "not_cleared",
        (status == ClearanceStatus::ClearedDurably) == s.expectCleared, Name(status));
    if (s.contractCleared)
        Emit(std::string("contract:") + (*s.contractCleared ? "cleared" : "custody_retained"),
            (status == ClearanceStatus::ClearedDurably) == *s.contractCleared, Name(status));
    Check("collector_reads", true, std::to_string(transport.inventoryReads));

    std::string const root = Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner WHERE "
        "owner_guid = 500), (SELECT cleared_at IS NOT NULL FROM pb59_custody_attempt WHERE generation = 1 AND "
        "ordinal = 1))");
    Check(s.expectCleared ? "root_released_and_audited" : "root_still_held", root == (s.expectCleared ? "0|1" : "1|0"),
        root);
    std::string const after = Scalar("SELECT COUNT(*) FROM character_inventory") + "|" +
        Scalar("SELECT COUNT(*) FROM item_instance");
    Check("inventory_unchanged_by_clearance", after == owned, owned + " -> " + after);
}

// Which grants are durable, and what the operator claims about them.
std::map<std::string, Scenario> const Cases{
    {"applied_marker_in_inventory", {.grants = Grants::LostAckApplied, .markers = 1, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}, .expectCleared = true,
        .proxyMode = "applied"}},
    {"applied_no_marker", {.grants = Grants::LostAckApplied, .source = Source::None,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}, .proxyMode = "applied",
        .note = "no marker after restart: no clearance path"}},
    {"not_applied_marker_absent", {.grants = Grants::LostAckNotApplied, .markers = 1, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::Absent, D::Absent}, .expectCleared = true,
        .proxyMode = "not_applied"}},
    {"not_applied_marker_claims_in_inventory", {.grants = Grants::LostAckNotApplied, .markers = 1,
        .source = Source::Database, .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory},
        .proxyMode = "not_applied"}},
    {"not_applied_no_marker_unchanged", {.grants = Grants::LostAckNotApplied, .source = Source::None,
        .resolution = R::VerifiedUnchanged, .reviewed = {D::Absent, D::Absent}, .expectCleared = true,
        .contractCleared = true, .proxyMode = "not_applied",
        .note = "nothing durable: clearable after restart without a marker"}},
    {"partial_review_claims_both", {.markers = 1, .tamper = Tamper::DeleteSecond, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}}},
    {"partial_review_describes_it", {.markers = 1, .tamper = Tamper::DeleteSecond, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::Absent}, .expectCleared = true,
        .contractCleared = false,
        .note = "a partial state the review describes exactly is cleared"}},
    {"attribute_mismatch", {.markers = 1, .tamper = Tamper::ChangeDurability, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}}},
    {"wrong_owner", {.markers = 1, .tamper = Tamper::MoveToOtherOwner, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}}},
    {"duplicate_marker_refused_by_key", {.markers = 2, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}, .expectCleared = true}},
    {"forged_marker", {.markers = 0, .source = Source::Forged, .resolution = R::VerifiedRecovered,
        .reviewed = {D::InInventory, D::InInventory}}},
    {"replayed_marker_of_other_root", {.markers = 0, .secondRoot = true, .source = Source::OtherRoot,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}}},
    {"mismatched_marker_evidence", {.markers = 1, .source = Source::Mismatched, .resolution = R::VerifiedRecovered,
        .reviewed = {D::InInventory, D::InInventory}}},
    {"marker_present_but_unchanged_claimed", {.markers = 1, .source = Source::None,
        .resolution = R::VerifiedUnchanged, .reviewed = {D::InInventory, D::InInventory}}},
    // CS01 #68 7429362201: negative controls for partial and mixed sealed-grant sets. After an atomic #190 attempt,
    // a partial or mixed set means an intervening mutation, so custody must be retained even when the review
    // describes the rows exactly. Characterization (expectCleared) and contract (contractCleared) are kept apart.
    {"partial_first_missing_described", {.markers = 1, .tamper = Tamper::DeleteFirst, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::Absent, D::InInventory}, .expectCleared = true,
        .contractCleared = false}},
    {"partial_review_claims_both_absent", {.markers = 1, .tamper = Tamper::DeleteSecond, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::Absent, D::Absent}, .contractCleared = false}},
    {"partial_unchanged_without_marker", {.tamper = Tamper::DeleteSecond, .source = Source::None,
        .resolution = R::VerifiedUnchanged, .reviewed = {D::InInventory, D::Absent}, .contractCleared = false}},
    {"partial_orphan_instance", {.markers = 1, .tamper = Tamper::DeleteSecondLinkOnly, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::Absent}, .contractCleared = false}},
    {"partial_dangling_link", {.markers = 1, .tamper = Tamper::DeleteSecondInstanceOnly, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::Absent}, .contractCleared = false}},
    {"mixed_after_not_applied", {.grants = Grants::LostAckNotApplied, .markers = 1, .tamper = Tamper::InsertSecond,
        .source = Source::Database, .resolution = R::VerifiedRecovered, .reviewed = {D::Absent, D::InInventory},
        .expectCleared = true, .contractCleared = false, .proxyMode = "not_applied"}},
    // Both rows gone after an applied COMMIT looks exactly like "not applied" to the database. CS01 keeps the verified
    // absent route intact, so the contract pins it as cleared.
    {"applied_then_both_removed_absent", {.tamper = Tamper::DeleteBoth, .source = Source::None,
        .resolution = R::VerifiedUnchanged, .reviewed = {D::Absent, D::Absent}, .expectCleared = true,
        .contractCleared = true}},
    // Lost marker acknowledgement: the custody writer goes through the proxy, which passes its allocation, root
    // and seal COMMITs (3) and loses the marker's.
    {"marker_ack_lost_applied", {.markers = 2, .markerAckLost = true, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}, .expectCleared = true,
        .proxyMode = "applied", .proxySkip = 3}},
    {"marker_ack_lost_not_applied", {.markers = 2, .markerNotApplied = true, .source = Source::Database,
        .resolution = R::VerifiedRecovered, .reviewed = {D::InInventory, D::InInventory}, .proxyMode = "not_applied",
        .proxySkip = 3, .note = "marker never durable and the writer is gone: no clearance path"}},
};
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, s] : Cases)
            std::cout << name << ' ' << s.proxyMode << ' ' << s.proxySkip << '\n';
        return 0;
    }
    if (argc != 7)
        return 64;
    socketPath = argv[1];
    grantSocket = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    Custody = Characters = argv[5];
    account = "root";
    slotBase = 30;
    std::string const phase = argv[6];
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || (phase != "setup" && phase != "clear"))
        return 64;
    if (phase == "setup")
        Setup(found->second);
    else
        Clear(found->second);
    return allOk ? 0 : 1;
}
