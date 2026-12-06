// TEST-ONLY: Core #184 grant sealing (Writer::SealGrants) and Core #185 ordinary writer admission
// (DurableInventoryWriter), with the exact headers, on a disposable, socket-only MySQL server. Built and driven only by
// run_writer_db_acceptance.py. Each case runs in its own database holding the exact custody template, the exact grant
// ledger template and the base inventory tables.
//
// HARNESS ONLY: GrantSession::CurrentAllocator returns a fixture value. OrdinarySession::InspectFootprint returns the
// footprint the fixture declares (it does not derive it from native state), and StageInventoryWrite runs the
// fixture's REPLACE INTO character_inventory with Core's CHAR_REP_INVENTORY_ITEM text. Contention is produced by
// running one side inside a statement hook of the other, each on its own connection.
//
// usage: writer_db_case <socket> <database> <version> <case>
#include "PB59CustodyClearance.h"
#include "PB59DurableInventoryWriter.h"
#include "mysql_marker_session.h"

#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace PB59::Custody;
using PB59::CustodyDb::CommitFault;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlClearanceSession;
using PB59::CustodyDb::MySqlSession;

namespace
{
std::string caseName, socketPath, databaseName, serverVersion;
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

Durability Expected() { return {serverVersion, 1}; }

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

std::string Q(MySqlSession& admin, std::string const& sql)
{
    auto v = admin.Scalar(sql);
    return v ? *v : "<error>";
}

class GrantSession final : public MySqlSession
{
public:
    using MySqlSession::MySqlSession;
    std::optional<AllocatorIncarnation> allocator = Allocator();
    std::function<void()> afterCommitAllocator;

    [[nodiscard]] bool BeginGrantCapture() noexcept
    {
        auto const tables = Scalar("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() "
            "AND TABLE_NAME IN ('pb59_custody_grant_set', 'pb59_custody_grant_candidate') AND ENGINE = 'InnoDB'");
        return tables && *tables == "2" && BeginAttested();
    }

    [[nodiscard]] std::optional<AllocatorIncarnation> CurrentAllocator() noexcept { return allocator; }
};

struct Mutation
{
    std::vector<std::uint32_t> owners;
    std::vector<std::uint32_t> items;
    std::uint32_t owner = 0, item = 0;
    std::uint8_t slot = 0;
};

class OrdinarySession final : public MySqlSession
{
public:
    using Mutation = ::Mutation;
    using MySqlSession::MySqlSession;
    std::function<void()> duringStage;
    std::size_t staged = 0;

    std::optional<InventoryWriterTransaction> OpenInventoryWrite(StoreScope const&) noexcept
    {
        if (!BeginAttested())
            return std::nullopt;
        auto const generation = Scalar("SELECT last_generation FROM pb59_custody_store");
        if (!generation)
            return std::nullopt;
        _transaction = InventoryWriterTransaction{Allocator(0x33), Thread(), ++_sequence, std::stoull(*generation)};
        return _transaction;
    }

    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() noexcept
    {
        if (!Handle() || mysql_thread_id(Handle()) != Thread())
            return std::nullopt;
        return _transaction;
    }

    std::optional<InventoryWriteFootprint> InspectFootprint(InventoryWriterTransaction const& transaction,
        Mutation const& mutation) noexcept
    {
        if (transaction != _transaction)
            return std::nullopt;
        return InventoryWriteFootprint{mutation.owners, mutation.items};
    }

    std::optional<std::uint64_t> ReadInteger(InventoryWriterTransaction const& transaction, std::string_view sql,
        std::span<Parameter const> parameters) noexcept
    {
        if (transaction != _transaction)
            return std::nullopt;
        return MySqlSession::ReadInteger(sql, parameters);
    }

    bool StageInventoryWrite(InventoryWriterTransaction const& transaction, Mutation const& mutation,
        InventoryWriteFootprint const&) noexcept
    {
        if (transaction != _transaction)
            return false;
        ++staged;
        if (duringStage)
            duringStage();
        std::array const parameters{Parameter(std::uint64_t(mutation.owner)), Parameter(std::uint64_t(0)),
            Parameter(std::uint64_t(mutation.slot)), Parameter(std::uint64_t(mutation.item))};
        return MySqlSession::Execute("REPLACE INTO character_inventory (guid, bag, slot, item) VALUES (?, ?, ?, ?)",
            parameters) == 1;
    }

    bool CommitDurably(InventoryWriterTransaction const& transaction) noexcept
    {
        return transaction == _transaction && MySqlSession::CommitDurably();
    }

    void Abandon() noexcept
    {
        _transaction.reset();
        MySqlSession::Abandon();
    }

private:
    std::optional<InventoryWriterTransaction> _transaction;
    std::uint64_t _sequence = 0;
};

char const* Name(InventoryWriteStatus s)
{
    switch (s)
    {
        case InventoryWriteStatus::Refused: return "Refused";
        case InventoryWriteStatus::OwnerHeld: return "OwnerHeld";
        case InventoryWriteStatus::OriginalHeld: return "OriginalHeld";
        case InventoryWriteStatus::CandidateHeld: return "CandidateHeld";
        case InventoryWriteStatus::Unconfirmed: return "Unconfirmed";
        case InventoryWriteStatus::Committed: return "Committed";
    }
    return "?";
}

char const* Name(WriteStatus s)
{
    return s == WriteStatus::InsertedDurably ? "InsertedDurably" : s == WriteStatus::Unconfirmed ? "Unconfirmed"
        : "Refused";
}

std::array<std::uint32_t, 3> const Originals{101, 102, 103};
ItemWriteEvidence Original() { return {500, 11, 12, 13, 14, 15, Originals}; }

void Store(std::uint64_t generation = 0)
{
    MySqlSession admin(socketPath, databaseName, Expected());
    Check("store_provisioned", admin.Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
        "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, " +
        std::to_string(generation) + ")"));
}

// Owner 500 forward root (1,1) holding 101-103, written by the exact Writer; the writer stays alive for sealing.
struct Root
{
    GrantSession session{socketPath, databaseName, Expected()};
    Writer<GrantSession> writer{session, Scope()};

    Root()
    {
        Store();
        bool const ok = writer.AllocateGeneration() == 1u &&
            writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Original()).status ==
                WriteStatus::InsertedDurably;
        Check("forward_root", ok);
    }

    GrantSealResult Seal(std::span<std::uint32_t const> candidates)
    {
        return writer.SealGrants(GrantCaptureRequest{Scope(), {1, 1}, Original(), Allocator(), candidates});
    }
};

std::string Ledger()
{
    MySqlSession admin(socketPath, databaseName, Expected());
    return Q(admin, "SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_grant_set), "
                    "(SELECT IFNULL(GROUP_CONCAT(item_guid ORDER BY `position`), '-') "
                    "FROM pb59_custody_grant_candidate))");
}

InventoryWriteStatus Ordinary(Mutation mutation, std::function<void(OrdinarySession&)> setup = {})
{
    OrdinarySession session(socketPath, databaseName, Expected());
    if (setup)
        setup(session);
    DurableInventoryWriter<OrdinarySession> writer(session, Scope());
    return writer.Run(mutation);
}

std::string Link(std::uint32_t item)
{
    MySqlSession admin(socketPath, databaseName, Expected());
    return Q(admin, "SELECT IFNULL((SELECT CONCAT(guid, ':', slot) FROM character_inventory WHERE item = " +
        std::to_string(item) + "), '-')");
}

Mutation Write(std::uint32_t owner, std::uint32_t item, std::uint8_t slot)
{
    return Mutation{{owner}, {item}, owner, item, slot};
}

void ExpectOrdinary(std::string const& label, Mutation mutation, InventoryWriteStatus expected, bool written,
    std::function<void(OrdinarySession&)> setup = {})
{
    auto const status = Ordinary(mutation, setup);
    Check(label, status == expected, Name(status));
    auto const link = Link(mutation.item);
    Check(label + (written ? "_row_written" : "_no_row_written"),
        written == (link == std::to_string(mutation.owner) + ":" + std::to_string(mutation.slot)), link);
}

std::map<std::string, std::function<void()>> const Cases{
    {"seal_persists_and_claims_once", [] {
        Root root;
        std::array<std::uint32_t, 2> const candidates{778, 777};
        auto result = root.Seal(candidates);
        Check("sealed_durably", result.status == WriteStatus::InsertedDurably && result.receipt.has_value(),
            Name(result.status));
        Check("ledger_sorted_exact", Ledger() == "1|777,778", Ledger());
        if (result.receipt)
        {
            auto& receipt = *result.receipt;
            Check("claim_777_once", receipt.Claim(Scope(), {1, 1}, Allocator(), Original(), 777) &&
                !receipt.Claim(Scope(), {1, 1}, Allocator(), Original(), 777));
            Check("claim_unknown_refused", !receipt.Claim(Scope(), {1, 1}, Allocator(), Original(), 999));
            Check("claim_other_allocator_refused", !receipt.Claim(Scope(), {1, 1}, Allocator(0x11), Original(), 778));
        }
    }},
    {"seal_refuses_candidate_in_own_originals", [] {
        Root root;
        std::array<std::uint32_t, 1> const candidates{101};
        Check("refused_before_io", root.Seal(candidates).status == WriteStatus::Refused);
        Check("no_ledger_rows", Ledger() == "0|-", Ledger());
    }},
    {"seal_refuses_active_original_of_another_root", [] {
        Root root;
        std::array<std::uint32_t, 1> const other{201};
        {
            // A second forward root (1,2) for owner 600 in the same generation, through the live writer.
            auto second = root.writer.InsertForward(std::move(*root.writer.ReserveForwardAttempt()),
                ItemWriteEvidence{600, 21, 22, 23, 24, 25, other});
            Check("second_root", second.status == WriteStatus::InsertedDurably, Name(second.status));
        }
        auto const result = root.Seal(other);
        Check("unconfirmed", result.status == WriteStatus::Unconfirmed && !result.receipt, Name(result.status));
        Check("no_ledger_rows", Ledger() == "0|-", Ledger());
    }},
    {"seal_twice_for_same_root", [] {
        Root root;
        std::array<std::uint32_t, 1> const first{777};
        std::array<std::uint32_t, 1> const second{778};
        Check("first_seal", root.Seal(first).status == WriteStatus::InsertedDurably);
        auto const again = root.Seal(second);
        Check("second_seal_for_root_unconfirmed", again.status == WriteStatus::Unconfirmed, Name(again.status));
        Check("ledger_unchanged", Ledger() == "1|777", Ledger());
    }},
    {"seal_duplicate_guid_across_roots", [] {
        Root root;
        std::array<std::uint32_t, 1> const candidate{777};
        std::array<std::uint32_t, 1> const other{201};
        Check("root_1_seals_777", root.Seal(candidate).status == WriteStatus::InsertedDurably);
        auto second = root.writer.InsertForward(std::move(*root.writer.ReserveForwardAttempt()),
            ItemWriteEvidence{600, 21, 22, 23, 24, 25, other});
        Check("second_root", second.status == WriteStatus::InsertedDurably, Name(second.status));
        auto const again = root.writer.SealGrants(GrantCaptureRequest{Scope(), {1, 2},
            ItemWriteEvidence{600, 21, 22, 23, 24, 25, other}, Allocator(), candidate});
        Check("root_2_sealing_same_guid_unconfirmed", again.status == WriteStatus::Unconfirmed, Name(again.status));
        Check("ledger_unchanged", Ledger() == "1|777", Ledger());
    }},
    {"seal_allocator_changed_at_commit", [] {
        Root root;
        root.session.afterCommit = [&](bool) { root.session.allocator = Allocator(0x77); };
        std::array<std::uint32_t, 1> const candidate{777};
        auto const result = root.Seal(candidate);
        Check("unconfirmed_without_receipt", result.status == WriteStatus::Unconfirmed && !result.receipt,
            Name(result.status));
        Check("ledger_nevertheless_durable", Ledger() == "1|777", Ledger());
        Check("writer_dead", !root.writer.ReserveForwardAttempt());
    }},
    {"seal_lost_acknowledgement", [] {
        Root root;
        root.session.commitFault = CommitFault::AcknowledgementLost;
        std::array<std::uint32_t, 1> const candidate{777};
        auto const result = root.Seal(candidate);
        Check("unconfirmed_without_receipt", result.status == WriteStatus::Unconfirmed && !result.receipt,
            Name(result.status));
        Check("ledger_nevertheless_durable", Ledger() == "1|777", Ledger());
    }},
    {"ordinary_writes_unheld_owner", [] {
        Root root;
        ExpectOrdinary("unrelated_owner_committed", Write(600, 601, 1), InventoryWriteStatus::Committed, true);
    }},
    {"ordinary_owner_held", [] {
        Root root;
        ExpectOrdinary("owner_500_held", Write(500, 501, 1), InventoryWriteStatus::OwnerHeld, false);
    }},
    {"ordinary_original_held", [] {
        Root root;
        ExpectOrdinary("original_101_held", Write(600, 101, 1), InventoryWriteStatus::OriginalHeld, false);
    }},
    {"ordinary_candidate_held", [] {
        Root root;
        std::array<std::uint32_t, 1> const candidate{777};
        Check("sealed", root.Seal(candidate).status == WriteStatus::InsertedDurably);
        ExpectOrdinary("candidate_777_held", Write(600, 777, 1), InventoryWriteStatus::CandidateHeld, false);
    }},
    {"ordinary_after_clearance_uses_retained_history", [] {
        Root root;
        std::array<std::uint32_t, 1> const candidate{777};
        Check("sealed", root.Seal(candidate).status == WriteStatus::InsertedDurably);
        {
            MySqlClearanceSession s(socketPath, databaseName, Expected());
            OperatorClearance<MySqlClearanceSession> clearance(s, Scope());
            ClearanceDigest digest{};
            digest.fill(0xAB);
            auto const status = clearance.Clear(ClearanceRequest{Scope(), {1, 1}, Original(), std::nullopt,
                "operator-1", Resolution::VerifiedUnchanged, digest});
            Check("root_cleared", status == ClearanceStatus::ClearedDurably);
        }
        Check("ledger_retained_after_clearance", Ledger() == "1|777", Ledger());
        ExpectOrdinary("owner_500_committed", Write(500, 501, 1), InventoryWriteStatus::Committed, true);
        ExpectOrdinary("original_101_committed", Write(600, 101, 2), InventoryWriteStatus::Committed, true);
        ExpectOrdinary("candidate_777_committed", Write(600, 777, 3), InventoryWriteStatus::Committed, true);
    }},
    {"ordinary_missing_ledger", [] {
        Store(1);
        ExpectOrdinary("refused_without_grant_tables", Write(600, 601, 1), InventoryWriteStatus::Refused, false);
    }},
    {"ordinary_lost_acknowledgement", [] {
        Root root;
        ExpectOrdinary("unconfirmed", Write(600, 601, 1), InventoryWriteStatus::Unconfirmed, true,
            [](OrdinarySession& s) { s.commitFault = CommitFault::AcknowledgementLost; });
    }},
    {"ordinary_write_scans_retained_history", [] {
        Root root;
        {
            // HARNESS: 2000 synthetic retained (cleared) forward roots, inserted directly, as a long-running realm
            // accumulates. They satisfy every CHECK; no member or key rows are needed for this measurement.
            MySqlSession admin(socketPath, databaseName, Expected());
            bool ok = admin.Raw("SET SESSION cte_max_recursion_depth = 10000") && admin.Raw(
                "INSERT INTO pb59_custody_attempt (installation_id, realm_id, generation, ordinal, kind, owner_guid, "
                "owner_incarnation, session_incarnation, operation_ticket, stamp_session, stamp_revision, item_count, "
                "cleared_at, resolved_by, resolution_code, evidence_digest) WITH RECURSIVE n(i) AS (SELECT 1 UNION "
                "ALL SELECT i + 1 FROM n WHERE i < 2000) SELECT 7, 1, 1, 100 + i, 1, 1000 + i, 1, 1, 1, 1, 1, 0, "
                "NOW(6), 'operator-1', 1, UNHEX(REPEAT('AB', 32)) FROM n");
            Check("history_inserted", ok);
        }
        std::string locks;
        auto const status = Ordinary(Write(600, 601, 1), [&](OrdinarySession& s) {
            s.duringStage = [&] {
                auto v = s.Scalar("SELECT CONCAT_WS('|', IFNULL(SUM(OBJECT_NAME = 'pb59_custody_attempt'), 0), "
                    "COUNT(*)) FROM performance_schema.data_locks WHERE THREAD_ID = PS_CURRENT_THREAD_ID() "
                    "AND LOCK_TYPE = 'RECORD'");
                locks = v ? *v : "<error>";
            };
        });
        Check("committed", status == InventoryWriteStatus::Committed, Name(status));
        auto const attemptLocks = locks.empty() ? 0ul : std::stoul(locks.substr(0, locks.find('|')));
        // The unresolved predicates (kind = 1 AND cleared_at IS NULL) use ix_pb59_unresolved_root, so an ordinary
        // write visits only unresolved roots: 2000 retained cleared roots add no locks.
        Check("retained_history_not_scanned", attemptLocks > 0 && attemptLocks < 10,
            "attempt|all record locks = " + locks);
    }},
    {"exclusive_first_marker_refuses_ordinary", [] {
        Store();
        GrantSession s(socketPath, databaseName, Expected());
        Writer<GrantSession> writer(s, Scope());
        Check("allocate", writer.AllocateGeneration() == 1u);
        std::optional<InventoryWriteStatus> during;
        s.beforeStatement = [&](std::string_view sql, std::size_t) {
            if (!during && sql.starts_with("INSERT INTO pb59_custody_active_owner"))
                during = Ordinary(Write(600, 601, 1));
        };
        auto const forward = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Original());
        Check("ordinary_refused_while_marker_holds_store", during == InventoryWriteStatus::Refused,
            during ? Name(*during) : "not reached");
        Check("marker_then_committed", forward.status == WriteStatus::InsertedDurably, Name(forward.status));
        Check("no_ordinary_row", Link(601) == "-", Link(601));
    }},
    {"exclusive_first_seal_refuses_ordinary", [] {
        Root root;
        std::optional<InventoryWriteStatus> during;
        root.session.beforeStatement = [&](std::string_view sql, std::size_t) {
            if (!during && sql.starts_with("INSERT INTO pb59_custody_grant_set"))
                during = Ordinary(Write(600, 601, 1));
        };
        std::array<std::uint32_t, 1> const candidate{777};
        auto const sealed = root.Seal(candidate);
        Check("ordinary_refused_while_seal_holds_store", during == InventoryWriteStatus::Refused,
            during ? Name(*during) : "not reached");
        Check("seal_then_committed", sealed.status == WriteStatus::InsertedDurably, Name(sealed.status));
    }},
    {"exclusive_first_clearance_refuses_ordinary", [] {
        { Root root; }
        MySqlClearanceSession s(socketPath, databaseName, Expected());
        std::optional<InventoryWriteStatus> during;
        s.beforeStatement = [&](std::string_view sql, std::size_t) {
            if (!during && sql.starts_with("UPDATE pb59_custody_attempt SET cleared_at"))
                during = Ordinary(Write(600, 601, 1));
        };
        OperatorClearance<MySqlClearanceSession> clearance(s, Scope());
        ClearanceDigest digest{};
        digest.fill(0xAB);
        auto const status = clearance.Clear(ClearanceRequest{Scope(), {1, 1}, Original(), std::nullopt, "operator-1",
            Resolution::VerifiedUnchanged, digest});
        Check("ordinary_refused_while_clearance_holds_store", during == InventoryWriteStatus::Refused,
            during ? Name(*during) : "not reached");
        Check("clearance_then_committed", status == ClearanceStatus::ClearedDurably);
    }},
    {"ordinary_first_blocks_marker", [] {
        Store(1);
        std::optional<WriteStatus> during;
        std::vector<unsigned int> markerErrors;
        auto const status = Ordinary(Write(600, 601, 1), [&](OrdinarySession& s) {
            s.duringStage = [&] {
                GrantSession m(socketPath, databaseName, Expected());
                (void)m.Raw("SET SESSION innodb_lock_wait_timeout = 1");
                Writer<GrantSession> writer(m, Scope());
                if (writer.AllocateGeneration() == 1u)
                    during = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Original()).status;
                else
                    during = WriteStatus::Refused;
                markerErrors = m.Errors();
            };
        });
        Check("marker_waits_then_times_out_while_ordinary_holds_share_lock",
            during == WriteStatus::Refused || during == WriteStatus::Unconfirmed,
            std::string(during ? Name(*during) : "not reached") + " errors=" + [&] {
                std::string e;
                for (auto x : markerErrors)
                    e += std::to_string(x) + ",";
                return e;
            }());
        Check("marker_saw_lock_wait_timeout", std::ranges::find(markerErrors, 1205u) != markerErrors.end());
        Check("ordinary_then_committed", status == InventoryWriteStatus::Committed, Name(status));
    }},
};
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, fn] : Cases)
            std::cout << name << "\n";
        return 0;
    }
    if (argc != 5)
        return 64;
    socketPath = argv[1];
    databaseName = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    auto const found = Cases.find(caseName);
    if (found == Cases.end())
        return 64;
    if (mysql_library_init(0, nullptr, nullptr))
        return 2;
    found->second();
    mysql_library_end();
    return allOk ? 0 : 1;
}
