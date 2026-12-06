// TEST-ONLY: end-to-end whole-inventory clearance on a disposable, socket-only MySQL server.
// Exact Core code: PB59CustodyWriter.h (forward/recovery markers), PB59CustodyBoot.h (boot scan),
// PB59CustodyClearance.h (#179 statements), PB59WholeInventoryClearance.h (#181 adapter and row verdict) and
// PB59MySqlWholeInventoryCollector.h (#182 locked collector). HARNESS ONLY: the transport below. Its "authenticated
// review" and "sealed grant set" are fixture inputs, not authenticated evidence; it proves no operator identity and
// no writer exclusion. Custody and character tables share one disposable database so the unqualified statements of
// both run on one connection. Built and driven only by run_clearance_e2e_acceptance.py.
//
// usage: clearance_e2e_case <socket> <database> <version> <case>
// Prints one JSON line per check: {"case": ..., "check": ..., "ok": ..., "detail": ...}.
#include "PB59MySqlWholeInventoryCollector.h"
#include "mysql_marker_session.h"

#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace PB59::Custody;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlSession;
namespace Recovery = PB59::Recovery;

namespace
{
std::string caseName;
bool allOk = true;

void Check(std::string const& check, bool ok, std::string const& detail = {})
{
    allOk = allOk && ok;
    std::string clean;
    for (char c : detail)
        clean += (c == '"' || c == '\\') ? ' ' : c;
    std::cout << "{\"case\": \"" << caseName << "\", \"check\": \"" << check << "\", \"ok\": "
              << (ok ? "true" : "false") << ", \"detail\": \"" << clean << "\"}" << std::endl;
}

std::string const Enchants = [] {
    std::string text;
    for (int i = 0; i < 36; ++i)
        text += "0 ";
    return text;
}();

// One item as inserted, and as the independent review expects it.
struct Item
{
    std::uint32_t guid, owner, bag;
    std::uint8_t slot;
    std::uint32_t entry, count = 1;
    bool linked = true;
};

StoreScope Scope()
{
    StoreScope scope{7, 1, {}};
    for (std::size_t i = 0; i < scope.epoch.size(); ++i)
        scope.epoch[i] = static_cast<std::uint8_t>(i + 1);
    return scope;
}

AllocatorIncarnation Allocator(std::uint8_t fill = 0x5A)
{
    AllocatorIncarnation allocator{};
    allocator.fill(fill);
    return allocator;
}

// HARNESS: the grant writer session reports a fixture allocator incarnation.
class GrantSession final : public MySqlSession
{
public:
    using MySqlSession::MySqlSession;
    AllocatorIncarnation allocator = Allocator();

    [[nodiscard]] bool BeginGrantCapture() noexcept
    {
        auto const tables = Scalar("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() "
            "AND TABLE_NAME IN ('pb59_custody_grant_set', 'pb59_custody_grant_candidate') AND ENGINE = 'InnoDB'");
        return tables && *tables == "2" && BeginAttested();
    }

    [[nodiscard]] std::optional<AllocatorIncarnation> CurrentAllocator() noexcept { return allocator; }
};

Recovery::InventoryReadbackInstance ExpectedInstance(Item const& item)
{
    Recovery::InventoryReadbackInstance row{};
    row.guid = item.guid;
    row.entry = item.entry;
    row.owner = item.owner;
    row.creator = 0;
    row.giftCreator = 0;
    row.count = item.count;
    row.duration = 0;
    row.charges = std::string("0 0 0 0 0 ");
    row.flags = 1u;
    row.enchantments = Enchants;
    row.randomProperty = 0;
    row.durability = 100;
    row.playedTime = 0;
    row.text = std::string();
    return row;
}

std::string InsertSql(std::vector<Item> const& items)
{
    std::string links, instances;
    for (auto const& item : items)
    {
        if (item.linked)
            links += (links.empty() ? "" : ", ") + std::string("(") + std::to_string(item.owner) + ", " +
                std::to_string(item.bag) + ", " + std::to_string(item.slot) + ", " + std::to_string(item.guid) + ")";
        instances += (instances.empty() ? "" : ", ") + std::string("(") + std::to_string(item.guid) + ", " +
            std::to_string(item.entry) + ", " + std::to_string(item.owner) + ", 0, 0, " + std::to_string(item.count) +
            ", 0, '0 0 0 0 0 ', 1, '" + Enchants + "', 0, 100, 0, '')";
    }
    std::string sql;
    if (!links.empty())
        sql += "INSERT INTO character_inventory (guid, bag, slot, item) VALUES " + links + ";";
    sql += "INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, "
           "charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " + instances + ";";
    return sql;
}

// HARNESS transport over one MySqlClearanceSession connection.
class Transport final : public PB59::CustodyDb::MySqlClearanceSession
{
public:
    using MySqlClearanceSession::MySqlClearanceSession;

    WholeInventoryReview review;
    std::function<void()> afterInventoryRead;
    bool replaceTransactionAfterRead = false;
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
        auto observation = ReadLockedMySqlInventory(lender, transaction, owner, keys);
        if (afterInventoryRead)
            afterInventoryRead();
        if (replaceTransactionAfterRead && _transaction)
            ++_transaction->serial;
        return observation;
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

struct Fixture
{
    std::string socket, database, version;
    std::vector<Item> inventory;           // rows written to the character tables
    std::vector<Item> expected;            // rows the independent review expects (whole owner inventory)
    std::vector<ReviewedGrant> grants;     // reviewed grant dispositions
    std::vector<std::uint32_t> sealed;     // candidates sealed by the exact Writer::SealGrants (#184)
    bool seal = true;                      // false: no seal at all
    AllocatorIncarnation sealAllocator = Allocator();
    std::vector<std::string> extraSql;     // durable traces outside the inventory, cross-owner rows, ...
    std::array<std::uint32_t, 3> originals{101, 102, 103};
    bool withRecovery = false;
    Resolution resolution = Resolution::VerifiedUnchanged;
    std::function<void(Transport&)> setup;

    Durability Expected() const { return {version, 1}; }
};

std::string Rows(MySqlSession& admin)
{
    auto v = admin.Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner), "
        "(SELECT COUNT(*) FROM pb59_custody_active_item), "
        "(SELECT COUNT(*) FROM pb59_custody_attempt WHERE cleared_at IS NOT NULL))");
    return v ? *v : "<error>";
}

char const* Name(ClearanceStatus status)
{
    return status == ClearanceStatus::ClearedDurably ? "ClearedDurably"
        : status == ClearanceStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

void Run(Fixture f, bool expectCleared, std::size_t expectedReads = 1)
{
    MySqlSession admin(f.socket, f.database, f.Expected());
    bool provisioned = admin.Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
        "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)");
    std::string inserts = InsertSql(f.inventory);
    for (std::size_t start = 0; provisioned && start < inserts.size();)
    {
        auto end = inserts.find(';', start);
        provisioned = admin.Raw(inserts.substr(start, end - start));
        start = end + 1;
    }
    for (auto const& sql : f.extraSql)
        provisioned = provisioned && admin.Raw(sql);
    Check("provisioned", provisioned);

    ItemWriteEvidence original{500, 11, 12, 13, 14, 15, f.originals};
    std::optional<ClearanceRecovery> recovery;
    {
        GrantSession writerSession(f.socket, f.database, f.Expected());
        Writer<GrantSession> writer(writerSession, Scope());
        bool ok = writer.AllocateGeneration() == 1u &&
            writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), original).status ==
                WriteStatus::InsertedDurably;
        if (ok && f.withRecovery)
        {
            RecoveryEvidence evidence{{1, 1}, ItemWriteEvidence{500, 11, 12, 13, 14, 16, f.originals}, 0, 1, 1};
            ok = writer.InsertRecovery(std::move(*writer.ReserveRecoveryAttempt({1, 1})), evidence).status ==
                WriteStatus::InsertedDurably;
            recovery = ClearanceRecovery{{1, 2}, evidence};
        }
        Check("forward_root_written_by_exact_writer", ok);
        if (f.seal)
        {
            writerSession.allocator = f.sealAllocator;
            auto const sealed = writer.SealGrants(GrantCaptureRequest{Scope(), {1, 1}, original, f.sealAllocator,
                f.sealed});
            Check("grants_sealed_by_exact_writer", sealed.status == WriteStatus::InsertedDurably);
        }
    }

    Transport transport(f.socket, f.database, f.Expected());
    transport.review.allocator = Allocator();
    for (auto const& item : f.expected)
    {
        if (item.linked)
            transport.review.expected.links.push_back({item.owner, item.bag, item.slot, item.guid});
        transport.review.expected.instances.push_back(ExpectedInstance(item));
    }
    transport.review.grants = f.grants;
    if (f.setup)
        f.setup(transport);

    ClearanceDigest digest{};
    digest.fill(0xAB);
    ClearanceRequest request{Scope(), {1, 1}, original, recovery, "operator-1", f.resolution, digest};
    WholeInventoryClearance<Transport> clearance(transport, Scope());
    auto const status = clearance.Clear(request);
    Check(expectCleared ? "cleared_durably" : "refused_unconfirmed",
        status == (expectCleared ? ClearanceStatus::ClearedDurably : ClearanceStatus::Unconfirmed), Name(status));
    Check(expectedReads ? "collector_ran_once" : "refused_before_collector_io",
        transport.inventoryReads == expectedReads, std::to_string(transport.inventoryReads));

    MySqlSession after(f.socket, f.database, f.Expected());
    auto const rows = Rows(after);
    Check(expectCleared ? "keys_released_and_audited" : "nothing_cleared_or_released",
        rows == (expectCleared ? "0|0|1" : "1|3|0"), rows);
    MySqlSession boot(f.socket, f.database, f.Expected());
    auto const scan = InspectBeforeUpdates(boot, Scope());
    Check(expectCleared ? "boot_ready" : "boot_still_unresolved",
        scan == (expectCleared ? BootStatus::Ready : BootStatus::Unresolved));
}

// Owner 500: originals 101-103 moved by the command, untouched original 104 in the backpack.
std::vector<Item> BaseInventory()
{
    return {{101, 500, 0, 23, 19019}, {102, 500, 0, 24, 19020}, {103, 500, 0, 25, 19021}, {104, 500, 0, 26, 6948}};
}

Fixture Base(int argc, char** argv)
{
    Fixture f;
    f.socket = argv[1];
    f.database = argv[2];
    f.version = argv[3];
    (void)argc;
    f.inventory = BaseInventory();
    f.expected = BaseInventory();
    return f;
}
}

int main(int argc, char** argv)
{
    if (argc != 5)
        return 64;
    caseName = argv[4];
    if (mysql_library_init(0, nullptr, nullptr))
        return 2;
    Fixture f = Base(argc, argv);
    std::map<std::string, std::function<void()>> cases{
        {"unchanged_whole_inventory", [&] { Run(f, true); }},
        {"recovered_with_grant_in_inventory", [&] {
            f.withRecovery = true;
            f.resolution = Resolution::VerifiedRecovered;
            f.inventory.push_back({777, 500, 0, 15, 2489});
            f.expected.push_back({777, 500, 0, 15, 2489});
            f.grants = {{777, GrantDisposition::InInventory}};
            f.sealed = {777};
            Run(f, true);
        }},
        {"missing_untouched_original", [&] {
            f.inventory.pop_back();  // 104 is gone from the database, the review still expects it
            Run(f, false);
        }},
        {"extra_item_in_inventory", [&] {
            f.inventory.push_back({105, 500, 0, 27, 2589});
            Run(f, false);
        }},
        {"original_in_another_slot", [&] {
            f.inventory[3].slot = 30;  // untouched 104 moved: only its link row differs from the review
            Run(f, false);
        }},
        {"original_count_changed", [&] {
            f.inventory[3].count = 5;  // untouched 104 changed (for example a stack merge)
            Run(f, false);
        }},
        {"absent_grant_found_under_another_owner", [&] {
            f.inventory.push_back({777, 600, 0, 15, 2489});
            f.grants = {{777, GrantDisposition::Absent}};
            f.sealed = {777};
            Run(f, false);
        }},
        {"absent_grant_found_in_mail", [&] {
            // Only a mail row: no link and no instance, so the refusal comes from the external reference.
            f.extraSql = {"INSERT INTO mail_items (mail_id, item_guid, receiver) VALUES (1, 777, 500)"};
            f.grants = {{777, GrantDisposition::Absent}};
            f.sealed = {777};
            Run(f, false);
        }},
        {"absent_grant_truly_absent", [&] {
            f.grants = {{777, GrantDisposition::Absent}};
            f.sealed = {777};
            Run(f, true);
        }},
        {"sealed_set_disagrees_with_review", [&] {
            f.grants = {{777, GrantDisposition::Absent}};
            f.sealed = {778};
            Run(f, false, 0);
        }},
        {"unsealed_root", [&] {
            f.seal = false;  // a missing seal refuses clearance even with an empty review
            Run(f, false, 0);
        }},
        {"seal_from_another_allocator", [&] {
            f.sealAllocator = Allocator(0x11);
            Run(f, false, 0);
        }},
        {"original_referenced_by_recovery_item", [&] {
            f.extraSql = {"INSERT INTO recovery_item (Guid, ItemEntry, ItemGuid, Count) VALUES (500, 6948, 104, 1)"};
            Run(f, false);
        }},
        {"transaction_replaced_after_readback", [&] {
            f.setup = [](Transport& t) { t.replaceTransactionAfterRead = true; };
            Run(f, false);
        }},
        {"connection_killed_after_readback", [&] {
            f.setup = [&f](Transport& t) {
                t.afterInventoryRead = [&f, &t] {
                    MySqlSession killer(f.socket, f.database, f.Expected());
                    (void)killer.Raw("KILL CONNECTION " + std::to_string(t.Thread()));
                };
            };
            Run(f, false);
        }},
    };
    if (caseName == "--list")
    {
        for (auto const& [name, fn] : cases)
            std::cout << name << "\n";
        return 0;
    }
    auto const found = cases.find(caseName);
    if (found == cases.end())
        return 64;
    found->second();
    mysql_library_end();
    return allOk ? 0 : 1;
}
