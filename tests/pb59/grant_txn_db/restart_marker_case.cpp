// TEST-ONLY: the exact #200 RestartGrantMarker<Transport>::Record on a real disposable MySQL, after a restart.
//
// Two processes per case. "setup" writes the root and seal with the exact custody Writer and materializes the grants
// with the exact #190/#195 code, then writes the case's selected-set journal and faults, and exits as a crash would.
// "record" is a new process: the restarted operator, connected as a disposable principal holding only the grants
// #200's design names. It runs the exact Record once (twice for the racing and re-attempt cases), then reads the
// database back.
//
// HARNESS ONLY, not Core:
// - The selected-set journal (pb59_custody_grant_write_set/_member). #200 proposes that the grant writer insert it in
//   the same transaction as the two inventory inserts; that writer doesn't exist yet. So setup writes the journal
//   after #190 commits, and only where the grant commit was applied, as the atomic writer would. The journal's
//   encoding and digest are this harness's (typed columns; SHA-256 over a canonical field encoding).
// - The DDL for the three proposed tables (restart_marker_tables.test.sql).
// - The approval source: a fixture review and a one-use approval row consumed on a separate connection.
// - The transport. It reports CURRENT_USER() of the attested lease as the recovery operator.
//
// usage: restart_marker_case <socket> <proxy socket> <version> <case> <database> <setup|record>
//        restart_marker_case --list
#include "grant_txn_session.h"

#include "PB59MySqlWholeInventoryCollector.h"
#include "PB59RestartGrantMarker.h"

#include <openssl/sha.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

namespace Recovery = PB59::Recovery;

namespace
{
bool allOk = true;
std::string database, operatorAccount = "pb59_restart_operator";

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

// Exactly the row #190's StageGrantSave writes for a candidate position (grant_txn_session.h).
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

Recovery::InventoryReadbackLink GrantLink(std::size_t position)
{
    return {500, 0, static_cast<std::uint8_t>(slotBase + position), Candidates[position]};
}

// ---- the harness journal codec --------------------------------------------------------------------------------

void Field(std::string& out, std::optional<std::string> const& value)
{
    if (!value)
    {
        out += "N;";
        return;
    }
    out += std::to_string(value->size()) + ":" + *value + ";";
}

std::string Canonical(Recovery::InventoryReadbackLink const& link, Recovery::InventoryReadbackInstance const& item)
{
    auto num = [](auto v) { return std::optional<std::string>(std::to_string(v)); };
    std::string out;
    for (auto const& f : {num(link.owner), num(link.bag), num(link.slot), num(link.item), num(item.guid),
             item.entry ? num(*item.entry) : std::nullopt, num(item.owner), num(item.creator), num(item.giftCreator),
             num(item.count), num(item.duration), item.charges, item.flags ? num(*item.flags) : std::nullopt,
             std::optional<std::string>(item.enchantments), num(item.randomProperty), num(item.durability),
             num(item.playedTime), item.text})
        Field(out, f);
    return out;
}

ClearanceDigest Digest(Recovery::InventoryReadbackRows const& rows)
{
    std::string text = "pb59-grant-write-set-v1|" + std::to_string(rows.links.size()) + "|";
    for (std::size_t i = 0; i < rows.links.size(); ++i)
        text += Canonical(rows.links[i], rows.instances[i]) + "|";
    ClearanceDigest digest{};
    SHA256(reinterpret_cast<unsigned char const*>(text.data()), text.size(), digest.data());
    return digest;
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

std::string Quote(std::optional<std::string> const& value)
{
    if (!value)
        return "NULL";
    std::string out = "'";
    for (char c : *value)
        out += c == '\'' ? std::string("''") : std::string(1, c);
    return out + "'";
}

ClearanceDigest Fill(std::uint8_t byte)
{
    ClearanceDigest digest{};
    digest.fill(byte);
    return digest;
}

ClearanceDigest const ApprovalA = Fill(0xA1), ApprovalB = Fill(0xB2), ApprovalC = Fill(0xC3);

// ---- scenarios -------------------------------------------------------------------------------------------------

enum class Grants { Committed, LostAckApplied, LostAckNotApplied };
// Which candidates the journal records as selected, and how it is wrong.
enum class Journal { None, Both, First, Second, NotACandidate, CountTwo, OtherOwner, BadDigest, CountMismatch,
    WrongEpoch };
enum class Tamper { None, DeleteSecond, DeleteBoth, ChangeDurability, MoveToOtherOwner, ChangeBaseItem,
    ExternalReference, GiftWrapFirst, InsertSecondAfterNotApplied };
// How the authenticated review differs from the durable facts.
enum class Review { Exact, SelectionDigestDiffers, CandidatesDiffer, OtherRoot, OperatorDiffers,
    OmitsSecond, DescribesUnselectedSecond, Unchanged, ChangedDurabilityReviewed, ZeroApproval };
enum class Run { Once, Race, ReAttempt, OperatorSwitches, ConnectionKilled, Twice };
using S = RestartGrantMarkerStatus;

struct Scenario
{
    // setup
    Grants grants = Grants::Committed;
    Journal journal = Journal::Both;
    Tamper tamper = Tamper::None;
    bool recoveryChild = false;      // the original Writer also wrote an in-uptime recovery child
    bool approvalConsumed = false;   // approval A was already consumed
    // record
    Review review = Review::Exact;
    Run run = Run::Once;
    bool revokeInsert = false;       // the operator lacks INSERT on the marker table
    S expect = S::Unconfirmed;
    S expectSecond = S::Unconfirmed; // second Record (Race, ReAttempt)
    int markers = 0;                 // durable markers for the root afterwards
    bool verifiedAbsent = false;     // the exact #197 verified-absent clearance must still clear afterwards
    // runner: the record phase's operator connection through the proxy
    char const* setupMode = "none";
    char const* recordMode = "none";
    char const* note = "";
};

std::map<std::string, Scenario> const Cases{
    // Supported: an applied #190 commit whose selected rows are durable and exactly as recorded.
    {"applied_selected_both", {.expect = S::RecordedDurably, .markers = 1}},
    {"lost_ack_applied_selected_both", {.grants = Grants::LostAckApplied, .expect = S::RecordedDurably, .markers = 1,
        .setupMode = "applied"}},
    // An intentional subset with durable proof; the unselected candidate is absent everywhere.
    {"subset_first_selected_second_absent", {.journal = Journal::First, .tamper = Tamper::DeleteSecond,
        .review = Review::OmitsSecond, .expect = S::RecordedDurably, .markers = 1}},
    // Not applied: nothing durable and no journal. No marker; the verified-absent route still clears.
    {"lost_ack_not_applied_no_journal", {.grants = Grants::LostAckNotApplied, .journal = Journal::None,
        .review = Review::OmitsSecond, .verifiedAbsent = true, .setupMode = "not_applied"}},
    // Missing or malformed selection.
    {"applied_without_journal", {.journal = Journal::None}},
    {"journal_digest_corrupt", {.journal = Journal::BadDigest}},
    {"journal_count_mismatch", {.journal = Journal::CountMismatch}},
    {"journal_wrong_epoch", {.journal = Journal::WrongEpoch}},
    {"journal_selects_non_candidate", {.journal = Journal::NotACandidate}},
    {"journal_instance_count_two", {.journal = Journal::CountTwo}},
    {"journal_other_owner", {.journal = Journal::OtherOwner}},
    {"review_selection_digest_differs", {.review = Review::SelectionDigestDiffers}},
    {"review_candidates_differ", {.review = Review::CandidatesDiffer}},
    {"review_bound_to_other_root", {.review = Review::OtherRoot}},
    {"review_resolution_unchanged", {.review = Review::Unchanged}},
    {"review_operator_is_not_lease_principal", {.review = Review::OperatorDiffers}},
    {"zero_approval_refused", {.review = Review::ZeroApproval, .expect = S::Refused}},
    // Mixed selected outcomes and changed or foreign equipment.
    {"selected_both_second_deleted", {.tamper = Tamper::DeleteSecond, .review = Review::OmitsSecond}},
    {"selected_both_both_deleted", {.tamper = Tamper::DeleteBoth, .review = Review::OmitsSecond}},
    {"selected_first_second_present", {.journal = Journal::First, .review = Review::DescribesUnselectedSecond,
        .note = "an unselected candidate that is durable must refuse"}},
    {"selected_row_changed_review_agrees", {.tamper = Tamper::ChangeDurability,
        .review = Review::ChangedDurabilityReviewed,
        .note = "the review matches the changed row, the journal does not"}},
    {"selected_row_changed", {.tamper = Tamper::ChangeDurability}},
    {"selected_rows_moved_to_other_owner", {.tamper = Tamper::MoveToOtherOwner}},
    {"original_equipment_changed", {.tamper = Tamper::ChangeBaseItem}},
    {"selected_item_externally_referenced", {.tamper = Tamper::ExternalReference}},
    {"selected_item_gift_wrapped", {.tamper = Tamper::GiftWrapFirst}},
    // FINDING: nothing was applied; an intervening writer created 778 with #190's exact values, and a journal that
    // selects only 778 was forged. To Record that is indistinguishable from an intentional subset, so it records.
    // The journal's integrity (who may write it, and in which transaction) is the only guard. Characterization.
    {"forged_journal_after_not_applied", {.grants = Grants::LostAckNotApplied, .journal = Journal::Second,
        .tamper = Tamper::InsertSecondAfterNotApplied, .expect = S::RecordedDurably, .markers = 1,
        .setupMode = "not_applied", .note = "forged journal accepted: journal integrity is the only guard"}},
    // Existing evidence and one-shot authority.
    {"existing_recovery_child", {.recoveryChild = true}},
    {"approval_already_consumed", {.approvalConsumed = true}},
    {"record_twice_on_one_adapter", {.run = Run::Twice, .expect = S::RecordedDurably, .expectSecond = S::Refused,
        .markers = 1}},
    {"reattempt_after_success_fresh_approval", {.run = Run::ReAttempt, .expect = S::RecordedDurably,
        .expectSecond = S::Unconfirmed, .markers = 1}},
    {"racing_sessions", {.run = Run::Race, .markers = 1,
        .note = "two leases with two approvals; exactly one marker"}},
    // Lease continuity.
    {"operator_changes_mid_transaction", {.run = Run::OperatorSwitches}},
    {"connection_killed_before_inventory", {.run = Run::ConnectionKilled}},
    // Lost marker acknowledgement, then a fresh session with a fresh approval reconciles.
    {"marker_ack_lost_applied", {.run = Run::ReAttempt, .expect = S::Unconfirmed, .expectSecond = S::Unconfirmed,
        .markers = 1, .recordMode = "applied"}},
    {"marker_ack_lost_not_applied", {.run = Run::ReAttempt, .expect = S::Unconfirmed,
        .expectSecond = S::RecordedDurably, .markers = 1, .recordMode = "not_applied"}},
    // Privileges.
    {"operator_without_marker_insert", {.revokeInsert = true}},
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
    MySqlSession session(socketPath, Characters, Expected());
    auto value = session.Scalar(sql);
    return value ? *value : "<error>";
}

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
    return Admin().Raw("INSERT INTO pb59_custody_store (installation_id, realm_id, format_version, "
            "restore_epoch, last_generation) VALUES (7, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, 0)") &&
        Admin().Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES " + links) &&
        Admin().Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, "
            "duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) VALUES " +
            instances);
}

bool WriteJournal(Scenario const& s)
{
    if (s.journal == Journal::None)
        return true;
    Recovery::InventoryReadbackRows rows;
    auto add = [&](std::size_t position) {
        rows.links.push_back(GrantLink(position));
        rows.instances.push_back(GrantInstance(position));
    };
    switch (s.journal)
    {
        case Journal::First: add(0); break;
        case Journal::Second: add(1); break;
        default: add(0); add(1); break;
    }
    if (s.journal == Journal::NotACandidate)
    {
        rows.links[1].item = 779;
        rows.instances[1].guid = 779;
    }
    if (s.journal == Journal::CountTwo)
        rows.instances[0].count = 2;
    if (s.journal == Journal::OtherOwner)
    {
        rows.links[0].owner = 600;
        rows.instances[0].owner = 600;
    }
    auto digest = Digest(rows);
    if (s.journal == Journal::BadDigest)
        digest[0] ^= 1;
    std::size_t const count = rows.links.size() + (s.journal == Journal::CountMismatch ? 1 : 0);
    RestoreEpoch epoch = Scope().epoch;
    if (s.journal == Journal::WrongEpoch)
        epoch[15] ^= 1;
    std::string const key = "7, 1, " + std::to_string(Root.generation) + ", " + std::to_string(Root.ordinal);
    bool ok = Admin().Raw("INSERT INTO pb59_custody_grant_write_set (installation_id, realm_id, generation, ordinal, "
        "restore_epoch, seal_allocator, format_version, selected_count, selection_digest) VALUES (" + key + ", " +
        Hex(epoch) + ", " + Hex(Allocator()) + ", 1, " + std::to_string(count) + ", " + Hex(digest) + ")");
    for (std::size_t i = 0; ok && i < rows.links.size(); ++i)
    {
        auto const& l = rows.links[i];
        auto const& n = rows.instances[i];
        auto opt = [](auto const& v) { return v ? std::to_string(*v) : std::string("NULL"); };
        ok = Admin().Raw("INSERT INTO pb59_custody_grant_write_member (installation_id, realm_id, generation, "
            "ordinal, `position`, item_guid, link_owner, link_bag, link_slot, item_entry, item_owner, creator_guid, "
            "gift_creator_guid, item_count, duration, charges, flags, enchantments, random_property_id, durability, "
            "played_time, item_text) VALUES (" + key + ", " + std::to_string(i) + ", " + std::to_string(l.item) +
            ", " + std::to_string(l.owner) + ", " + std::to_string(l.bag) + ", " + std::to_string(l.slot) + ", " +
            opt(n.entry) + ", " + std::to_string(n.owner) + ", " + std::to_string(n.creator) + ", " +
            std::to_string(n.giftCreator) + ", " + std::to_string(n.count) + ", " + std::to_string(n.duration) +
            ", " + Quote(n.charges) + ", " + opt(n.flags) + ", " + Quote(n.enchantments) + ", " +
            std::to_string(n.randomProperty) + ", " + std::to_string(n.durability) + ", " +
            std::to_string(n.playedTime) + ", " + Quote(n.text) + ")");
    }
    return ok;
}

bool ApplyTamper(Tamper tamper)
{
    switch (tamper)
    {
        case Tamper::None: return true;
        case Tamper::DeleteSecond:
            return Admin().Raw("DELETE FROM character_inventory WHERE item = 778") &&
                Admin().Raw("DELETE FROM item_instance WHERE guid = 778");
        case Tamper::DeleteBoth:
            return Admin().Raw("DELETE FROM character_inventory WHERE item IN (777, 778)") &&
                Admin().Raw("DELETE FROM item_instance WHERE guid IN (777, 778)");
        case Tamper::ChangeDurability:
            return Admin().Raw("UPDATE item_instance SET durability = 1 WHERE guid = 777");
        case Tamper::MoveToOtherOwner:
            return Admin().Raw("UPDATE character_inventory SET guid = 600 WHERE item IN (777, 778)") &&
                Admin().Raw("UPDATE item_instance SET owner_guid = 600 WHERE guid IN (777, 778)");
        case Tamper::ChangeBaseItem:
            return Admin().Raw("UPDATE item_instance SET durability = 99 WHERE guid = 104");
        case Tamper::ExternalReference:
            return Admin().Raw("INSERT INTO mail_items (mail_id, item_guid, receiver) VALUES (9001, 777, 500)");
        case Tamper::GiftWrapFirst:
            return Admin().Raw("INSERT INTO character_gifts (guid, item_guid, entry, flags) VALUES (500, 777, 5042, 0)");
        case Tamper::InsertSecondAfterNotApplied:
            return Admin().Raw("INSERT INTO item_instance (guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, "
                    "count, duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, text) "
                    "VALUES (778, 2589, 500, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + GrantEnchants + "', -7, 41, 3, '')") &&
                Admin().Raw("INSERT INTO character_inventory (guid, bag, slot, item) VALUES (500, 0, " +
                    std::to_string(slotBase + 1) + ", 778)");
    }
    return false;
}

// The operator gets exactly what #200's design names: scoped custody and collector reads, the reviewed lock
// privilege (FOR UPDATE needs it), and INSERT on the marker table only.
bool GrantOperator(bool insert)
{
    std::string const who = " TO '" + operatorAccount + "'@'localhost'";
    std::vector<std::string> reads{"pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member",
        "pb59_custody_active_owner", "pb59_custody_active_item", "pb59_custody_grant_set",
        "pb59_custody_grant_candidate", "pb59_custody_grant_write_set", "pb59_custody_grant_write_member",
        "pb59_custody_restart_marker", "character_inventory", "item_instance", "character_gifts", "mail_items",
        "auctionhouse", "guild_bank_item", "item_refund_instance", "item_soulbound_trade_data", "item_loot_storage",
        "character_aura", "recovery_item"};
    bool ok = Admin().Raw("GRANT LOCK TABLES ON `" + database + "`.*" + who);
    for (auto const& table : reads)
        ok = ok && Admin().Raw("GRANT SELECT ON `" + database + "`.`" + table + "`" + who);
    return ok && (!insert ||
        Admin().Raw("GRANT INSERT ON `" + database + "`.`pb59_custody_restart_marker`" + who));
}

void Setup(Scenario const& s)
{
    Check("provisioned", Provision());
    GrantSession session(socketPath, Custody, Expected(), account, password);
    Writer<GrantSession> writer(session, Scope());
    bool ok = writer.AllocateGeneration() == Root.generation;
    auto forward = writer.ReserveForwardAttempt();
    ok = ok && forward && writer.InsertForward(std::move(*forward), Original()).status == WriteStatus::InsertedDurably;
    if (ok && s.recoveryChild)
    {
        RecoveryEvidence evidence{Root, ItemWriteEvidence{500, 11, 12, 13, 14, 16, Originals}, 0, 1, 1};
        auto child = writer.ReserveRecoveryAttempt(Root);
        ok = child && writer.InsertRecovery(std::move(*child), evidence).status == WriteStatus::InsertedDurably;
    }
    auto sealed = ok ? writer.SealGrants(GrantCaptureRequest{Scope(), Root, Original(), Allocator(), Candidates})
                     : GrantSealResult{};
    ok = ok && sealed.status == WriteStatus::InsertedDurably && sealed.receipt;
    Check("root_and_seal_by_exact_writer", ok);
    if (!ok)
        return;
    {
        bool const viaProxy = s.grants != Grants::Committed;
        std::string const saved = grantSocket;
        if (!viaProxy)
            grantSocket = socketPath;
        DbSession grant({});
        ProtectedGrantWriter<DbSession> grants(grant);
        auto const status = grants.Run({Scope(), Root, Allocator(), Original()}, std::move(*sealed.receipt));
        grantSocket = saved;
        auto const want = s.grants == Grants::Committed ? GrantMaterializationStatus::Committed
                                                        : GrantMaterializationStatus::Unconfirmed;
        Check("grant_status", status == want, Name(status));
    }
    std::string const durable = Scalar("SELECT COUNT(*) FROM item_instance WHERE guid IN (777, 778)");
    Check("grant_rows_durable", durable == (s.grants == Grants::LostAckNotApplied ? "0" : "2"), durable);
    Check("journal_written", WriteJournal(s));
    Check("tamper", ApplyTamper(s.tamper));
    bool approvals = true;
    for (auto const& digest : {ApprovalA, ApprovalB, ApprovalC})
        approvals = approvals && Admin().Raw("INSERT INTO pb59_test_restart_approval (approval_digest, consumed) "
            "VALUES (" + Hex(digest) + ", " + (s.approvalConsumed && digest == ApprovalA ? "1" : "0") + ")");
    Check("approvals_provisioned", approvals);
    Check("operator_granted", GrantOperator(!s.revokeInsert));
}

// ---- record ----------------------------------------------------------------------------------------------------

using Row64 = std::vector<std::optional<std::string>>;

// Text-protocol rows on the lease itself (inside its transaction).
std::optional<std::vector<Row64>> Rows(MYSQL* mysql, std::string const& sql)
{
    if (!mysql || mysql_real_query(mysql, sql.data(), sql.size()))
        return std::nullopt;
    MYSQL_RES* result = mysql_store_result(mysql);
    if (!result)
        return std::nullopt;
    std::vector<Row64> rows;
    unsigned const fields = mysql_num_fields(result);
    while (MYSQL_ROW row = mysql_fetch_row(result))
    {
        unsigned long* lengths = mysql_fetch_lengths(result);
        Row64 values;
        for (unsigned i = 0; i < fields; ++i)
            values.push_back(row[i] ? std::optional<std::string>(std::string(row[i], lengths[i])) : std::nullopt);
        rows.push_back(std::move(values));
    }
    mysql_free_result(result);
    return mysql_errno(mysql) ? std::nullopt : std::optional(std::move(rows));
}

class Transport final : public PB59::CustodyDb::MySqlClearanceSession
{
public:
    Transport(std::string const& socket, Scenario const& scenario, ClearanceDigest approval)
        : MySqlClearanceSession(socket, Characters, Expected(), operatorAccount, password),
          _scenario(scenario), _approval(approval) {}

    std::function<void()> beforeInventory;
    std::size_t operatorCalls = 0;
    bool reviewServed = false;

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        if (!BeginOperatorReconciliation(scope))
            return std::nullopt;
        auto const user = Scalar("SELECT CURRENT_USER()");
        if (!user)
            return std::nullopt;
        _principal = *user;
        AllocatorIncarnation lease{};
        lease.fill(0x6E);    // the live operator lease has its own identity, distinct from the seal allocator
        _transaction = ClearanceTransaction{lease, Thread(), ++_serial};
        return _transaction;
    }

    std::optional<ClearanceTransaction> CurrentTransaction() noexcept
    {
        if (!Handle() || mysql_thread_id(Handle()) != Thread())
            return std::nullopt;
        return _transaction;
    }

    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != _transaction || CurrentTransaction() != _transaction || _principal.empty())
            return std::nullopt;
        ++operatorCalls;
        if (_scenario.run == Run::OperatorSwitches && operatorCalls > 3)
            return std::string_view("intruder@localhost");
        return std::string_view(_principal);
    }

    // HARNESS: the trusted review source. Consumes the one-use approval on its own connection, independently of the
    // marker transaction, then serves the fixture review bound to this request.
    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& transaction,
        RestartGrantMarkerRequest const& request)
    {
        if (transaction != _transaction || request.approval != _approval)
            return std::nullopt;
        {
            MySqlSession source(socketPath, Characters, Expected());
            if (!source.Raw("UPDATE pb59_test_restart_approval SET consumed = 1 WHERE approval_digest = " +
                    Hex(request.approval) + " AND consumed = 0") || mysql_affected_rows(source.Handle()) != 1)
                return std::nullopt;
        }
        reviewServed = true;
        auto const& s = _scenario;
        ReviewedRestartGrant review;
        review.binding = InventoryReviewBinding{request.scope, request.root, ReviewedItemWrite::Capture(Original()),
            std::nullopt, _principal, Resolution::VerifiedRecovered, request.approval};
        if (s.review == Review::OtherRoot)
            review.binding.root = {1, 2};
        if (s.review == Review::OperatorDiffers)
            review.binding.operatorId = "pb59_other_operator@localhost";
        if (s.review == Review::Unchanged)
            review.binding.resolution = Resolution::VerifiedUnchanged;
        review.sealAllocator = Allocator();
        review.sealedCandidates = {Candidates.begin(), Candidates.end()};
        if (s.review == Review::CandidatesDiffer)
            review.sealedCandidates = {777};
        // The reviewer approved the durable selection the journal records (as the selected-set writer would).
        Recovery::InventoryReadbackRows selected;
        std::vector<std::size_t> positions;
        switch (s.journal)
        {
            case Journal::First: positions = {0}; break;
            case Journal::Second: positions = {1}; break;
            default: positions = {0, 1}; break;
        }
        for (auto p : positions)
        {
            selected.links.push_back(GrantLink(p));
            selected.instances.push_back(GrantInstance(p));
        }
        review.selectionDigest = Digest(selected);
        if (s.review == Review::SelectionDigestDiffers)
            review.selectionDigest[31] ^= 1;
        // The complete reviewed inventory: the base rows plus the grants the reviewer saw.
        for (auto const& row : Base)
        {
            review.expectedInventory.links.push_back({500, 0, row.slot, row.guid});
            review.expectedInventory.instances.push_back(BaseInstance(row));
        }
        std::vector<std::size_t> seen{0, 1};
        if (s.review == Review::OmitsSecond)
            seen = {0};
        if (s.journal == Journal::Second)
            seen = {1};
        for (auto p : seen)
        {
            review.expectedInventory.links.push_back(GrantLink(p));
            auto instance = GrantInstance(p);
            if (s.review == Review::ChangedDurabilityReviewed && p == 0)
                instance.durability = 1;
            review.expectedInventory.instances.push_back(instance);
        }
        return review;
    }

    // HARNESS: locks and decodes the complete committed journal and checks its canonical digest.
    std::optional<CommittedGrantSelection> ReadLockedGrantSelection(ClearanceTransaction const& transaction,
        StoreScope const& scope, Attempt root)
    {
        if (transaction != _transaction || CurrentTransaction() != _transaction)
            return std::nullopt;
        std::string const key = " WHERE installation_id = " + std::to_string(scope.installation) +
            " AND realm_id = " + std::to_string(scope.realm) + " AND generation = " + std::to_string(root.generation) +
            " AND ordinal = " + std::to_string(root.ordinal);
        auto head = Rows(Handle(), "SELECT restore_epoch, seal_allocator, format_version, selected_count, "
            "selection_digest FROM pb59_custody_grant_write_set" + key + " FOR UPDATE");
        if (!head || head->size() != 1)
            return std::nullopt;
        auto const& h = head->front();
        if (!h[0] || !h[1] || !h[4] || h[0]->size() != 16 || h[1]->size() != 16 || h[4]->size() != 32 ||
            h[2] != std::optional<std::string>("1"))
            return std::nullopt;
        if (!std::equal(scope.epoch.begin(), scope.epoch.end(), reinterpret_cast<std::uint8_t const*>(h[0]->data())))
            return std::nullopt;
        auto members = Rows(Handle(), "SELECT `position`, item_guid, link_owner, link_bag, link_slot, item_entry, "
            "item_owner, creator_guid, gift_creator_guid, item_count, duration, charges, flags, enchantments, "
            "random_property_id, durability, played_time, item_text FROM pb59_custody_grant_write_member" + key +
            " ORDER BY `position` FOR UPDATE");
        if (!members || std::to_string(members->size()) != h[3].value_or(""))
            return std::nullopt;
        CommittedGrantSelection selection;
        selection.scope = scope;
        selection.root = root;
        std::copy(h[1]->begin(), h[1]->end(), selection.sealAllocator.begin());
        std::copy(h[4]->begin(), h[4]->end(), selection.digest.begin());
        try
        {
            for (std::size_t i = 0; i < members->size(); ++i)
            {
                auto const& m = (*members)[i];
                auto u = [&](std::size_t c) { return static_cast<std::uint32_t>(std::stoul(m[c].value())); };
                if (u(0) != i)
                    return std::nullopt;
                selection.rows.links.push_back({u(2), u(3), static_cast<std::uint8_t>(u(4)), u(1)});
                Recovery::InventoryReadbackInstance n{};
                n.guid = u(1);
                n.entry = m[5] ? std::optional<std::uint32_t>(u(5)) : std::nullopt;
                n.owner = u(6);
                n.creator = u(7);
                n.giftCreator = u(8);
                n.count = u(9);
                n.duration = static_cast<std::int32_t>(std::stol(m[10].value()));
                n.charges = m[11];
                n.flags = m[12] ? std::optional<std::uint32_t>(u(12)) : std::nullopt;
                n.enchantments = m[13].value();
                n.randomProperty = static_cast<std::int16_t>(std::stoi(m[14].value()));
                n.durability = static_cast<std::uint16_t>(u(15));
                n.playedTime = u(16);
                n.text = m[17];
                selection.rows.instances.push_back(std::move(n));
            }
        }
        catch (...)
        {
            return std::nullopt;
        }
        if (Digest(selection.rows) != selection.digest)
            return std::nullopt;
        return selection;
    }

    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        if (beforeInventory)
            beforeInventory();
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
    Scenario const& _scenario;
    ClearanceDigest _approval;
    std::string _principal;
    std::optional<ClearanceTransaction> _transaction;
    std::uint64_t _serial = 0;
};

static_assert(RestartGrantMarkerTransport<Transport>);

S RecordOnce(std::string const& socket, Scenario const& s, ClearanceDigest approval,
    std::function<void(Transport&)> const& prepare = {}, double* seconds = nullptr)
{
    Transport transport(socket, s, approval);
    if (prepare)
        prepare(transport);
    RestartGrantMarker<Transport> marker(transport);
    auto const start = std::chrono::steady_clock::now();
    auto const status = marker.Record({Scope(), Root, approval});
    if (seconds)
        *seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return status;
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
        return ReadLockedMySqlInventory(lender, transaction, owner, keys);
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
    ClearTransport transport(socketPath, Characters, Expected());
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
    return Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM character_inventory), (SELECT COUNT(*) FROM "
        "item_instance), (SELECT COALESCE(SUM(durability), 0) FROM item_instance), (SELECT COALESCE(SUM(guid * slot), "
        "0) FROM character_inventory))");
}

void PrivilegeChecks()
{
    MySqlSession op(socketPath, Characters, Expected(), operatorAccount, password);
    Check("operator_connects", op.Open());
    auto denied = [&](char const* name, std::string const& sql) {
        unsigned const error = Try(op, sql);
        Check(std::string("operator_denied_") + name, error == 1142, std::to_string(error));
    };
    denied("clear_root", "UPDATE pb59_custody_attempt SET cleared_at = NOW(6) WHERE generation = 1");
    denied("release_owner", "DELETE FROM pb59_custody_active_owner WHERE owner_guid = 500");
    denied("release_items", "DELETE FROM pb59_custody_active_item WHERE owner_guid = 500");
    denied("write_journal", "INSERT INTO pb59_custody_grant_write_set (installation_id) VALUES (7)");
    denied("alter_marker", "UPDATE pb59_custody_restart_marker SET operator_id = 'x'");
    denied("delete_marker", "DELETE FROM pb59_custody_restart_marker");
    denied("write_inventory", "UPDATE item_instance SET durability = 0 WHERE guid = 777");
    denied("consume_approval", "UPDATE pb59_test_restart_approval SET consumed = 1");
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
            row == "0102030405060708090A0B0C0D0E0F10|5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A|1|" + operatorAccount +
                "@localhost", row);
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
    if (s.markers && s.journal == Journal::Both && s.tamper == Tamper::None)
    {
        // The exact #197 clearance has no consumer for this marker: it still has no path to clear the root.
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
    std::string const first = proxied ? grantSocket : socketPath;
    ClearanceDigest const approval = s.review == Review::ZeroApproval ? ClearanceDigest{} : ApprovalA;

    switch (s.run)
    {
        case Run::Race:
        {
            std::atomic<bool> holding{false};
            S a = S::Refused, b = S::Refused;
            double waited = 0;
            std::thread ta([&] {
                mysql_thread_init();
                a = RecordOnce(socketPath, s, ApprovalA, [&](Transport& t) {
                    t.beforeInventory = [&] {
                        holding = true;
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                    };
                });
                mysql_thread_end();
            });
            while (!holding)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::thread tb([&] {
                mysql_thread_init();
                b = RecordOnce(socketPath, s, ApprovalB, {}, &waited);
                mysql_thread_end();
            });
            ta.join();
            tb.join();
            Check("race_first_recorded", a == S::RecordedDurably, Name(a));
            Check("race_second_unconfirmed", b == S::Unconfirmed, Name(b));
            Check("race_second_waited_on_store_lock", waited > 1.0, std::to_string(waited));
            break;
        }
        case Run::Twice:
        {
            Transport transport(socketPath, s, ApprovalA);
            RestartGrantMarker<Transport> marker(transport);
            auto const one = marker.Record({Scope(), Root, ApprovalA});
            auto const two = marker.Record({Scope(), Root, ApprovalB});
            Check("first_status", one == s.expect, Name(one));
            Check("second_status_on_same_adapter", two == s.expectSecond, Name(two));
            break;
        }
        default:
        {
            std::function<void(Transport&)> prepare;
            if (s.run == Run::ConnectionKilled)
                prepare = [](Transport& t) {
                    t.beforeInventory = [&t] {
                        Check("operator_lease_killed", Admin().Raw("KILL CONNECTION " + std::to_string(t.Thread())));
                    };
                };
            auto const status = RecordOnce(first, s, approval, prepare);
            Check("status", status == s.expect, Name(status));
            if (s.run == Run::ReAttempt)
            {
                // A fresh session after restart, with a fresh approval, once the prior outcome is reconciled.
                auto const again = RecordOnce(socketPath, s, ApprovalB);
                Check("fresh_session_fresh_approval_status", again == s.expectSecond, Name(again));
            }
            break;
        }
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
    if (argc != 7)
        return 64;
    socketPath = argv[1];
    grantSocket = argv[2];
    serverVersion = argv[3];
    caseName = argv[4];
    database = Custody = Characters = argv[5];
    account = "root";
    slotBase = 30;
    std::string const phase = argv[6];
    auto const found = Cases.find(caseName);
    if (found == Cases.end() || (phase != "setup" && phase != "record"))
        return 64;
    if (phase == "setup")
        Setup(found->second);
    else
    {
        char const* secret = std::getenv("PB59_OPERATOR_PASSWORD");
        if (!secret || !*secret)
            return 65;
        password = secret;
        Record(found->second);
    }
    return allOk ? 0 : 1;
}
