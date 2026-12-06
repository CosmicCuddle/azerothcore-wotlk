// TEST-ONLY: whole-inventory clearance of a root whose #190 grant COMMIT lost its acknowledgement (W4 follow-up).
//
// Exact Core code: the custody Writer (forward root, recovery marker, #184 grant seal), the #190
// ProtectedGrantWriter and MySqlGrantTransaction, the #179/#181 WholeInventoryClearance and the #182 locked
// collector. HARNESS ONLY: the grant session double from grant_txn_session.h and the clearance transport below, whose
// "authenticated review" is a fixture input. Custody and character tables share one disposable database so the
// clearance's unqualified statements run on one connection; the grant transaction names that database explicitly.
//
// The runner's proxy loses the COMMIT acknowledgement: "applied" lets the server commit, "not_applied" never sends
// the COMMIT. #190 reports Unconfirmed either way and retains custody, so the operator must clear the root. The cases
// check that clearance succeeds only when the reviewed grant disposition matches what the database really holds.
//
// usage: grant_clearance_case <socket> <grant socket> <version> <case> <database>
// Runs as the disposable instance's root over its socket; no password exists.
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

std::string const BaseEnchants = [] {
    std::string text;
    for (int i = 0; i < 36; ++i)
        text += "0 ";
    return text;
}();

std::string const GrantEnchants = [] {
    std::string text;
    for (int i = 0; i < 40; ++i)
        text += "0 ";
    return text;
}();

// Owner 500's inventory: originals 101-103 moved by the command, untouched 104. The grants go to slots 30 and 31.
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

// Exactly what DbSession::StageGrantSave asks #190 to write at a plan position.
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

struct Scenario
{
    bool applied;                  // what the proxy lets happen to the COMMIT (the runner sets the matching mode)
    bool withRecovery;             // a recovery marker under the root
    Resolution resolution;
    GrantDisposition reviewed;     // the operator's claim for both sealed grants
    bool expectCleared;
};

std::string Scalar(std::string const& sql)
{
    MySqlSession session(socketPath, Characters, Expected());
    auto value = session.Scalar(sql);
    return value ? *value : "<error>";
}

void Run(Scenario const& s)
{
    std::string links, instances;
    for (auto const& row : Base)
    {
        links += std::string(links.empty() ? "" : ", ") + "(500, 0, " + std::to_string(row.slot) + ", " +
            std::to_string(row.guid) + ")";
        instances += std::string(instances.empty() ? "" : ", ") + "(" + std::to_string(row.guid) + ", " +
            std::to_string(row.entry) + ", 500, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + BaseEnchants + "', 0, 100, 0, '')";
    }
    bool const provisioned = Admin().Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
            "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)") &&
        Admin().Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES " + links) &&
        Admin().Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, "
            "duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " +
            instances);
    Check("provisioned", provisioned);

    // 1. Forward root (and recovery marker), grant seal, then #190 materialization through the lossy proxy.
    std::optional<ClearanceRecovery> recovery;
    auto receipt = Seal(s.withRecovery ? &recovery : nullptr);
    Check("sealed_by_exact_writer", receipt.has_value() && s.withRecovery == recovery.has_value());
    if (!receipt)
        return;
    GrantMaterializationStatus status;
    {
        DbSession session({});
        ProtectedGrantWriter<DbSession> grant(session);
        status = grant.Run({Scope(), Root, Allocator(), Original()}, std::move(*receipt));
        Check("grant_unconfirmed_custody_retained", status == GrantMaterializationStatus::Unconfirmed &&
            session.retains == 1 && session.commits == 1, Name(status));
    }
    std::string const grantRows = Scalar("SELECT COUNT(*) FROM item_instance WHERE guid IN (777, 778)") + "|" +
        Scalar("SELECT COUNT(*) FROM character_inventory WHERE item IN (777, 778)");
    Check(s.applied ? "grant_rows_durable_despite_lost_ack" : "no_grant_rows_durable",
        grantRows == (s.applied ? "2|2" : "0|0"), grantRows);
    std::string const alive = "SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " +
        std::to_string(grantThread);
    std::string count;
    for (int i = 0; i < 40 && (count = Scalar(alive)) != "0"; ++i)
        usleep(50000);
    Check("grant_connection_gone_before_clearance", count == "0", count);

    // 2. The operator's whole-inventory review, then clearance on a direct connection.
    Transport transport(socketPath, Characters, Expected());
    transport.review.allocator = Allocator();
    for (auto const& row : Base)
    {
        transport.review.expected.links.push_back({500, 0, row.slot, row.guid});
        transport.review.expected.instances.push_back(BaseInstance(row));
    }
    if (s.reviewed == GrantDisposition::InInventory)
        for (std::size_t position = 0; position < Candidates.size(); ++position)
        {
            transport.review.expected.links.push_back({500, 0, static_cast<std::uint8_t>(slotBase + position),
                Candidates[position]});
            transport.review.expected.instances.push_back(GrantInstance(position));
        }
    for (auto item : Candidates)
        transport.review.grants.push_back({item, s.reviewed});

    ClearanceDigest digest{};
    digest.fill(0xAB);
    ClearanceRequest request{Scope(), Root, Original(), recovery, "operator-1", s.resolution, digest};
    WholeInventoryClearance<Transport> clearance(transport, Scope());
    auto const cleared = clearance.Clear(request);
    Check(s.expectCleared ? "cleared_durably" : "refused_unconfirmed",
        cleared == (s.expectCleared ? ClearanceStatus::ClearedDurably : ClearanceStatus::Unconfirmed), Name(cleared));
    // Every refusal here must come from the locked row verdict, not from an earlier precondition.
    Check("collector_ran_once", transport.inventoryReads == 1, std::to_string(transport.inventoryReads));

    // 3. Readback: custody released only when cleared; the inventory itself is never touched by clearance.
    std::string const custody = Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner), "
        "(SELECT COUNT(*) FROM pb59_custody_active_item), "
        "(SELECT COUNT(*) FROM pb59_custody_attempt WHERE cleared_at IS NOT NULL))");
    Check(s.expectCleared ? "keys_released_and_audited" : "nothing_cleared_or_released",
        custody == (s.expectCleared ? "0|0|1" : "1|3|0"), custody);
    std::string const owned = Scalar("SELECT COUNT(*) FROM character_inventory WHERE guid = 500") + "|" +
        Scalar("SELECT COUNT(*) FROM item_instance WHERE owner_guid = 500");
    Check("inventory_unchanged_by_clearance", owned == (s.applied ? "6|6" : "4|4"), owned);
    MySqlSession boot(socketPath, Custody, Expected());
    auto const scan = InspectBeforeUpdates(boot, Scope());
    Check(s.expectCleared ? "boot_ready" : "boot_still_unresolved",
        scan == (s.expectCleared ? BootStatus::Ready : BootStatus::Unresolved), std::to_string(static_cast<int>(scan)));
}

using D = GrantDisposition;
using R = Resolution;
std::map<std::string, Scenario> const Cases{
    // The truth is "applied": both grants are in the inventory.
    {"applied_reviewed_in_inventory_recovered", {true, true, R::VerifiedRecovered, D::InInventory, true}},
    {"applied_reviewed_in_inventory_no_marker", {true, false, R::VerifiedUnchanged, D::InInventory, false}},
    {"applied_reviewed_absent", {true, false, R::VerifiedUnchanged, D::Absent, false}},
    {"applied_reviewed_absent_recovered", {true, true, R::VerifiedRecovered, D::Absent, false}},
    // The truth is "not applied": neither grant exists anywhere.
    {"not_applied_reviewed_absent", {false, false, R::VerifiedUnchanged, D::Absent, true}},
    {"not_applied_reviewed_in_inventory_recovered", {false, true, R::VerifiedRecovered, D::InInventory, false}},
};
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, scenario] : Cases)
            std::cout << name << ' ' << (scenario.applied ? "applied" : "not_applied") << '\n';
        return 0;
    }
    if (argc != 6)
        return 64;
    socketPath = argv[1];
    grantSocket = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    Custody = Characters = argv[5];
    account = "root";
    slotBase = 30;
    auto const found = Cases.find(caseName);
    if (found == Cases.end())
        return 64;
    Run(found->second);
    return allOk ? 0 : 1;
}
