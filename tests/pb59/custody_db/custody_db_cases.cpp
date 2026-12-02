// TEST-ONLY custody store acceptance cases against a disposable, socket-only MySQL instance.
// Drives the exact PB59CustodyWriter.h Writer and PB59CustodyBoot.h InspectBeforeUpdates, unchanged, through
// mysql_marker_session.h. Run only through run_custody_db_acceptance.py. Each case uses its own new database.
//
// Output: one JSON object per line: {"case": ..., "check": ..., "ok": true|false, "detail": ...}.
// Exit status 0 only if every check of the requested case passed.

#include "mysql_marker_session.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace PB59::Custody;
using PB59::CustodyDb::CommitFault;
using PB59::CustodyDb::Durability;
using PB59::CustodyDb::MySqlSession;

namespace
{
struct Options
{
    std::string socket;
    std::string schema;
    std::string version;
    std::string caseName;
    std::string phase = "run";
};

Options options;
bool allOk = true;

std::string Escape(std::string const& text)
{
    std::string out;
    for (char c : text)
    {
        if (c == '"' || c == '\\')
            out += '\\';
        if (static_cast<unsigned char>(c) < 32)
            out += ' ';
        else
            out += c;
    }
    return out;
}

void Check(std::string const& check, bool ok, std::string const& detail = {})
{
    allOk = allOk && ok;
    std::cout << "{\"case\": \"" << options.caseName << "\", \"check\": \"" << check << "\", \"ok\": "
              << (ok ? "true" : "false") << ", \"detail\": \"" << Escape(detail) << "\"}" << std::endl;
}

std::string Database() { return "pb59c_" + options.caseName; }

Durability Expected() { return {options.version, 1}; }

StoreScope Scope()
{
    StoreScope scope{7, 1, {}};
    for (std::size_t i = 0; i < scope.epoch.size(); ++i)
        scope.epoch[i] = static_cast<std::uint8_t>(i + 1);
    return scope;
}

std::string EpochHex() { return "0x0102030405060708090A0B0C0D0E0F10"; }

std::string Join(std::vector<unsigned int> const& values)
{
    std::string out;
    for (auto v : values)
        out += (out.empty() ? "" : ",") + std::to_string(v);
    return out;
}

bool HasError(MySqlSession const& session, unsigned int error)
{
    for (auto e : session.Errors())
        if (e == error)
            return true;
    return false;
}

// A separate connection for provisioning, fault injection and readback; never used by the Writer.
std::unique_ptr<MySqlSession> Admin(std::string const& database = {})
{
    auto admin = std::make_unique<MySqlSession>(options.socket, database, Expected());
    if (!admin->Open())
    {
        Check("admin_connect", false, "cannot connect");
        std::exit(2);
    }
    return admin;
}

std::string Q(MySqlSession& admin, std::string const& sql)
{
    auto v = admin.Scalar(sql);
    return v ? *v : std::string("<error ") + Join(admin.Errors()) + ">";
}

void Provision()
{
    auto admin = Admin();
    if (!admin->Raw("CREATE DATABASE `" + Database() + "`") || !admin->Raw("USE `" + Database() + "`"))
    {
        Check("provision_database", false, Join(admin->Errors()));
        std::exit(2);
    }
    std::ifstream file(options.schema);
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string text;
    for (std::string line; std::getline(buffer, line);)
        if (line.rfind("--", 0) != 0)
            text += line + "\n";
    std::size_t start = 0;
    int applied = 0;
    while (true)
    {
        std::size_t const end = text.find(';', start);
        std::string statement = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (statement.find_first_not_of(" \n\t") != std::string::npos)
        {
            if (!admin->Raw(statement))
            {
                Check("schema_statement_" + std::to_string(applied + 1), false, Join(admin->Errors()));
                std::exit(2);
            }
            ++applied;
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    if (applied != 5 || !admin->Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
                                    "restore_epoch, last_generation) VALUES (7, 1, 1, " + EpochHex() + ", 0)"))
    {
        Check("provision_store", false, "applied=" + std::to_string(applied) + " " + Join(admin->Errors()));
        std::exit(2);
    }
}

std::string Rows(MySqlSession& admin)
{
    return Q(admin, "SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_attempt), "
                    "(SELECT COUNT(*) FROM pb59_custody_member), (SELECT COUNT(*) FROM pb59_custody_active_owner), "
                    "(SELECT COUNT(*) FROM pb59_custody_active_item), "
                    "(SELECT last_generation FROM pb59_custody_store))");
}

ItemWriteEvidence Evidence(std::uint32_t owner, std::span<std::uint32_t const> items, std::uint64_t ticket = 13)
{
    return ItemWriteEvidence{owner, 11, 12, ticket, 14, 15, items};
}

char const* Status(WriteStatus s)
{
    switch (s)
    {
        case WriteStatus::Refused: return "Refused";
        case WriteStatus::Unconfirmed: return "Unconfirmed";
        case WriteStatus::InsertedDurably: return "InsertedDurably";
    }
    return "?";
}

char const* Boot(BootStatus s)
{
    switch (s)
    {
        case BootStatus::Unconfirmed: return "Unconfirmed";
        case BootStatus::Unresolved: return "Unresolved";
        case BootStatus::Ready: return "Ready";
    }
    return "?";
}

BootStatus BootScan(GrantIsolation grant = GrantIsolation::Accepted)
{
    MySqlSession session(options.socket, Database(), Expected());
    session.grantIsolation = grant;
    return InspectBeforeUpdates(session, Scope());
}

// Pause point for the crash cases: the runner kills mysqld while this process waits for a line on stdin.
void Hold(std::string const& where)
{
    std::cout << "HOLD " << where << std::endl;
    std::string line;
    std::getline(std::cin, line);
}

std::array<std::uint32_t, 3> const ItemsA{101, 102, 103};

// ---------------------------------------------------------------------------------------------------------------

void SchemaApplies()
{
    Provision();
    auto admin = Admin(Database());
    Check("five_innodb_tables", Q(*admin, "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = "
        "DATABASE() AND TABLE_NAME LIKE 'pb59\\_custody\\_%' AND ENGINE = 'InnoDB'") == "5");
    Check("check_constraints_enforced", Q(*admin, "SELECT COUNT(*) FROM information_schema.TABLE_CONSTRAINTS WHERE "
        "TABLE_SCHEMA = DATABASE() AND CONSTRAINT_TYPE = 'CHECK' AND ENFORCED = 'YES'") == "7");
    Check("foreign_keys", Q(*admin, "SELECT COUNT(*) FROM information_schema.TABLE_CONSTRAINTS WHERE "
        "TABLE_SCHEMA = DATABASE() AND CONSTRAINT_TYPE = 'FOREIGN KEY'") == "5");
    bool const badKind = !admin->Raw("INSERT INTO pb59_custody_attempt (installation_id, realm_id, generation, "
        "ordinal, kind, owner_guid, owner_incarnation, session_incarnation, operation_ticket, stamp_session, "
        "stamp_revision, item_count) VALUES (7, 1, 1, 1, 3, 1, 1, 1, 1, 1, 1, 1)");
    Check("kind_3_rejected_by_check", badKind && HasError(*admin, 3819), Join(admin->Errors()));
    bool const orphan = !admin->Raw("INSERT INTO pb59_custody_attempt (installation_id, realm_id, generation, "
        "ordinal, kind, owner_guid, owner_incarnation, session_incarnation, operation_ticket, stamp_session, "
        "stamp_revision, item_count) VALUES (8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1)");
    Check("attempt_outside_store_rejected_by_fk", orphan && HasError(*admin, 1452), Join(admin->Errors()));
    bool const crossGeneration = !admin->Raw("INSERT INTO pb59_custody_attempt (installation_id, realm_id, "
        "generation, ordinal, kind, root_generation, root_ordinal, owner_guid, owner_incarnation, "
        "session_incarnation, operation_ticket, stamp_session, stamp_revision, receipt_slot, receipt_serial, "
        "save_sequence, item_count) VALUES (7, 1, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1)");
    Check("recovery_across_generation_rejected_by_check", crossGeneration && HasError(*admin, 3819),
        Join(admin->Errors()));
    Check("no_rows_after_rejections", Rows(*admin) == "0|0|0|0|0", Rows(*admin));
}

void EmptyStoreBoot()
{
    Provision();
    Check("boot_ready_on_empty_store", BootScan() == BootStatus::Ready, Boot(BootScan()));
    Check("boot_unconfirmed_without_grant_acceptance",
        BootScan(GrantIsolation::Unverified) == BootStatus::Unconfirmed, Boot(BootScan(GrantIsolation::Unverified)));
    Check("boot_unconfirmed_on_refused_grants", BootScan(GrantIsolation::Refused) == BootStatus::Unconfirmed);
    {
        MySqlSession session(options.socket, Database(), Expected());
        Writer<MySqlSession> writer(session, Scope());
        auto const generation = writer.AllocateGeneration();
        Check("allocate_generation_1", generation == 1u);
        Check("second_allocation_on_same_writer_refused", !writer.AllocateGeneration());
    }
    Check("boot_ready_after_allocation_without_custody", BootScan() == BootStatus::Ready);
    auto admin = Admin(Database());
    Check("store_generation_persisted", Rows(*admin) == "0|0|0|0|1", Rows(*admin));
    Check("second_store_scope_inserted", admin->Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, "
        "format_version, restore_epoch, last_generation) VALUES (9, 1, 1, " + EpochHex() + ", 0)"));
    Check("boot_unconfirmed_with_two_store_scopes", BootScan() == BootStatus::Unconfirmed, Boot(BootScan()));
}

void ForwardPersists()
{
    Provision();
    std::optional<WriteResult> result;
    {
        MySqlSession session(options.socket, Database(), Expected());
        Writer<MySqlSession> writer(session, Scope());
        Check("allocate", writer.AllocateGeneration() == 1u);
        auto reservation = writer.ReserveForwardAttempt();
        Check("reserve", reservation.has_value());
        auto const evidence = Evidence(500, ItemsA);
        result.emplace(writer.InsertForward(std::move(*reservation), evidence));
        Check("inserted_durably", result->status == WriteStatus::InsertedDurably, Status(result->status));
        Check("attempt_1_1", result->attempt == Attempt{1, 1});
        Check("receipt_present", result->admission.has_value());
        Check("receipt_consumes_once", std::move(*result->admission).ConsumeForward(Scope(), {1, 1}, evidence));
        Check("receipt_second_consume_refused", !std::move(*result->admission).ConsumeForward(Scope(), {1, 1},
            evidence));
    }
    auto admin = Admin(Database());
    Check("rows_after_forward", Rows(*admin) == "1|3|1|3|1", Rows(*admin));
    Check("attempt_row_exact", Q(*admin, "SELECT CONCAT_WS(',', generation, ordinal, kind, owner_guid, "
        "owner_incarnation, session_incarnation, operation_ticket, stamp_session, stamp_revision, item_count, "
        "IFNULL(root_generation, 'N'), IFNULL(cleared_at, 'N')) FROM pb59_custody_attempt")
        == "1,1,1,500,11,12,13,14,15,3,N,N");
    Check("members_in_order", Q(*admin, "SELECT GROUP_CONCAT(CONCAT(position, ':', item_guid) ORDER BY position) "
        "FROM pb59_custody_member") == "0:101,1:102,2:103");
    Check("active_items_owned_by_root", Q(*admin, "SELECT GROUP_CONCAT(item_guid ORDER BY item_guid) FROM "
        "pb59_custody_active_item WHERE generation = 1 AND ordinal = 1") == "101,102,103");
    Check("active_owner_row", Q(*admin, "SELECT CONCAT_WS(',', owner_guid, generation, ordinal) FROM "
        "pb59_custody_active_owner") == "500,1,1");
    Check("boot_unresolved_after_success", BootScan() == BootStatus::Unresolved, Boot(BootScan()));
    {
        MySqlSession session(options.socket, Database(), Expected());
        Writer<MySqlSession> next(session, Scope());
        Check("next_writer_allocation_refused_while_custody_held", !next.AllocateGeneration());
    }
    Check("generation_unchanged_after_refused_allocation", Rows(*admin) == "1|3|1|3|1", Rows(*admin));
}

void DuplicateOwner()
{
    Provision();
    MySqlSession session(options.socket, Database(), Expected());
    Writer<MySqlSession> writer(session, Scope());
    Check("allocate", writer.AllocateGeneration() == 1u);
    std::array<std::uint32_t, 1> const first{101};
    std::array<std::uint32_t, 1> const second{201};
    auto r1 = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Evidence(500, first));
    Check("first_forward_inserted", r1.status == WriteStatus::InsertedDurably, Status(r1.status));
    auto r2 = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Evidence(500, second, 99));
    Check("second_forward_same_owner_unconfirmed", r2.status == WriteStatus::Unconfirmed && !r2.admission,
        Status(r2.status));
    Check("server_reported_duplicate_key", HasError(session, 1062), Join(session.Errors()));
    Check("writer_dead_after_failure", !writer.ReserveForwardAttempt() && !session.Open());
    auto admin = Admin(Database());
    Check("only_first_root_persisted", Rows(*admin) == "1|1|1|1|1", Rows(*admin));
    Check("second_attempt_absent", Q(*admin, "SELECT COUNT(*) FROM pb59_custody_attempt WHERE ordinal = 2") == "0");
    Check("item_201_not_held", Q(*admin, "SELECT COUNT(*) FROM pb59_custody_active_item WHERE item_guid = 201")
        == "0");
}

void DuplicateItem()
{
    Provision();
    MySqlSession session(options.socket, Database(), Expected());
    Writer<MySqlSession> writer(session, Scope());
    Check("allocate", writer.AllocateGeneration() == 1u);
    std::array<std::uint32_t, 2> const a{101, 102};
    std::array<std::uint32_t, 3> const b{103, 104, 101};
    auto r1 = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Evidence(500, a));
    Check("owner_500_inserted", r1.status == WriteStatus::InsertedDurably, Status(r1.status));
    auto r2 = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Evidence(600, b));
    Check("owner_600_with_held_item_unconfirmed", r2.status == WriteStatus::Unconfirmed, Status(r2.status));
    Check("server_reported_duplicate_key", HasError(session, 1062), Join(session.Errors()));
    auto admin = Admin(Database());
    Check("whole_second_transaction_rolled_back", Rows(*admin) == "1|2|1|2|1", Rows(*admin));
    Check("items_103_104_not_held", Q(*admin, "SELECT COUNT(*) FROM pb59_custody_active_item WHERE item_guid IN "
        "(103, 104)") == "0");
    Check("owner_600_absent", Q(*admin, "SELECT COUNT(*) FROM pb59_custody_active_owner WHERE owner_guid = 600")
        == "0");
    Check("item_101_still_held_by_owner_500_root", Q(*admin, "SELECT CONCAT(generation, ',', ordinal) FROM "
        "pb59_custody_active_item WHERE item_guid = 101") == "1,1");
}

struct RecoveryFixture
{
    MySqlSession session{options.socket, Database(), Expected()};
    Writer<MySqlSession> writer{session, Scope()};
    std::array<std::uint32_t, 2> items{101, 102};
    Attempt root{};

    bool Start()
    {
        if (writer.AllocateGeneration() != 1u)
            return false;
        auto r = writer.InsertForward(std::move(*writer.ReserveForwardAttempt()), Evidence(500, items));
        root = r.attempt;
        return r.status == WriteStatus::InsertedDurably;
    }

    RecoveryEvidence Recovery(std::span<std::uint32_t const> members, std::uint64_t incarnation = 11,
        std::uint64_t serial = 1)
    {
        ItemWriteEvidence writes{500, incarnation, 12, 13, 14, 16, members};
        return RecoveryEvidence{root, writes, 0, serial, 1};
    }
};

void RecoveryExact()
{
    Provision();
    RecoveryFixture f;
    Check("forward_root", f.Start());
    auto const evidence = f.Recovery(f.items);
    auto reservation = f.writer.ReserveRecoveryAttempt(f.root);
    auto r = f.writer.InsertRecovery(std::move(*reservation), evidence);
    Check("recovery_inserted_durably", r.status == WriteStatus::InsertedDurably, Status(r.status));
    Check("recovery_attempt_1_2", r.attempt == Attempt{1, 2});
    Check("recovery_receipt_consumes_once", r.admission && std::move(*r.admission).ConsumeRecovery(Scope(), {1, 2},
        evidence) && !std::move(*r.admission).ConsumeRecovery(Scope(), {1, 2}, evidence));
    auto admin = Admin(Database());
    Check("recovery_row_exact", Q(*admin, "SELECT CONCAT_WS(',', kind, root_generation, root_ordinal, receipt_slot, "
        "receipt_serial, save_sequence, item_count) FROM pb59_custody_attempt WHERE ordinal = 2") == "2,1,1,0,1,1,2");
    Check("recovery_members_exact", Q(*admin, "SELECT GROUP_CONCAT(item_guid ORDER BY position) FROM "
        "pb59_custody_member WHERE ordinal = 2") == "101,102");
    Check("recovery_adds_no_active_item_or_owner", Rows(*admin) == "2|4|1|2|1", Rows(*admin));
    Check("boot_unresolved_with_uncleared_root", BootScan() == BootStatus::Unresolved);
    // One recovery child per root: a second recovery for the same root is refused by uq_pb59_recovery_root.
    auto again = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(f.items,
        11, 2));
    Check("second_recovery_same_root_unconfirmed", again.status == WriteStatus::Unconfirmed, Status(again.status));
    Check("second_recovery_duplicate_key", HasError(f.session, 1062), Join(f.session.Errors()));
    Check("rows_unchanged_after_second_recovery", Rows(*admin) == "2|4|1|2|1", Rows(*admin));
}

void RecoverySubset()
{
    Provision();
    RecoveryFixture f;
    Check("forward_root", f.Start());
    std::array<std::uint32_t, 1> const subset{102};
    auto r = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(subset));
    Check("recovery_of_root_subset_inserted", r.status == WriteStatus::InsertedDurably, Status(r.status));
    auto admin = Admin(Database());
    Check("subset_member_only", Q(*admin, "SELECT GROUP_CONCAT(item_guid) FROM pb59_custody_member WHERE ordinal = 2")
        == "102");
}

void RecoveryNewItem()
{
    Provision();
    RecoveryFixture f;
    Check("forward_root", f.Start());
    std::array<std::uint32_t, 3> const mixed{101, 102, 999};
    auto r = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(mixed));
    Check("mixed_original_and_new_item_unconfirmed", r.status == WriteStatus::Unconfirmed && !r.admission,
        Status(r.status));
    auto admin = Admin(Database());
    Check("no_recovery_row_or_members", Rows(*admin) == "1|2|1|2|1", Rows(*admin));
    Check("new_item_999_never_held", Q(*admin, "SELECT COUNT(*) FROM pb59_custody_active_item WHERE item_guid = 999")
        == "0");
    Check("boot_unresolved_root_kept", BootScan() == BootStatus::Unresolved);
}

void RecoveryNewOnly()
{
    Provision();
    RecoveryFixture f;
    Check("forward_root", f.Start());
    std::array<std::uint32_t, 1> const fresh{999};
    auto r = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(fresh));
    Check("new_only_recovery_unconfirmed", r.status == WriteStatus::Unconfirmed, Status(r.status));
    auto admin = Admin(Database());
    Check("no_recovery_rows", Rows(*admin) == "1|2|1|2|1", Rows(*admin));
}

void RecoveryWrongIdentity()
{
    Provision();
    RecoveryFixture f;
    Check("forward_root", f.Start());
    auto r = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(f.items, 77));
    Check("recovery_with_other_owner_incarnation_unconfirmed", r.status == WriteStatus::Unconfirmed,
        Status(r.status));
    auto admin = Admin(Database());
    Check("no_recovery_rows", Rows(*admin) == "1|2|1|2|1", Rows(*admin));
}

void StaleWriterFenced()
{
    Provision();
    MySqlSession s1(options.socket, Database(), Expected());
    MySqlSession s2(options.socket, Database(), Expected());
    Writer<MySqlSession> w1(s1, Scope());
    Writer<MySqlSession> w2(s2, Scope());
    Check("w1_generation_1", w1.AllocateGeneration() == 1u);
    auto stale = w1.ReserveForwardAttempt();
    Check("w2_generation_2", w2.AllocateGeneration() == 2u);
    std::array<std::uint32_t, 1> const items{101};
    auto r1 = w1.InsertForward(std::move(*stale), Evidence(500, items));
    Check("stale_w1_forward_unconfirmed", r1.status == WriteStatus::Unconfirmed, Status(r1.status));
    auto admin = Admin(Database());
    Check("no_rows_from_stale_writer", Rows(*admin) == "0|0|0|0|2", Rows(*admin));
    auto r2 = w2.InsertForward(std::move(*w2.ReserveForwardAttempt()), Evidence(500, items));
    Check("current_w2_forward_inserted", r2.status == WriteStatus::InsertedDurably && r2.attempt == Attempt{2, 1},
        Status(r2.status));
}

void AllocationBlocked()
{
    Provision();
    {
        MySqlSession s(options.socket, Database(), Expected());
        Writer<MySqlSession> w(s, Scope());
        Check("allocate", w.AllocateGeneration() == 1u);
        auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
        Check("forward", r.status == WriteStatus::InsertedDurably);
    }
    MySqlSession s(options.socket, Database(), Expected());
    Writer<MySqlSession> w(s, Scope());
    Check("restart_writer_allocation_refused", !w.AllocateGeneration());
    Check("restart_writer_cannot_reserve", !w.ReserveForwardAttempt());
    auto admin = Admin(Database());
    Check("generation_not_advanced", Rows(*admin) == "1|3|1|3|1", Rows(*admin));
}

void LockContention()
{
    Provision();
    MySqlSession s(options.socket, Database(), Expected());
    Check("session_lock_wait_timeout_1s", s.Raw("SET SESSION innodb_lock_wait_timeout = 1"));
    Writer<MySqlSession> w(s, Scope());
    Check("allocate", w.AllocateGeneration() == 1u);
    auto blocker = Admin(Database());
    Check("blocker_holds_store_row", blocker->Raw("START TRANSACTION") &&
        blocker->Scalar("SELECT last_generation FROM pb59_custody_store FOR UPDATE").has_value());
    auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
    Check("forward_under_contention_unconfirmed", r.status == WriteStatus::Unconfirmed, Status(r.status));
    Check("server_reported_lock_wait_timeout", HasError(s, 1205), Join(s.Errors()));
    Check("blocker_released", blocker->Raw("COMMIT"));
    auto admin = Admin(Database());
    Check("no_rows_after_contention", Rows(*admin) == "0|0|0|0|1", Rows(*admin));
}

void ConnectionKilled()
{
    Provision();
    MySqlSession s(options.socket, Database(), Expected());
    Writer<MySqlSession> w(s, Scope());
    Check("allocate", w.AllocateGeneration() == 1u);
    auto killer = Admin(Database());
    bool killed = false;
    s.beforeStatement = [&](std::string_view sql, std::size_t) {
        if (!killed && sql.starts_with("INSERT INTO pb59_custody_active_owner"))
            killed = killer->Raw("KILL CONNECTION " + std::to_string(s.Thread()));
    };
    auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
    Check("kill_issued_after_attempt_row_insert", killed);
    Check("forward_unconfirmed_after_kill", r.status == WriteStatus::Unconfirmed, Status(r.status));
    Check("client_saw_lost_connection", HasError(s, 2013) || HasError(s, 2006) || HasError(s, 4031),
        Join(s.Errors()));
    Check("no_reconnect_session_closed", !s.Open());
    auto admin = Admin(Database());
    Check("attempt_row_rolled_back", Rows(*admin) == "0|0|0|0|1", Rows(*admin));
    Check("boot_ready_nothing_held", BootScan() == BootStatus::Ready);
}

void LostAcknowledgement()
{
    Provision();
    MySqlSession s(options.socket, Database(), Expected());
    Writer<MySqlSession> w(s, Scope());
    Check("allocate", w.AllocateGeneration() == 1u);
    s.commitFault = CommitFault::AcknowledgementLost;
    auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
    Check("forward_unconfirmed_without_receipt", r.status == WriteStatus::Unconfirmed && !r.admission,
        Status(r.status));
    auto admin = Admin(Database());
    Check("marker_is_nevertheless_durable", Rows(*admin) == "1|3|1|3|1", Rows(*admin));
    Check("boot_unresolved_fail_closed", BootScan() == BootStatus::Unresolved);
}

void Capacity()
{
    Provision();
    MySqlSession s(options.socket, Database(), Expected());
    Writer<MySqlSession> w(s, Scope());
    Check("allocate", w.AllocateGeneration() == 1u);
    int inserted = 0;
    for (std::uint32_t owner = 1; owner <= 256; ++owner)
    {
        std::array<std::uint32_t, 1> const item{1000 + owner};
        if (w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(owner, item)).status ==
            WriteStatus::InsertedDurably)
            ++inserted;
    }
    Check("256_distinct_owners_inserted", inserted == 256, std::to_string(inserted));
    std::array<std::uint32_t, 1> const item{5000};
    auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(257, item));
    Check("257th_owner_unconfirmed", r.status == WriteStatus::Unconfirmed, Status(r.status));
    auto admin = Admin(Database());
    Check("exactly_256_roots", Rows(*admin) == "256|256|256|256|1", Rows(*admin));
}

void DurabilityAttestation()
{
    Provision();
    auto admin = Admin(Database());
    Check("set_flush_2", admin->Raw("SET GLOBAL innodb_flush_log_at_trx_commit = 2"));
    {
        MySqlSession s(options.socket, Database(), Expected());
        Writer<MySqlSession> w(s, Scope());
        Check("allocation_refused_when_flush_is_2", !w.AllocateGeneration());
    }
    Check("restore_flush_1", admin->Raw("SET GLOBAL innodb_flush_log_at_trx_commit = 1"));
    {
        MySqlSession s(options.socket, Database(), Durability{"8.0.45", 1});
        Writer<MySqlSession> w(s, Scope());
        Check("allocation_refused_for_other_server_version", !w.AllocateGeneration());
    }
    Check("store_untouched", Rows(*admin) == "0|0|0|0|0", Rows(*admin));
    {
        MySqlSession s(options.socket, Database(), Expected());
        Writer<MySqlSession> w(s, Scope());
        Check("allocation_after_restore", w.AllocateGeneration() == 1u);
    }
}

// Crash cases: "write" phase runs against the server and pauses with HOLD; the runner SIGKILLs mysqld, restarts
// it, then releases the pause. "verify" phase runs on the restarted server.
void CrashBeforeCommit()
{
    if (options.phase == "write")
    {
        Provision();
        MySqlSession s(options.socket, Database(), Expected());
        Writer<MySqlSession> w(s, Scope());
        Check("allocate", w.AllocateGeneration() == 1u);
        s.beforeStatement = [&](std::string_view sql, std::size_t) {
            if (sql == "COMMIT")
                Hold("before_forward_commit");
        };
        auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
        Check("forward_unconfirmed_after_server_crash", r.status == WriteStatus::Unconfirmed, Status(r.status));
        return;
    }
    auto admin = Admin(Database());
    Check("nothing_persisted_but_generation", Rows(*admin) == "0|0|0|0|1", Rows(*admin));
    Check("boot_ready_after_restart", BootScan() == BootStatus::Ready);
}

void CrashAfterCommit()
{
    if (options.phase == "write")
    {
        Provision();
        MySqlSession s(options.socket, Database(), Expected());
        Writer<MySqlSession> w(s, Scope());
        Check("allocate", w.AllocateGeneration() == 1u);
        bool held = false;
        s.afterCommit = [&](bool committed) {
            if (!held && committed && s.Statements() > 8)
            {
                held = true;
                Hold("after_forward_commit");
            }
        };
        auto r = w.InsertForward(std::move(*w.ReserveForwardAttempt()), Evidence(500, ItemsA));
        Check("forward_inserted_before_crash", r.status == WriteStatus::InsertedDurably, Status(r.status));
        return;
    }
    auto admin = Admin(Database());
    Check("committed_marker_survived_crash", Rows(*admin) == "1|3|1|3|1", Rows(*admin));
    Check("members_survived_in_order", Q(*admin, "SELECT GROUP_CONCAT(item_guid ORDER BY position) FROM "
        "pb59_custody_member") == "101,102,103");
    Check("boot_unresolved_after_restart", BootScan() == BootStatus::Unresolved);
    MySqlSession s(options.socket, Database(), Expected());
    Writer<MySqlSession> w(s, Scope());
    Check("restarted_writer_refused", !w.AllocateGeneration());
}

void CrashDuringRecovery()
{
    if (options.phase == "write")
    {
        Provision();
        RecoveryFixture f;
        Check("forward_root", f.Start());
        f.session.beforeStatement = [&](std::string_view sql, std::size_t) {
            if (sql == "COMMIT")
                Hold("before_recovery_commit");
        };
        auto r = f.writer.InsertRecovery(std::move(*f.writer.ReserveRecoveryAttempt(f.root)), f.Recovery(f.items));
        Check("recovery_unconfirmed_after_server_crash", r.status == WriteStatus::Unconfirmed, Status(r.status));
        return;
    }
    auto admin = Admin(Database());
    Check("root_kept_no_recovery_row", Rows(*admin) == "1|2|1|2|1", Rows(*admin));
    Check("boot_unresolved_after_restart", BootScan() == BootStatus::Unresolved);
}

std::map<std::string, void (*)()> const Cases{
    {"schema_applies", SchemaApplies},
    {"empty_store_boot", EmptyStoreBoot},
    {"forward_persists", ForwardPersists},
    {"duplicate_owner", DuplicateOwner},
    {"duplicate_item", DuplicateItem},
    {"recovery_exact", RecoveryExact},
    {"recovery_subset", RecoverySubset},
    {"recovery_new_item", RecoveryNewItem},
    {"recovery_new_only", RecoveryNewOnly},
    {"recovery_wrong_identity", RecoveryWrongIdentity},
    {"stale_writer_fenced", StaleWriterFenced},
    {"allocation_blocked", AllocationBlocked},
    {"lock_contention", LockContention},
    {"connection_killed", ConnectionKilled},
    {"lost_acknowledgement", LostAcknowledgement},
    {"capacity", Capacity},
    {"durability_attestation", DurabilityAttestation},
    {"crash_before_commit", CrashBeforeCommit},
    {"crash_after_commit", CrashAfterCommit},
    {"crash_during_recovery", CrashDuringRecovery},
};
}

int main(int argc, char** argv)
{
    for (int i = 1; i + 1 < argc; i += 2)
    {
        std::string const key = argv[i];
        std::string const value = argv[i + 1];
        if (key == "--socket")
            options.socket = value;
        else if (key == "--schema")
            options.schema = value;
        else if (key == "--version")
            options.version = value;
        else if (key == "--case")
            options.caseName = value;
        else if (key == "--phase")
            options.phase = value;
        else
            return 64;
    }
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, fn] : Cases)
            std::cout << name << "\n";
        return 0;
    }
    auto const found = Cases.find(options.caseName);
    if (options.socket.empty() || options.schema.empty() || options.version.empty() || found == Cases.end())
        return 64;
    if (mysql_library_init(0, nullptr, nullptr))
        return 2;
    found->second();
    mysql_library_end();
    return allOk ? 0 : 1;
}
