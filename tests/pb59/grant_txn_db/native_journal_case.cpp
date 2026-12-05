// TEST-ONLY: the exact native #202 selected-set journal writer and the exact #203 RecordMySqlRestartGrantMarker on a
// real disposable MySQL (CS01 #80 7438973679 and #68 7438858829).
//
// Two processes per case, as a restart would have them. "setup" writes the root and seal with the exact custody
// Writer as pb59_writer, then materializes the grants with the exact ProtectedGrantWriter and MySqlGrantTransaction.
// That transaction now writes the journal itself, in the same transaction as the item inserts. Setup then applies the
// case's faults and exits. "record" is a new process. It hands a dedicated connection, configured for the case, to
// the exact RecordMySqlRestartGrantMarker as pb59_restart_operator, whose privileges come only through the role
// pb59_restart_role. Then it reads the database back.
//
// No journal here is written by this harness except where a case says so: the post-commit tampering a database
// administrator could do, and the forgeries by the world and writer principals. #201's synthetic forged-journal
// characterization stays separate.
//
// HARNESS ONLY, not Core:
// - The DDL (native_journal_tables.test.sql) and the principals, role and grants (the runner).
// - The review source: an independent lease check against PROCESSLIST, the operator identity, and a fixture review
//   whose selection digest is computed here from the documented format 1 with the exact codec. It consumes a one-use
//   approval on its own root connection.
// - The connection set-up for each case (timeouts, role, sql_mode, reconnect, faults).
//
// usage: native_journal_case <socket> <proxy socket> <version> <case> <setup|record>
//        native_journal_case --list
#include "grant_txn_session.h"

#include "PB59MySqlRestartGrantMarker.h"

#include <chrono>
#include <thread>
#include <vector>

namespace Recovery = PB59::Recovery;

namespace
{
bool allOk = true;
std::string operatorPassword, worldPassword;
std::string const OperatorAccount = "pb59_restart_operator", OperatorId = "pb59_restart_operator@localhost";
std::string const RoleId = "`pb59_restart_role`@`%`";
constexpr unsigned Bound = 2;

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

struct BaseRow
{
    std::uint32_t guid;
    std::uint8_t slot;
    std::uint32_t entry;
};
std::vector<BaseRow> const Base{{101, 23, 19019}, {102, 24, 19020}, {103, 25, 19021}, {104, 26, 6948}};

Recovery::InventoryReadbackInstance BaseInstance(BaseRow const& row)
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

// Exactly the row DbSession::StageGrantSave stages for a plan position (grant_txn_session.h).
GrantStorageRow GrantRow(std::size_t position)
{
    GrantStorageRow row;
    row.owner = 500;
    row.bag = 0;
    row.slot = static_cast<std::uint8_t>(slotBase + position);
    row.item = Candidates[position];
    row.entry = 2589;
    row.flags = 1;
    row.durability = static_cast<std::uint16_t>(40 + position);
    row.randomProperty = -7;
    row.playedTime = 3;
    row.charges = "0 0 0 0 0 ";
    row.enchantments = GrantEnchants;
    return row;
}

Recovery::InventoryReadbackInstance GrantInstance(std::size_t position)
{
    auto const row = GrantRow(position);
    Recovery::InventoryReadbackInstance instance{};
    instance.guid = row.item;
    instance.entry = row.entry;
    instance.owner = row.owner;
    instance.count = 1;
    instance.charges = row.charges;
    instance.flags = row.flags;
    instance.enchantments = row.enchantments;
    instance.randomProperty = row.randomProperty;
    instance.durability = row.durability;
    instance.playedTime = row.playedTime;
    instance.text = row.text;
    return instance;
}

Recovery::InventoryReadbackLink GrantLink(std::size_t position)
{
    return {500, 0, static_cast<std::uint8_t>(slotBase + position), Candidates[position]};
}

// The format-1 digest, computed independently of the writer from the rows the review expects.
GrantJournalDigest JournalDigest(std::vector<std::size_t> const& positions, Attempt root = Root,
    RestoreEpoch epoch = Scope().epoch)
{
    std::vector<LockedGrantJournal::Member> members;
    for (auto p : positions)
        members.push_back({Candidates[p], GrantJournalCodec::Encode(GrantRow(p)).value()});
    StoreScope scope = Scope();
    scope.epoch = epoch;
    return GrantJournalCodec::Digest(scope, root, Allocator(), members).value();
}

template<class Bytes>
std::string Hex(Bytes const& bytes)
{
    static char const* digits = "0123456789ABCDEF";
    std::string out = "0x";
    for (auto b : bytes)
    {
        out += digits[static_cast<std::uint8_t>(b) >> 4];
        out += digits[static_cast<std::uint8_t>(b) & 15];
    }
    return out;
}

ClearanceDigest Fill(std::uint8_t byte)
{
    ClearanceDigest digest{};
    digest.fill(byte);
    return digest;
}

ClearanceDigest const ApprovalA = Fill(0xA1), ApprovalB = Fill(0xB2), ApprovalC = Fill(0xC3);

RestoreEpoch OtherEpoch()
{
    auto epoch = Scope().epoch;
    epoch[15] ^= 1;
    return epoch;
}

// ---- scenarios -------------------------------------------------------------------------------------------------

using S = RestartGrantMarkerStatus;
using G = GrantMaterializationStatus;

// Faults of the native grant transaction.
enum class Grant { Exact, AckLostApplied, AckLostNotApplied, PlanFirstOnly, KillBeforeJournal, JournalPreseeded,
    MemberInsertFails, ItemRowTrigger, PayloadTrigger, NoJournalInsert, JournalMetadataLock, JournalRowLock,
    HandedInTransaction };
// What happens to the committed state before the restart.
enum class After { None, FlipPayloadByte, SwapPositions, TruncatePayload, DeleteMember, ChangeEpoch,
    ChangeAllocator, DigestOtherRoot, DigestOtherEpoch, WorldForgesSecond, WriterForgesSecond };
// How the dedicated operator connection is set up.
enum class Session { Exact, LockWaitMismatch, RoleNone, NonStrict, ReconnectOn, WorldPrincipal, CharactersDefault,
    LeaseIdMismatch, PoolReset, InTransaction, AutocommitOff, SameSchemas };
// What happens while Record runs.
enum class During { None, LeaseRevoked, ConnectionKilled, MetadataLockOnJournal, RowLockOnJournal,
    RowLockOnStoreUnattested, RowLockOnStoreBounded };

struct Scenario
{
    Grant grant = Grant::Exact;
    G grantStatus = G::Committed;
    char const* durable = "2";          // grant item_instance rows after setup
    char const* journal = "1|2";        // write_set rows | write_member rows after setup
    After after = After::None;
    std::vector<std::size_t> reviewed = {0, 1};   // the positions the review approves as selected
    Session session = Session::Exact;
    During during = During::None;
    bool reattempt = false;             // a fresh session with approval B afterwards
    bool revokeMarkerInsert = false;
    bool approvalConsumed = false;
    S expect = S::Unconfirmed;
    S expectSecond = S::Unconfirmed;
    int markers = 0;
    bool approvalUnused = false;        // the attempt must fail before the review consumes approval A
    bool verifiedAbsent = false;        // the exact #197 verified-absent route must still clear afterwards
    double minSeconds = 0, maxSeconds = 10;
    char const* setupMode = "none";
    char const* recordMode = "none";
};

std::map<std::string, Scenario> const Cases{
    // The native journal, end to end.
    {"native_commit_records", {.expect = S::RecordedDurably, .markers = 1}},
    {"native_subset_plan_records", {.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1",
        .reviewed = {0}, .expect = S::RecordedDurably, .markers = 1}},
    {"grant_ack_lost_applied_records", {.grant = Grant::AckLostApplied, .grantStatus = G::Unconfirmed,
        .expect = S::RecordedDurably, .markers = 1, .setupMode = "applied"}},
    {"grant_ack_lost_not_applied", {.grant = Grant::AckLostNotApplied, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true, .setupMode = "not_applied"}},
    // Interrupted or failed journal and item writes: neither an item-only nor a journal-only commit.
    {"killed_after_items_before_journal", {.grant = Grant::KillBeforeJournal, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_header_insert_collides", {.grant = Grant::JournalPreseeded, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "1|0", .verifiedAbsent = true}},
    {"journal_member_insert_fails", {.grant = Grant::MemberInsertFails, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"item_row_altered_before_reread", {.grant = Grant::ItemRowTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // FINDING: the writer rereads the item rows against its in-memory journal, not the stored journal rows.
    {"journal_payload_altered_on_insert", {.grant = Grant::PayloadTrigger}},
    {"writer_without_journal_insert", {.grant = Grant::NoJournalInsert, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // LOCK TABLES on the journal table also locks its foreign-key parent, so the bounded wait ends at the seal read,
    // before anything is written: Refused.
    {"grant_metadata_lock_on_journal_bounded", {.grant = Grant::JournalMetadataLock, .grantStatus = G::Refused,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // An uncommitted header for the same root: the journal INSERT itself waits, after both item inserts.
    {"grant_row_lock_on_journal_insert_bounded", {.grant = Grant::JournalRowLock, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // The grant lease is handed over inside a transaction holding unrelated pending work: START TRANSACTION would
    // commit that work implicitly, so Begin must refuse and the close must roll it back.
    {"grant_lease_handed_over_in_transaction", {.grant = Grant::HandedInTransaction, .grantStatus = G::Refused,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // Malformed, reordered or replayed journals after commit (as a database administrator could leave them).
    {"payload_byte_flipped", {.after = After::FlipPayloadByte}},
    {"members_reordered", {.after = After::SwapPositions}},
    {"payload_truncated", {.after = After::TruncatePayload}},
    {"member_deleted", {.after = After::DeleteMember}},
    {"header_epoch_changed", {.after = After::ChangeEpoch}},
    {"header_allocator_changed", {.after = After::ChangeAllocator}},
    {"digest_replayed_from_other_root", {.after = After::DigestOtherRoot}},
    {"digest_replayed_from_other_epoch", {.after = After::DigestOtherEpoch}},
    // Forged subsets after a not-applied grant and an unrelated writer that recreated 778 with the exact values.
    {"world_cannot_forge_journal", {.grant = Grant::AckLostNotApplied, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .after = After::WorldForgesSecond, .reviewed = {1},
        .setupMode = "not_applied"}},
    // CHARACTERIZATION: the writer principal's INSERT is not tied to the grant transaction by the database.
    {"writer_principal_forges_journal", {.grant = Grant::AckLostNotApplied, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .after = After::WriterForgesSecond, .reviewed = {1},
        .expect = S::RecordedDurably, .markers = 1, .setupMode = "not_applied"}},
    // The dedicated lease: identity, role, session attestation.
    {"session_lock_wait_mismatch", {.session = Session::LockWaitMismatch, .approvalUnused = true}},
    {"session_role_not_active", {.session = Session::RoleNone, .approvalUnused = true}},
    {"session_not_strict", {.session = Session::NonStrict, .approvalUnused = true}},
    {"session_reconnect_enabled", {.session = Session::ReconnectOn, .approvalUnused = true}},
    {"session_wrong_principal", {.session = Session::WorldPrincipal, .approvalUnused = true}},
    {"session_wrong_default_schema", {.session = Session::CharactersDefault, .approvalUnused = true}},
    {"session_lease_id_mismatch", {.session = Session::LeaseIdMismatch, .approvalUnused = true}},
    {"session_pool_reset_before_handoff", {.session = Session::PoolReset, .approvalUnused = true}},
    {"session_handed_over_in_transaction", {.session = Session::InTransaction, .approvalUnused = true}},
    {"session_autocommit_off", {.session = Session::AutocommitOff, .approvalUnused = true}},
    {"settings_same_schemas", {.session = Session::SameSchemas, .approvalUnused = true}},
    {"lease_revoked_mid_record", {.during = During::LeaseRevoked}},
    {"lease_killed_mid_record", {.during = During::ConnectionKilled}},
    // Row and metadata lock waits.
    {"metadata_lock_on_journal_bounded", {.during = During::MetadataLockOnJournal, .minSeconds = 1.5,
        .maxSeconds = 4}},
    {"row_lock_on_journal_nowait", {.during = During::RowLockOnJournal, .maxSeconds = 1}},
    {"row_lock_on_store_bounded", {.during = During::RowLockOnStoreBounded, .approvalUnused = true,
        .minSeconds = 1.5, .maxSeconds = 4}},
    // CHARACTERIZATION: innodb_lock_wait_timeout isn't attested; a 4 s session value waits past the 2 s bound.
    {"row_lock_on_store_not_attested", {.during = During::RowLockOnStoreUnattested, .approvalUnused = true,
        .minSeconds = 3.5, .maxSeconds = 6}},
    // Lost marker acknowledgements, reconciled by a fresh session with a fresh approval.
    {"marker_ack_lost_applied", {.reattempt = true, .expect = S::Unconfirmed, .expectSecond = S::Unconfirmed,
        .markers = 1, .recordMode = "applied"}},
    {"marker_ack_lost_not_applied", {.reattempt = true, .expect = S::Unconfirmed,
        .expectSecond = S::RecordedDurably, .markers = 1, .recordMode = "not_applied"}},
    {"reattempt_after_success", {.reattempt = true, .expect = S::RecordedDurably, .expectSecond = S::Unconfirmed,
        .markers = 1}},
    // Authority.
    {"role_without_marker_insert", {.revokeMarkerInsert = true}},
    {"approval_already_consumed", {.approvalConsumed = true}},
};

char const* Name(S status)
{
    return status == S::RecordedDurably ? "RecordedDurably" : status == S::Unconfirmed ? "Unconfirmed" : "Refused";
}

char const* Name(ClearanceStatus status)
{
    return status == ClearanceStatus::ClearedDurably ? "ClearedDurably"
        : status == ClearanceStatus::Unconfirmed ? "Unconfirmed" : "Refused";
}

std::string Scalar(std::string const& sql)
{
    MySqlSession session(socketPath, Custody, Expected());
    auto value = session.Scalar(sql);
    return value ? *value : "<error>";
}

std::string const C = "acore_pb59_custody.", K = "acore_characters.";

// ---- setup -----------------------------------------------------------------------------------------------------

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
    bool approvals = true;
    for (auto const& digest : {ApprovalA, ApprovalB, ApprovalC})
        approvals = approvals && Admin().Raw("INSERT INTO " + C + "pb59_test_restart_approval VALUES (" +
            Hex(digest) + ", 0)");
    return approvals && Admin().Raw("INSERT INTO " + C + "pb59_custody_store (installation_id, realm_id, "
            "format_version, restore_epoch, last_generation) VALUES "
            "(7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)") &&
        Admin().Raw("INSERT INTO " + K + "character_inventory (guid, bag, slot, item) VALUES " + links) &&
        Admin().Raw("INSERT INTO " + K + "item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, "
            "count, duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " +
            instances);
}

std::string GrantItemValues(std::size_t position)
{
    auto const row = GrantRow(position);
    return "(" + std::to_string(row.item) + ", 2589, 500, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + GrantEnchants + "', -7, " +
        std::to_string(row.durability) + ", 3, '')";
}

// As root, before the grant runs.
bool PrepareGrantFault(Grant fault)
{
    switch (fault)
    {
        case Grant::JournalPreseeded:
            return Admin().Raw("INSERT INTO " + C + "pb59_custody_grant_write_set VALUES (7, 1, 1, 1, "
                "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(Fill(0x11)) + ", 1, 1)");
        case Grant::MemberInsertFails:
            return Admin().Raw("CREATE TRIGGER " + C + "pb59_test_member_fail BEFORE INSERT ON " + C +
                "pb59_custody_grant_write_member FOR EACH ROW BEGIN IF NEW.`position` = 1 THEN "
                "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'test member failure'; END IF; END");
        case Grant::ItemRowTrigger:
            return Admin().Raw("CREATE TRIGGER " + K + "pb59_test_item_alter BEFORE INSERT ON " + K +
                "item_instance FOR EACH ROW BEGIN IF NEW.guid = 778 THEN SET NEW.durability = 1; END IF; END");
        case Grant::PayloadTrigger:
            return Admin().Raw("CREATE TRIGGER " + C + "pb59_test_payload_alter BEFORE INSERT ON " + C +
                "pb59_custody_grant_write_member FOR EACH ROW BEGIN IF NEW.`position` = 0 THEN "
                "SET NEW.payload = CONCAT(CHAR(ASCII(NEW.payload) ^ 1 USING binary), SUBSTRING(NEW.payload, 2)); "
                "END IF; END");
        case Grant::NoJournalInsert:
            return Admin().Raw("REVOKE INSERT ON " + C + "pb59_custody_grant_write_set FROM 'pb59_writer'@'localhost'");
        default:
            return true;
    }
}

std::string JournalCounts()
{
    return Scalar("SELECT CONCAT((SELECT COUNT(*) FROM pb59_custody_grant_write_set), '|', "
        "(SELECT COUNT(*) FROM pb59_custody_grant_write_member))");
}

bool Forge(After after)
{
    // The unrelated writer recreates 778 with the exact values the grant would have written.
    MySqlSession world(socketPath, Characters, Expected(), "acore_world", worldPassword);
    bool ok = world.Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, "
            "duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " +
            GrantItemValues(1)) &&
        world.Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES (500, 0, " +
            std::to_string(slotBase + 1) + ", 778)");
    Check("unrelated_writer_recreated_778", ok, ok ? std::string() : std::to_string(world.Errors().empty() ? 0u :
        world.Errors().back()));
    auto const payload = GrantJournalCodec::Encode(GrantRow(1)).value();
    std::string const set = "INSERT INTO " + C + "pb59_custody_grant_write_set VALUES (7, 1, 1, 1, "
        "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(JournalDigest({1})) + ", 1, 1)";
    std::string const member = "INSERT INTO " + C + "pb59_custody_grant_write_member VALUES (7, 1, 1, 1, 0, 778, " +
        Hex(payload) + ")";
    if (after == After::WorldForgesSecond)
    {
        unsigned const error = Try(world, set);
        Check("world_journal_insert_denied_1142", error == 1142, std::to_string(error));
        return ok;
    }
    MySqlSession writer(socketPath, Custody, Expected(), account, password);
    unsigned const a = Try(writer, set), b = Try(writer, member);
    Check("writer_principal_inserted_forged_journal", a == 0 && b == 0, std::to_string(a) + "/" + std::to_string(b));
    return ok;
}

bool ApplyAfter(After after)
{
    std::string const member = C + "pb59_custody_grant_write_member", set = C + "pb59_custody_grant_write_set";
    switch (after)
    {
        case After::None: return true;
        case After::FlipPayloadByte:
            return Admin().Raw("UPDATE " + member + " SET payload = CONCAT(CHAR(ASCII(payload) ^ 1 USING binary), "
                "SUBSTRING(payload, 2)) WHERE `position` = 0");
        case After::SwapPositions:
            return Admin().Raw("UPDATE " + member + " SET `position` = `position` + 10") &&
                Admin().Raw("UPDATE " + member + " SET `position` = 11 - `position`");
        case After::TruncatePayload:
            return Admin().Raw("UPDATE " + member + " SET payload = SUBSTRING(payload, 1, LENGTH(payload) - 1) "
                "WHERE `position` = 1");
        case After::DeleteMember:
            return Admin().Raw("DELETE FROM " + member + " WHERE `position` = 1");
        case After::ChangeEpoch:
            return Admin().Raw("UPDATE " + set + " SET restore_epoch = " + Hex(OtherEpoch()));
        case After::ChangeAllocator:
        {
            AllocatorIncarnation other{};
            other.fill(0x5B);
            return Admin().Raw("UPDATE " + set + " SET allocator_incarnation = " + Hex(other));
        }
        case After::DigestOtherRoot:
            return Admin().Raw("UPDATE " + set + " SET selection_digest = " + Hex(JournalDigest({0, 1}, {1, 2})));
        case After::DigestOtherEpoch:
            return Admin().Raw("UPDATE " + set + " SET selection_digest = " +
                Hex(JournalDigest({0, 1}, Root, OtherEpoch())));
        case After::WorldForgesSecond:
        case After::WriterForgesSecond:
            return Forge(after);
    }
    return false;
}

void Setup(Scenario const& s)
{
    Check("provisioned", Provision());
    // The receipt is move-only and not reassignable, so the sealing session stays open (idle) through the grant.
    GrantSession session(socketPath, Custody, Expected(), account, password);
    Writer<GrantSession> writer(session, Scope());
    bool ok = writer.AllocateGeneration() == Root.generation;
    auto forward = writer.ReserveForwardAttempt();
    ok = ok && forward && writer.InsertForward(std::move(*forward), Original()).status == WriteStatus::InsertedDurably;
    auto sealed = ok ? writer.SealGrants(GrantCaptureRequest{Scope(), Root, Original(), Allocator(), Candidates})
                     : GrantSealResult{};
    ok = ok && sealed.status == WriteStatus::InsertedDurably && sealed.receipt;
    Check("root_and_seal_by_exact_writer", ok);
    if (!ok)
        return;
    Check("grant_fault_prepared", PrepareGrantFault(s.grant));

    if (s.grant == Grant::HandedInTransaction)
        grantSessionSetup = {"START TRANSACTION", "INSERT INTO " + K + "item_instance (guid, itemEntry, owner_guid, "
            "enchantments) VALUES (779, 1, 900, '')"};
    std::unique_ptr<MySqlSession> holder;
    bool const locked = s.grant == Grant::JournalMetadataLock || s.grant == Grant::JournalRowLock;
    if (locked)
    {
        grantSessionSetup = {"SET SESSION lock_wait_timeout = " + std::to_string(Bound),
            "SET SESSION innodb_lock_wait_timeout = " + std::to_string(Bound)};
        holder = std::make_unique<MySqlSession>(socketPath, Custody, Expected());
        if (s.grant == Grant::JournalMetadataLock)
            Check("holder_locks_journal_table", holder->Raw("LOCK TABLES pb59_custody_grant_write_set WRITE"));
        else
            // foreign_key_checks = 0 in the holder only: otherwise its insert also share-locks the parent seal row,
            // and the writer would wait at its seal read instead of at the journal INSERT.
            Check("holder_inserts_uncommitted_header", holder->Raw("SET SESSION foreign_key_checks = 0") &&
                holder->Raw("START TRANSACTION") &&
                holder->Raw("INSERT INTO pb59_custody_grant_write_set VALUES (7, 1, 1, 1, "
                    "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(Fill(0x11)) + ", 1, 1)"));
    }
    {
        bool const viaProxy = std::string(s.setupMode) != "none";
        std::string const saved = grantSocket;
        if (!viaProxy)
            grantSocket = socketPath;
        Faults faults;
        if (s.grant == Grant::KillBeforeJournal)
            faults.beforeJournal = [] {
                Check("grant_lease_killed_before_journal", Admin().Raw("KILL CONNECTION " +
                    std::to_string(grantThread)));
            };
        DbSession grant(std::move(faults));
        if (s.grant == Grant::PlanFirstOnly)
            grant.plan = {Candidates[0]};
        ProtectedGrantWriter<DbSession> grants(grant);
        auto const start = std::chrono::steady_clock::now();
        auto const status = grants.Run({Scope(), Root, Allocator(), Original()}, std::move(*sealed.receipt));
        double const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        grantSocket = saved;
        Check("grant_status", status == s.grantStatus, Name(status));
        if (holder)
        {
            Check("grant_wait_bounded", took >= 1.5 && took <= 3.5, std::to_string(took));
            Check("holder_released", holder->Raw(s.grant == Grant::JournalMetadataLock ? "UNLOCK TABLES"
                                                                                         : "ROLLBACK"));
            holder.reset();
        }
    }
    std::string const durable = Scalar("SELECT COUNT(*) FROM " + K + "item_instance WHERE guid IN (777, 778)");
    Check("grant_rows_durable", durable == s.durable, durable);
    std::string const links = Scalar("SELECT COUNT(*) FROM " + K + "character_inventory WHERE item IN (777, 778)");
    Check("grant_links_match_rows", links == durable, links);
    if (s.grant == Grant::HandedInTransaction)
    {
        std::string const pending = Scalar("SELECT COUNT(*) FROM " + K + "item_instance WHERE guid = 779");
        Check("pending_work_not_committed", pending == "0", pending);
    }
    std::string const journal = JournalCounts();
    Check("journal_rows", journal == s.journal, journal);
    if (s.grantStatus == G::Committed || s.grant == Grant::AckLostApplied)
    {
        // The stored journal decodes to exactly the staged rows, and its digest is the independently computed one.
        std::vector<std::size_t> positions = s.grant == Grant::PlanFirstOnly ? std::vector<std::size_t>{0}
                                                                              : std::vector<std::size_t>{0, 1};
        std::string expected;
        for (auto p : positions)
            expected += std::string(expected.empty() ? "" : ",") + std::to_string(Candidates[p]) + ":" +
                Hex(GrantJournalCodec::Encode(GrantRow(p)).value()).substr(2);
        std::string const stored = Scalar("SELECT GROUP_CONCAT(CONCAT(item_guid, ':', HEX(payload)) ORDER BY "
            "`position`) FROM pb59_custody_grant_write_member");
        bool const altered = s.grant == Grant::PayloadTrigger;
        Check(altered ? "stored_payload_differs_from_staged" : "stored_payload_is_codec_encoding",
            (stored == expected) != altered, stored.substr(0, 80));
        std::string const digest = Scalar("SELECT HEX(selection_digest) FROM pb59_custody_grant_write_set");
        Check("stored_digest_matches_independent_format1", digest == Hex(JournalDigest(positions)).substr(2), digest);
    }
    Check("after_commit", ApplyAfter(s.after));
    if (s.approvalConsumed)
        Check("approval_a_consumed", Admin().Raw("UPDATE " + C + "pb59_test_restart_approval SET consumed = 1 "
            "WHERE approval_digest = " + Hex(ApprovalA)));
    if (s.revokeMarkerInsert)
        Check("role_marker_insert_revoked", Admin().Raw("REVOKE INSERT ON " + C + "pb59_custody_restart_marker "
            "FROM pb59_restart_role"));
    for (auto const& trigger : {C + "pb59_test_member_fail", K + "pb59_test_item_alter",
             C + "pb59_test_payload_alter"})
        Check("fixture_trigger_dropped", Admin().Raw("DROP TRIGGER IF EXISTS " + trigger));
}

// ---- record ----------------------------------------------------------------------------------------------------

AllocatorIncarnation LeaseAllocator()
{
    AllocatorIncarnation lease{};
    lease.fill(0x6E);    // the live operator lease has its own identity, distinct from the seal allocator
    return lease;
}

// HARNESS review source.
struct Source
{
    Scenario const& s;
    ClearanceTransaction lease;
    std::size_t calls = 0;
    bool killed = false, reviewServed = false;

    bool LeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        ++calls;
        if (transaction != lease || scope != Scope())
            return false;
        if (s.during == During::LeaseRevoked && calls > 6)
            return false;
        if (s.during == During::ConnectionKilled && calls == 6 && !killed)
            killed = Admin().Raw("KILL CONNECTION " + std::to_string(lease.connection));
        // A killed lease, and the session faults, deliberately get past the source: the transport must refuse alone.
        if (killed || s.session != Session::Exact)
            return true;
        auto const live = Admin().Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " +
            std::to_string(transaction.connection) + " AND USER = '" + OperatorAccount + "'");
        return live && *live == "1";
    }

    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != lease)
            return std::nullopt;
        return std::string_view(OperatorId);
    }

    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& transaction,
        RestartGrantMarkerRequest const& request)
    {
        if (transaction != lease)
            return std::nullopt;
        {
            MySqlSession source(socketPath, Custody, Expected());
            if (!source.Raw("UPDATE pb59_test_restart_approval SET consumed = 1 WHERE approval_digest = " +
                    Hex(request.approval) + " AND consumed = 0") || mysql_affected_rows(source.Handle()) != 1)
                return std::nullopt;
        }
        reviewServed = true;
        ReviewedRestartGrant review;
        review.binding = InventoryReviewBinding{request.scope, request.root, ReviewedItemWrite::Capture(Original()),
            std::nullopt, OperatorId, Resolution::VerifiedRecovered, request.approval};
        review.sealAllocator = Allocator();
        review.sealedCandidates = {Candidates.begin(), Candidates.end()};
        review.selectionDigest = JournalDigest(s.reviewed);
        // A replayed journal comes with a review that agrees with it; only the transport's recomputation is left.
        if (s.after == After::DigestOtherRoot)
            review.selectionDigest = JournalDigest({0, 1}, {1, 2});
        if (s.after == After::DigestOtherEpoch)
            review.selectionDigest = JournalDigest({0, 1}, Root, OtherEpoch());
        for (auto const& row : Base)
        {
            review.expectedInventory.links.push_back({500, 0, row.slot, row.guid});
            review.expectedInventory.instances.push_back(BaseInstance(row));
        }
        for (auto p : s.reviewed)
        {
            review.expectedInventory.links.push_back(GrantLink(p));
            review.expectedInventory.instances.push_back(GrantInstance(p));
        }
        return review;
    }
};

static_assert(MySqlRestartGrantSource<Source>);

MySqlCustodyConnection::Connection OperatorConnection(Scenario const& s, std::string const& socket,
    unsigned long& thread)
{
    MYSQL* mysql = mysql_init(nullptr);
    if (!mysql)
        return MySqlCustodyConnection::Connection(nullptr);
    unsigned int const timeout = 10, protocol = MYSQL_PROTOCOL_SOCKET, ssl = SSL_MODE_DISABLED;
    mysql_options(mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_READ_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
    mysql_options(mysql, MYSQL_OPT_PROTOCOL, &protocol);
    mysql_options(mysql, MYSQL_OPT_SSL_MODE, &ssl);
    bool const world = s.session == Session::WorldPrincipal;
    std::string const user = world ? "acore_world" : OperatorAccount;
    std::string const secret = world ? worldPassword : operatorPassword;
    // The world principal has no custody privileges at all, so it can only connect to the Characters schema.
    std::string const schema = s.session == Session::CharactersDefault || world ? Characters : Custody;
    if (!mysql_real_connect(mysql, nullptr, user.c_str(), secret.c_str(), schema.c_str(), 0, socket.c_str(), 0))
    {
        Check("operator_connection", false, std::to_string(mysql_errno(mysql)));
        mysql_close(mysql);
        return MySqlCustodyConnection::Connection(nullptr);
    }
    thread = mysql_thread_id(mysql);
    bool const reconnect = s.session == Session::ReconnectOn;
    mysql_options(mysql, MYSQL_OPT_RECONNECT, &reconnect);
    unsigned const lockWait = s.session == Session::LockWaitMismatch ? Bound + 1 : Bound;
    unsigned const rowWait = s.during == During::RowLockOnStoreUnattested ? 4 : Bound;
    std::vector<std::string> setup{"SET SESSION lock_wait_timeout = " + std::to_string(lockWait),
        "SET SESSION innodb_lock_wait_timeout = " + std::to_string(rowWait)};
    if (s.session == Session::RoleNone)
        setup.push_back("SET ROLE NONE");
    if (s.session == Session::NonStrict)
        setup.push_back("SET SESSION sql_mode = ''");
    if (s.session == Session::AutocommitOff)
        setup.push_back("SET autocommit = 0");
    if (s.session == Session::InTransaction)
        setup.push_back("START TRANSACTION");
    for (auto const& statement : setup)
        if (mysql_query(mysql, statement.c_str()))
            Check("operator_session_setup", false, statement + " " + std::to_string(mysql_errno(mysql)));
    if (s.session == Session::PoolReset)
        Check("pool_reset", mysql_reset_connection(mysql) == 0);
    return MySqlCustodyConnection::Connection(mysql);
}

struct Attempted
{
    S status;
    double seconds;
    bool reviewServed;
};

Attempted RecordOnce(Scenario const& s, std::string const& socket, ClearanceDigest approval)
{
    unsigned long thread = 0;
    auto connection = OperatorConnection(s, socket, thread);
    MySqlRestartGrantMarkerSettings settings{Scope(), ClearanceTransaction{LeaseAllocator(),
        s.session == Session::LeaseIdMismatch ? thread + 1000 : thread, 1}, Custody,
        s.session == Session::SameSchemas ? Custody : Characters, OperatorId, RoleId, Bound};
    Source source{s, settings.lease};

    std::unique_ptr<MySqlSession> holder;
    if (s.during == During::MetadataLockOnJournal)
    {
        holder = std::make_unique<MySqlSession>(socketPath, Custody, Expected());
        Check("holder_locks_journal_table", holder->Raw("LOCK TABLES pb59_custody_grant_write_set WRITE"));
    }
    if (s.during == During::RowLockOnJournal || s.during == During::RowLockOnStoreBounded ||
        s.during == During::RowLockOnStoreUnattested)
    {
        holder = std::make_unique<MySqlSession>(socketPath, Custody, Expected());
        std::string const table = s.during == During::RowLockOnJournal ? "pb59_custody_grant_write_set"
                                                                        : "pb59_custody_store";
        Check("holder_locks_row", holder->Raw("START TRANSACTION") &&
            holder->Raw("SELECT COUNT(*) FROM " + table + " FOR UPDATE"));
    }
    auto const start = std::chrono::steady_clock::now();
    auto const status = RecordMySqlRestartGrantMarker(std::move(connection), std::move(settings), source,
        RestartGrantMarkerRequest{Scope(), Root, approval});
    double const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (holder)
        Check("holder_released", holder->Raw(s.during == During::MetadataLockOnJournal ? "UNLOCK TABLES"
                                                                                       : "ROLLBACK"));
    // The entry point closes the lease on every outcome (the server ends the thread asynchronously).
    std::string left;
    for (int i = 0; i < 40 && left != "0"; ++i)
    {
        if (i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        left = Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " + std::to_string(thread));
    }
    Check("lease_closed_after_record", left == "0", left);
    return {status, took, source.reviewServed};
}

// The exact #197 clearance as the operator would run it next, on a root principal (HARNESS transport).
class ClearTransport final : public PB59::CustodyDb::MySqlClearanceSession
{
public:
    using MySqlClearanceSession::MySqlClearanceSession;
    WholeInventoryReview review;

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        if (!BeginOperatorReconciliation(scope))
            return std::nullopt;
        _transaction = ClearanceTransaction{Allocator(), Thread(), 1};
        return _transaction;
    }
    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        return Handle() && mysql_thread_id(Handle()) == Thread() ? _transaction : std::nullopt;
    }
    std::optional<WholeInventoryReview> ReadAuthenticatedReview(ClearanceTransaction const& transaction,
        InventoryReviewBinding const& binding)
    {
        if (transaction != _transaction)
            return std::nullopt;
        auto copy = review;
        copy.binding = binding;
        return copy;
    }
    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        struct Lender
        {
            ClearTransport& transport;
            MYSQL* BorrowLockedPrimary(ClearanceTransaction const& current) noexcept
            {
                return transport.CurrentTransaction() == current ? transport.Handle() : nullptr;
            }
        } lender{*this};
        return ReadLockedMySqlInventory(lender, transaction, owner, keys, Characters);
    }
    std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        return transaction == _transaction ? MySqlClearanceSession::ReadInteger(sql, parameters) : std::nullopt;
    }
    std::optional<std::uint64_t> Execute(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        return transaction == _transaction ? MySqlClearanceSession::Execute(sql, parameters) : std::nullopt;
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
};

ClearanceStatus ExistingClearance(Resolution resolution, GrantDisposition disposition, bool grantRows)
{
    ClearTransport transport(socketPath, Custody, Expected());
    transport.review.allocator = Allocator();
    for (auto const& row : Base)
    {
        transport.review.expected.links.push_back({500, 0, row.slot, row.guid});
        transport.review.expected.instances.push_back(BaseInstance(row));
    }
    for (std::size_t p = 0; p < Candidates.size(); ++p)
    {
        transport.review.grants.push_back({Candidates[p], disposition});
        if (grantRows)
        {
            transport.review.expected.links.push_back(GrantLink(p));
            transport.review.expected.instances.push_back(GrantInstance(p));
        }
    }
    ClearanceRequest request{Scope(), Root, Original(), std::nullopt, "operator-1", resolution, Fill(0xEE)};
    WholeInventoryClearance<ClearTransport> clearance(transport, Scope());
    return clearance.Clear(request);
}

std::string InventoryFingerprint()
{
    return Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM " + K + "character_inventory), (SELECT COUNT(*) FROM " +
        K + "item_instance), (SELECT COALESCE(SUM(durability), 0) FROM " + K + "item_instance), (SELECT "
        "COALESCE(SUM(guid * slot), 0) FROM " + K + "character_inventory))");
}

void PrivilegeChecks()
{
    auto denied = [](MySqlSession& session, std::string const& who, char const* name, std::string const& sql) {
        unsigned const error = Try(session, sql);
        Check(who + "_denied_" + name, error == 1142, std::to_string(error));
    };
    std::string const set = C + "pb59_custody_grant_write_set", member = C + "pb59_custody_grant_write_member";
    MySqlSession op(socketPath, Custody, Expected(), OperatorAccount, operatorPassword);
    Check("operator_connects", op.Open());
    auto const role = op.Scalar("SELECT CURRENT_ROLE()");
    Check("operator_default_role_active", role && *role == RoleId, role.value_or("<error>"));
    denied(op, "operator", "journal_insert", "INSERT INTO " + set + " (installation_id) VALUES (7)");
    denied(op, "operator", "journal_update", "UPDATE " + set + " SET selected_count = 1");
    denied(op, "operator", "journal_delete", "DELETE FROM " + set);
    denied(op, "operator", "member_insert", "INSERT INTO " + member + " (installation_id) VALUES (7)");
    denied(op, "operator", "member_update", "UPDATE " + member + " SET payload = 0x00");
    denied(op, "operator", "member_delete", "DELETE FROM " + member);
    denied(op, "operator", "marker_update", "UPDATE " + C + "pb59_custody_restart_marker SET operator_id = 'x'");
    denied(op, "operator", "marker_delete", "DELETE FROM " + C + "pb59_custody_restart_marker");
    denied(op, "operator", "clear_root", "UPDATE " + C + "pb59_custody_attempt SET cleared_at = NOW(6)");
    denied(op, "operator", "release_keys", "DELETE FROM " + C + "pb59_custody_active_item");
    denied(op, "operator", "write_inventory", "UPDATE " + K + "item_instance SET durability = 0");
    denied(op, "operator", "consume_approval", "UPDATE " + C + "pb59_test_restart_approval SET consumed = 1");
    MySqlSession writer(socketPath, Custody, Expected(), account, password);
    Check("writer_connects", writer.Open());
    denied(writer, "writer", "journal_update", "UPDATE " + set + " SET selected_count = 1");
    denied(writer, "writer", "journal_delete", "DELETE FROM " + set);
    denied(writer, "writer", "member_update", "UPDATE " + member + " SET payload = 0x00");
    denied(writer, "writer", "member_delete", "DELETE FROM " + member);
    denied(writer, "writer", "marker_insert", "INSERT INTO " + C + "pb59_custody_restart_marker (installation_id) "
        "VALUES (7)");
    MySqlSession world(socketPath, Characters, Expected(), "acore_world", worldPassword);
    Check("world_connects", world.Open());
    denied(world, "world", "journal_read", "SELECT COUNT(*) FROM " + set);
    denied(world, "world", "member_insert", "INSERT INTO " + member + " (installation_id) VALUES (7)");
    denied(world, "world", "marker_insert", "INSERT INTO " + C + "pb59_custody_restart_marker (installation_id) "
        "VALUES (7)");
}

void Verify(Scenario const& s, std::string const& inventoryBefore)
{
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker WHERE generation = 1 AND "
        "ordinal = 1");
    Check("markers_for_root", markers == std::to_string(s.markers), markers);
    if (s.markers)
    {
        std::string const row = Scalar("SELECT CONCAT_WS('|', HEX(m.restore_epoch), HEX(m.seal_allocator), "
            "m.selection_digest = sw.selection_digest, m.operator_id) FROM pb59_custody_restart_marker m "
            "JOIN pb59_custody_grant_write_set sw USING (installation_id, realm_id, generation, ordinal) "
            "WHERE m.generation = 1 AND m.ordinal = 1");
        Check("marker_row_binds_epoch_seal_selection_operator",
            row == "0102030405060708090A0B0C0D0E0F10|5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A|1|" + OperatorId, row);
    }
    // A marker is evidence only: the root, its owner and its original keys stay held, and nothing in inventory moves.
    std::string const held = Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner WHERE "
        "owner_guid = 500), (SELECT COUNT(*) FROM pb59_custody_active_item), (SELECT cleared_at IS NULL FROM "
        "pb59_custody_attempt WHERE generation = 1 AND ordinal = 1))");
    Check("root_owner_and_keys_still_held", held == "1|3|1", held);
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == inventoryBefore, inventoryBefore + " -> " + after);
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_still_unresolved", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    if (s.markers && s.reviewed.size() == 2 && s.after == After::None)
    {
        auto const status = ExistingClearance(Resolution::VerifiedRecovered, GrantDisposition::InInventory, true);
        Check("marker_grants_no_release_authority", status != ClearanceStatus::ClearedDurably, Name(status));
    }
    if (s.verifiedAbsent)
    {
        auto const status = ExistingClearance(Resolution::VerifiedUnchanged, GrantDisposition::Absent, false);
        Check("verified_absent_route_still_clears", status == ClearanceStatus::ClearedDurably, Name(status));
    }
}

void Record(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    PrivilegeChecks();
    std::string const before = InventoryFingerprint();
    bool const proxied = std::string(s.recordMode) != "none";
    auto const first = RecordOnce(s, proxied ? grantSocket : socketPath, ApprovalA);
    Check("status", first.status == s.expect, Name(first.status));
    Check("elapsed_within_expectation", first.seconds >= s.minSeconds && first.seconds <= s.maxSeconds,
        std::to_string(first.seconds));
    if (s.approvalUnused)
    {
        std::string const consumed = Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = " +
            Hex(ApprovalA));
        Check("refused_before_consuming_approval", !first.reviewServed && consumed == "0", consumed);
    }
    if (s.reattempt)
    {
        Scenario fresh = s;
        fresh.session = Session::Exact;
        fresh.during = During::None;
        auto const again = RecordOnce(fresh, socketPath, ApprovalB);
        Check("fresh_session_fresh_approval_status", again.status == s.expectSecond, Name(again.status));
    }
    Emit("approvals_consumed_A_B_C", true, Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval"));
    Verify(s, before);
}
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, s] : Cases)
            std::cout << name << ' ' << s.setupMode << ' ' << s.recordMode << '\n';
        return 0;
    }
    if (argc != 6)
        return 64;
    socketPath = argv[1];
    grantSocket = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    account = "pb59_writer";
    slotBase = 30;
    std::string const phase = argv[5];
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || (phase != "setup" && phase != "record"))
        return 64;
    for (auto [name, target] : {std::pair{"PB59_PASSWORD", &password}, std::pair{"PB59_OPERATOR_PASSWORD",
             &operatorPassword}, std::pair{"PB59_WORLD_PASSWORD", &worldPassword}})
    {
        char const* secret = std::getenv(name);
        if (!secret || !*secret)
            return 65;
        *target = secret;
    }
    if (mysql_library_init(0, nullptr, nullptr))
        return 66;
    if (phase == "setup")
        Setup(found->second);
    else
        Record(found->second);
    return allOk ? 0 : 1;
}
