// TEST-ONLY: the exact native selected-set journal writer (format 2, #205), the exact RecordMySqlRestartGrantMarker
// and the exact ClearMySqlRestartGrant (#206), with #208's required session attestation, on a real disposable MySQL
// (CS01 #80 7438973679, #68 7438858829, #80 7438642428 and #68 7440166192).
//
// Up to three processes per case, as restarts would have them. "setup" writes the root and seal with the exact custody
// Writer as pb59_writer, then materializes the grants with the exact ProtectedGrantWriter and MySqlGrantTransaction.
// That transaction now writes the journal itself, in the same transaction as the item inserts. Setup then applies the
// case's faults and exits. "record" is a new process. It hands a dedicated connection, configured for the case, to
// the exact RecordMySqlRestartGrantMarker as pb59_restart_operator, whose privileges come only through the role
// pb59_restart_role. Then it reads the database back. "clear", when the case has one, is a third process. It hands a
// new connection to the exact ClearMySqlRestartGrant as pb59_restart_clearer, whose privileges come only through the
// role pb59_restart_clearance_role, with a fresh one-use approval.
//
// No journal here is written by this harness except where a case says so: the post-commit tampering a database
// administrator could do, and the forgeries by the world and writer principals. #201's synthetic forged-journal
// characterization stays separate.
//
// HARNESS ONLY, not Core:
// - The DDL (native_journal_tables.test.sql) and the principals, role and grants (the runner).
// - The review sources: an independent lease check against PROCESSLIST, the operator identity, and a fixture review
//   whose selection digest is computed here from the documented format 2 and plan serial with the exact codec. Each
//   consumes a one-use approval on its own root connection. The clearance source also states the marker it issued.
//   All of this stands in for the production approval provider, which is fixture-only here: no selected journal,
//   marker or approval in these databases is an authentic committed selection.
// - The connection set-up for each case (timeouts, role, sql_mode, reconnect, faults).
//
// usage: native_journal_case <socket> <proxy socket> <version> <case> <setup|record|clear>
//        native_journal_case --list
#include "grant_txn_session.h"

#include "PB59MySqlRestartGrantClearance.h"
#include "PB59GatewayReconciliation.h"

#include <openssl/evp.h>

#include <chrono>
#include <future>
#include <latch>
#include <random>
#include <thread>
#include <tuple>
#include <vector>

namespace Recovery = PB59::Recovery;
namespace RP = PB59::Custody::RecoveryProof;

namespace
{
bool allOk = true;
std::string operatorPassword, worldPassword, clearerPassword;
std::string const OperatorAccount = "pb59_restart_operator", OperatorId = "pb59_restart_operator@localhost";
std::string const RoleId = "`pb59_restart_role`@`%`";
std::string const ClearerAccount = "pb59_restart_clearer", ClearerId = "pb59_restart_clearer@localhost";
std::string const ClearRoleId = "`pb59_restart_clearance_role`@`%`";
std::string const WriterId = "pb59_writer@localhost", WriterRoleId = "`pb59_writer_role`@`%`";
MYSQL* leaseHandle = nullptr;     // the latest marker or clearance lease, for faults that drift its own session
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

// The format-2 digest over the authenticated plan serial, computed independently of the writer from the rows the
// review expects. Format 1 (no plan) is only for the legacy-journal cases.
GrantJournalDigest JournalDigest(std::vector<std::size_t> const& positions, Attempt root = Root,
    RestoreEpoch epoch = Scope().epoch, std::uint32_t format = GrantJournalFormat, std::uint64_t plan = PlanSerial)
{
    std::vector<LockedGrantJournal::Member> members;
    for (auto p : positions)
        members.push_back({Candidates[p], GrantJournalCodec::Encode(GrantRow(p)).value()});
    StoreScope scope = Scope();
    scope.epoch = epoch;
    return GrantJournalCodec::Digest(scope, root, Allocator(), members, format,
        format == GrantJournalFormat ? plan : 0).value();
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

// A and B: marker approvals. C and D: clearance approvals.
ClearanceDigest const ApprovalA = Fill(0xA1), ApprovalB = Fill(0xB2), ApprovalC = Fill(0xC3), ApprovalD = Fill(0xD4);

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
    HandedInTransaction, HeaderPlanTrigger, HeaderEpochTrigger, HeaderCountTrigger, MemberMovedTrigger,
    MemberGuidTrigger, ExtraMemberTrigger, NoPayloadRead, NoPlanRead };
// What happens to the committed state before the restart.
enum class After { None, FlipPayloadByte, SwapPositions, TruncatePayload, DeleteMember, ChangeEpoch,
    ChangeAllocator, DigestOtherRoot, DigestOtherEpoch, WorldForgesSecond, WriterForgesSecond };
// How the dedicated operator connection is set up.
enum class Session { Exact, LockWaitMismatch, RoleNone, NonStrict, ReconnectOn, WorldPrincipal, CharactersDefault,
    LeaseIdMismatch, PoolReset, InTransaction, AutocommitOff, SameSchemas, OtherRoleExpected,
    OtherPrincipalExpected };
// What happens while Record runs.
enum class During { None, LeaseRevoked, ConnectionKilled, MetadataLockOnJournal, RowLockOnJournal,
    RowLockOnStoreUnattested, RowLockOnStoreBounded };
// What root changes before the record or clear process starts: missing, altered or moved equipment, unselected
// candidates that reappear, and tampered evidence (as a database administrator could leave them).
enum class Tamper { None, DeleteSelected, DeleteOriginal, DeleteOtherEquipment, AlterSelected, MailSelected,
    AuctionSelected, GiftSelected, ForeignUnselected, OrphanUnselected, OtherOwnerUnselected, LegacyJournal,
    PlanChanged, PlanChangedRedigested, PlanNull, MarkerOperatorChanged, MarkerApprovalChanged,
    MarkerSelectionChanged, MarkerDeleted, ChildAttempt, AlterOtherEquipment };
// The clearance process: none, one attempt, one attempt then a fresh session with a fresh approval, or two
// simultaneous attempts on separate leases.
enum class Clear { None, Once, ThenFresh, Concurrent };
// Clearance faults: the lease, the review source and interruptions.
enum class ClearFault { None, ZeroRowBound, RowWaitMismatch, RoleNone, MarkerPrincipal, ReconnectOn, InTransaction,
    LeaseRevoked, KillAfterAudit, KillAfterItems, KillBeforeCommit, OwnerReleaseFails, MarkerRowLock, RootRowLock,
    MarkerTableLock, SameApprovalAsMarker, MarkerApprovalReplayed, ApprovalConsumed, ForgedMarkerApproval,
    ForgedMarkerOperator, ReviewOperatorMismatch, ForgedPlan, ForgedSelection };
using CS = ClearanceStatus;
// #208: a session setting that differs at hand-over (start) or drifts on the lease itself after its writes and before
// its commit. Principal at start means the settings name another account; drifted, COM_CHANGE_USER to acore_world.
enum class Drift { None, RowWait, MetadataWait, Role, Strict, Schema, PoolReset, Principal, OtherRole };
// #213 negative controls: the record phase replaces Record with a direct use of a principal's own login.
enum class Forge { None, OperatorMarker, WriterChildLegacy, LegacyChildAbsent, ClearerOtherRoot, Grants,
    GateMatrix };
// #220 gateway (test-only child): how the record and clear phases drive RestartRecoveryGateway. Exact adds the
// replay checks; RawMarker records with the operator's own login instead; the rest are fixture-authority faults.
enum class Gateway { None, Exact, Plain, RawMarker, AlterAfterSigning, BindingFaults,
    // #222 child: owner claims under concurrency, termination proof, and status/boot after a lost acknowledgement.
    Concurrent, AckLost, TerminationUnproven };
using GR = RP::GatewayResult;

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
    // Restart recovery (#206).
    Tamper beforeRecord = Tamper::None;
    bool concurrentRecord = false;      // approvals A and B on two leases at once
    Clear clear = Clear::None;
    Tamper beforeClear = Tamper::None;
    ClearFault clearFault = ClearFault::None;
    CS clearExpect = CS::Unconfirmed;
    CS clearSecond = CS::Unconfirmed;
    bool released = false;              // the root ends cleared and its custody keys released
    bool clearApprovalUnused = false;   // the attempt must fail before the review consumes approval C
    double clearMin = 0, clearMax = 10;
    char const* clearMode = "none";
    // #208 session bounds and the child-attempt control.
    Drift grantStart = Drift::None;
    Drift grantDrift = Drift::None;
    Drift recordDrift = Drift::None;
    bool operatorDrift = false;         // the source reports another operator after the marker INSERT
    Drift clearDrift = Drift::None;
    bool childByWriter = false;         // the exact Writer records a recovery (child) attempt under the root
    Forge forge = Forge::None;
    bool gateProbe = false;             // probe the store gate while the source reads and spends the approval
    bool reviewFollowsDb = false;       // the clearance source serves the altered inventory under approval C
    Gateway gateway = Gateway::None;
    GR gatewayRecord = GR::RecordedDurably;
    GR gatewayClear = GR::Refused;
};

// A clearance case: the marker records first (approval A), then a new process clears (approval C).
Scenario Cl(Scenario s)
{
    s.expect = S::RecordedDurably;
    s.markers = 1;
    if (s.clear == Clear::None)
        s.clear = Clear::Once;
    return s;
}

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
    // #210: the writer verifies the stored header, the member count and every stored member before commit, so a
    // journal the server stores differently from the staged one rolls back with the items (#207 finding 3).
    {"journal_payload_altered_on_insert", {.grant = Grant::PayloadTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_header_plan_altered_on_insert", {.grant = Grant::HeaderPlanTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_header_epoch_altered_on_insert", {.grant = Grant::HeaderEpochTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_header_count_altered_on_insert", {.grant = Grant::HeaderCountTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_member_moved_on_insert", {.grant = Grant::MemberMovedTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_member_guid_altered_on_insert", {.grant = Grant::MemberGuidTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_extra_member_on_insert", {.grant = Grant::ExtraMemberTrigger, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    // The readback fails closed when the role cannot read a compared column.
    {"journal_readback_payload_denied", {.grant = Grant::NoPayloadRead, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
    {"journal_readback_plan_denied", {.grant = Grant::NoPlanRead, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .verifiedAbsent = true}},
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
    // The operator is connected with its own privileged role, but the settings name another real principal or
    // role: only the principal or role attestation refuses it (the compensating-guard controls for those checks).
    {"session_other_role_expected", {.session = Session::OtherRoleExpected, .approvalUnused = true}},
    {"session_other_principal_expected", {.session = Session::OtherPrincipalExpected, .approvalUnused = true}},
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
    // #208 attests innodb_lock_wait_timeout: a 4 s session against the 2 s bound is refused at Open (was #207's
    // characterization row_lock_on_store_not_attested, which waited 4 s).
    {"row_wait_mismatch_refused_at_open", {.during = During::RowLockOnStoreUnattested, .approvalUnused = true,
        .maxSeconds = 1}},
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
    // Format 2: a legacy or re-planned journal cannot authorize a marker.
    {"marker_journal_legacy_format", {.beforeRecord = Tamper::LegacyJournal}},
    {"marker_plan_serial_redigested", {.beforeRecord = Tamper::PlanChangedRedigested}},
    {"marker_plan_serial_null", {.beforeRecord = Tamper::PlanNull}},
    // Missing, moved or reappearing equipment before the marker.
    {"marker_selected_item_missing", {.beforeRecord = Tamper::DeleteSelected}},
    {"marker_original_item_missing", {.beforeRecord = Tamper::DeleteOriginal}},
    {"marker_selected_item_in_mail", {.beforeRecord = Tamper::MailSelected}},
    {"marker_selected_item_in_auction", {.beforeRecord = Tamper::AuctionSelected}},
    {"marker_selected_item_gift_wrapped", {.beforeRecord = Tamper::GiftSelected}},
    {"marker_subset_unselected_present", {.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1",
        .reviewed = {0}, .beforeRecord = Tamper::ForeignUnselected}},
    // Simultaneous markers on two leases (A and B): exactly one records.
    {"concurrent_markers_one_records", {.expect = S::RecordedDurably, .markers = 1, .concurrentRecord = true}},

    // ---- #206 ClearMySqlRestartGrant, a third process on a new clearance-role lease ----
    // End to end, then a fresh session with approval D finds nothing left to clear.
    {"clear_after_marker", Cl({.clear = Clear::ThenFresh, .clearExpect = CS::ClearedDurably, .released = true})},
    // A legitimate selected subset clears; the unselected candidate must stay absent.
    {"clear_subset_plan", Cl({.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1", .reviewed = {0},
        .clearExpect = CS::ClearedDurably, .released = true})},
    {"clear_after_grant_ack_lost_applied", Cl({.grant = Grant::AckLostApplied, .grantStatus = G::Unconfirmed,
        .setupMode = "applied", .clearExpect = CS::ClearedDurably, .released = true})},
    {"clear_after_marker_ack_lost_applied", {.reattempt = true, .expect = S::Unconfirmed,
        .expectSecond = S::Unconfirmed, .markers = 1, .recordMode = "applied", .clear = Clear::Once,
        .clearExpect = CS::ClearedDurably, .released = true}},
    {"clear_after_marker_ack_lost_not_applied", {.reattempt = true, .expect = S::Unconfirmed,
        .expectSecond = S::RecordedDurably, .markers = 1, .recordMode = "not_applied", .clear = Clear::Once,
        .clearExpect = CS::ClearedDurably, .released = true}},
    {"clear_without_marker", {.revokeMarkerInsert = true, .clear = Clear::Once}},
    // Lost clearance acknowledgements, reconciled by a fresh session with approval D.
    {"clear_ack_lost_applied", Cl({.clear = Clear::ThenFresh, .released = true, .clearMode = "applied"})},
    {"clear_ack_lost_not_applied", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMode = "not_applied"})},
    // Interrupted clearance transactions roll back whole; a fresh session with approval D then clears.
    {"clear_killed_after_audit_update", Cl({.clear = Clear::ThenFresh, .clearFault = ClearFault::KillAfterAudit,
        .clearSecond = CS::ClearedDurably, .released = true})},
    {"clear_killed_after_key_release", Cl({.clear = Clear::ThenFresh, .clearFault = ClearFault::KillAfterItems,
        .clearSecond = CS::ClearedDurably, .released = true})},
    {"clear_killed_before_commit", Cl({.clear = Clear::ThenFresh, .clearFault = ClearFault::KillBeforeCommit,
        .clearSecond = CS::ClearedDurably, .released = true})},
    {"clear_owner_release_fails", Cl({.clear = Clear::ThenFresh, .clearFault = ClearFault::OwnerReleaseFails,
        .clearSecond = CS::ClearedDurably, .released = true})},
    {"clear_lease_revoked_mid_clear", Cl({.clear = Clear::ThenFresh, .clearFault = ClearFault::LeaseRevoked,
        .clearSecond = CS::ClearedDurably, .released = true})},
    // Simultaneous recovery attempts: exactly one clearance commits.
    {"concurrent_clears_one_clears", Cl({.clear = Clear::Concurrent, .released = true})},
    {"concurrent_markers_then_concurrent_clears", {.expect = S::RecordedDurably, .markers = 1,
        .concurrentRecord = true, .clear = Clear::Concurrent, .released = true}},
    // Missing, altered or moved equipment after the marker.
    {"clear_selected_item_missing", Cl({.beforeClear = Tamper::DeleteSelected})},
    {"clear_original_item_missing", Cl({.beforeClear = Tamper::DeleteOriginal})},
    {"clear_other_equipment_missing", Cl({.beforeClear = Tamper::DeleteOtherEquipment})},
    {"clear_selected_item_altered", Cl({.beforeClear = Tamper::AlterSelected})},
    {"clear_selected_item_in_mail", Cl({.beforeClear = Tamper::MailSelected})},
    {"clear_selected_item_in_auction", Cl({.beforeClear = Tamper::AuctionSelected})},
    {"clear_selected_item_gift_wrapped", Cl({.beforeClear = Tamper::GiftSelected})},
    {"clear_subset_unselected_present", Cl({.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1",
        .reviewed = {0}, .beforeClear = Tamper::ForeignUnselected})},
    {"clear_subset_unselected_orphan", Cl({.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1",
        .reviewed = {0}, .beforeClear = Tamper::OrphanUnselected})},
    {"clear_subset_unselected_other_owner", Cl({.grant = Grant::PlanFirstOnly, .durable = "1", .journal = "1|1",
        .reviewed = {0}, .beforeClear = Tamper::OtherOwnerUnselected})},
    // Missing or altered evidence after the marker.
    {"clear_marker_deleted", Cl({.beforeClear = Tamper::MarkerDeleted})},
    {"clear_marker_operator_changed", Cl({.beforeClear = Tamper::MarkerOperatorChanged})},
    {"clear_marker_approval_changed", Cl({.beforeClear = Tamper::MarkerApprovalChanged})},
    {"clear_marker_selection_changed", Cl({.beforeClear = Tamper::MarkerSelectionChanged})},
    {"clear_journal_legacy_format", Cl({.beforeClear = Tamper::LegacyJournal})},
    {"clear_plan_serial_changed", Cl({.beforeClear = Tamper::PlanChanged})},
    {"clear_plan_serial_redigested", Cl({.beforeClear = Tamper::PlanChangedRedigested})},
    {"clear_plan_serial_null", Cl({.beforeClear = Tamper::PlanNull})},
    // Forged, replayed or consumed approvals and reviews (HARNESS source deliberately serves them).
    {"clear_same_approval_as_marker", Cl({.clearFault = ClearFault::SameApprovalAsMarker})},
    {"clear_marker_approval_replayed", Cl({.clearFault = ClearFault::MarkerApprovalReplayed})},
    {"clear_approval_already_consumed", Cl({.clearFault = ClearFault::ApprovalConsumed})},
    {"clear_forged_marker_approval", Cl({.clearFault = ClearFault::ForgedMarkerApproval})},
    {"clear_forged_marker_operator", Cl({.clearFault = ClearFault::ForgedMarkerOperator})},
    {"clear_review_operator_mismatch", Cl({.clearFault = ClearFault::ReviewOperatorMismatch})},
    {"clear_forged_plan_serial", Cl({.clearFault = ClearFault::ForgedPlan})},
    {"clear_forged_selection", Cl({.clearFault = ClearFault::ForgedSelection})},
    // The clearance lease.
    {"clear_zero_row_bound_refused", Cl({.clearFault = ClearFault::ZeroRowBound, .clearApprovalUnused = true})},
    {"clear_row_wait_mismatch", Cl({.clearFault = ClearFault::RowWaitMismatch, .clearApprovalUnused = true})},
    {"clear_role_not_active", Cl({.clearFault = ClearFault::RoleNone, .clearApprovalUnused = true})},
    {"clear_reconnect_enabled", Cl({.clearFault = ClearFault::ReconnectOn, .clearApprovalUnused = true})},
    {"clear_handed_over_in_transaction", Cl({.clearFault = ClearFault::InTransaction,
        .clearApprovalUnused = true})},
    // The marker role, attested as itself, lacks the clearance privileges: the audit UPDATE is denied.
    {"clear_by_marker_principal", Cl({.clearFault = ClearFault::MarkerPrincipal})},
    // Same-transaction locks.
    {"clear_marker_row_locked_nowait", Cl({.clearFault = ClearFault::MarkerRowLock, .clearMax = 1})},
    {"clear_root_row_lock_bounded", Cl({.clearFault = ClearFault::RootRowLock, .clearMin = 1.5,
        .clearMax = 4})},
    {"clear_marker_table_lock_bounded", Cl({.clearFault = ClearFault::MarkerTableLock, .clearMin = 1.5,
        .clearMax = 4})},
    // ---- #208 exact session bounds ----
    // A writer lease whose session differs at hand-over is refused before any evidence lock.
    {"grant_row_wait_mismatch_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::RowWait}},
    {"grant_metadata_wait_mismatch_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::MetadataWait}},
    {"grant_role_inactive_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::Role}},
    {"grant_not_strict_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::Strict}},
    {"grant_wrong_schema_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::Schema}},
    {"grant_wrong_principal_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::Principal}},
    // The writer's own role is active and privileged, but the settings name another real role: only the role
    // attestation refuses it (the compensating-guard control for the role check).
    {"grant_other_role_expected_at_start", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::OtherRole}},
    {"grant_pool_reset_before_handoff", {.grantStatus = G::Refused, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantStart = Drift::PoolReset}},
    // A writer lease whose session drifts after the items and journal are staged: nothing commits.
    {"grant_row_wait_drift_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::RowWait}},
    {"grant_metadata_wait_drift_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::MetadataWait}},
    {"grant_role_drift_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::Role}},
    {"grant_strict_drift_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::Strict}},
    {"grant_schema_drift_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::Schema}},
    // A pool reset rolls the staged work back and restores autocommit: a bare COMMIT would then succeed on nothing.
    {"grant_pool_reset_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::PoolReset}},
    {"grant_principal_change_before_commit", {.grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0",
        .verifiedAbsent = true, .grantDrift = Drift::Principal}},
    // A marker lease whose session drifts after its INSERT: Unconfirmed, no marker.
    {"marker_row_wait_drift_before_commit", {.maxSeconds = 30, .recordDrift = Drift::RowWait}},
    {"marker_metadata_wait_drift_before_commit", {.maxSeconds = 30, .recordDrift = Drift::MetadataWait}},
    {"marker_role_drift_before_commit", {.maxSeconds = 30, .recordDrift = Drift::Role}},
    {"marker_strict_drift_before_commit", {.maxSeconds = 30, .recordDrift = Drift::Strict}},
    {"marker_pool_reset_before_commit", {.maxSeconds = 30, .recordDrift = Drift::PoolReset}},
    {"marker_operator_drift_before_commit", {.maxSeconds = 30, .operatorDrift = true}},
    // A clearance lease whose session drifts after all its writes: Unconfirmed, held; a fresh lease then clears.
    {"clear_row_wait_drift_before_commit", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMax = 30, .clearDrift = Drift::RowWait})},
    {"clear_metadata_wait_drift_before_commit", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMax = 30, .clearDrift = Drift::MetadataWait})},
    {"clear_role_drift_before_commit", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMax = 30, .clearDrift = Drift::Role})},
    {"clear_strict_drift_before_commit", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMax = 30, .clearDrift = Drift::Strict})},
    {"clear_pool_reset_before_commit", Cl({.clear = Clear::ThenFresh, .clearSecond = CS::ClearedDurably,
        .released = true, .clearMax = 30, .clearDrift = Drift::PoolReset})},
    // ---- Child-attempt negative control (CS01 #68 7440166192) ----
    {"marker_child_attempt_by_writer", {.childByWriter = true}},
    {"clear_child_attempt_present", Cl({.beforeClear = Tamper::ChildAttempt})},
    // CHARACTERIZATION (documented as outside the assurance): a journal the writer principal forged after a
    // not-applied grant records a marker, and the clearance then releases the root.
    {"writer_forged_journal_clears", {.grant = Grant::AckLostNotApplied, .grantStatus = G::Unconfirmed,
        .durable = "0", .journal = "0|0", .after = After::WriterForgesSecond, .reviewed = {1},
        .expect = S::RecordedDurably, .markers = 1, .setupMode = "not_applied", .clear = Clear::Once,
        .clearExpect = CS::ClearedDurably, .released = true}},
    // ---- #213 negative controls (CS01 #80 7445056183) ----
    // DEFECT (current code): each case passes while the weakness is present. Under a boundary that implements #213,
    // each must instead refuse; JOURNAL_BOUNDARY_FIXTURES.md gives the expected outcome per case.
    // The operator role's table-wide marker INSERT, used directly: no Record proof, approval A never read.
    {"DEFECT_operator_raw_marker_clears", {.clear = Clear::Once, .clearExpect = CS::ClearedDurably, .released = true,
        .forge = Forge::OperatorMarker}},
    // The writer role's table-wide attempt and member INSERT, used directly to forge a recovery child; the legacy
    // verified-recovered route then releases the restart-granted root.
    {"DEFECT_writer_raw_child_clears_legacy", {.forge = Forge::WriterChildLegacy}},
    // Control: the same legacy request without the forged rows.
    {"legacy_child_claimed_but_absent_refused", {.forge = Forge::LegacyChildAbsent}},
    // The clearance role's table-wide audit UPDATE and key DELETE, used directly on a second root it has no request
    // or approval for, and committed.
    {"DEFECT_clearer_releases_other_root", {.forge = Forge::ClearerOtherRoot}},
    // Effective grants and the locking-read privilege rule each role depends on.
    {"effective_grants_and_lock_privileges", {.forge = Forge::Grants}},
    // ---- CS01 #80 7445324883 / #68 7445324052 ----
    // Every role x custody table x lock mode, with and without LOCK TABLES, and a dedicated gate column as the
    // least-privilege exclusive gate.
    {"gate_privilege_matrix_and_candidate_gate", {.forge = Forge::GateMatrix}},
    // The marker and clearance sources read and spend their approvals while the lease holds the store gate.
    {"DEFECT_approval_spent_under_store_gate", Cl({.clearExpect = CS::ClearedDurably, .released = true,
        .gateProbe = true})},
    // Equipment changes after the review; the source serves the changed inventory under the same approval C.
    {"DEFECT_approval_not_bound_to_expected_inventory", Cl({.beforeClear = Tamper::AlterOtherEquipment,
        .clearExpect = CS::ClearedDurably, .released = true, .reviewFollowsDb = true})},
    // Control: the same change with the approved review refuses.
    {"clear_other_equipment_altered_refused", Cl({.beforeClear = Tamper::AlterOtherEquipment})},
    // ---- #220 gateway, test-only child (CS01 #80 7445532774) ----
    // RestartRecoveryGateway on the exact native transports and real role logins. The authority is a deterministic
    // HARNESS fake: it spends the same one-use approval rows, but its "signature" is a public hash, not authentication.
    {"gateway_records_then_clears", {.markers = 1, .clear = Clear::Once, .released = true, .gateway = Gateway::Exact,
        .gatewayClear = GR::ClearedDurably}},
    // The operator inserts the marker with its own login (as DEFECT_operator_raw_marker_clears); nothing is published.
    {"gateway_raw_operator_marker_refused", {.markers = 1, .clear = Clear::Once, .gateway = Gateway::RawMarker}},
    // A database administrator changes the recorded marker after the authority published it.
    {"gateway_marker_substituted_unconfirmed", {.markers = 1, .clear = Clear::Once,
        .beforeClear = Tamper::MarkerOperatorChanged, .gateway = Gateway::Plain, .gatewayClear = GR::Unconfirmed}},
    // Equipment changes after the review; the signed review still expects the old durability.
    {"gateway_equipment_changed_unconfirmed", {.markers = 1, .clear = Clear::Once,
        .beforeClear = Tamper::AlterOtherEquipment, .gateway = Gateway::Plain, .gatewayClear = GR::Unconfirmed}},
    // The review handed to the gateway differs from the bytes the authority signed.
    {"gateway_review_altered_after_signing_refused", {.markers = 1, .clear = Clear::Once,
        .gateway = Gateway::AlterAfterSigning}},
    // The writer forges the journal for a not-applied grant (as writer_forged_journal_clears); the authority's
    // witness is for the materialization the grant transaction intended, {0, 1}.
    {"gateway_writer_forged_journal_unconfirmed", {.grant = Grant::AckLostNotApplied,
        .grantStatus = G::Unconfirmed, .durable = "0", .journal = "0|0", .after = After::WriterForgesSecond,
        .reviewed = {1}, .setupMode = "not_applied", .gateway = Gateway::Plain, .gatewayRecord = GR::Unconfirmed}},
    // Consistently signed proofs for another root and from an unauthorized issuer, then a genuine record.
    {"gateway_binding_faults_refused", {.markers = 1, .gateway = Gateway::BindingFaults}},
    // ---- #222 child (CS01 #80 7445532774) ----
    // Same-object, aliased-lease and simultaneous Runs: one owner, one Spend.
    {"gateway_concurrent_single_owner", {.markers = 1, .gateway = Gateway::Concurrent}},
    // The clearance commits but its acknowledgement is lost: empty active keys, independent disposition pending.
    {"gateway_clear_ack_lost_applied_status_boot", {.markers = 1, .clear = Clear::Once, .released = true,
        .clearMode = "applied", .gateway = Gateway::AckLost, .gatewayClear = GR::Unconfirmed}},
    // The clearance's COMMIT never reaches the server; a fresh session with approval D then clears.
    {"gateway_clear_ack_lost_not_applied_status_boot", {.markers = 1, .clear = Clear::Once, .released = true,
        .clearMode = "not_applied", .gateway = Gateway::AckLost, .gatewayClear = GR::Unconfirmed}},
    // The marker commits but the authority cannot prove the execution terminated: nothing is published.
    {"gateway_record_termination_unproven_status", {.markers = 1, .clear = Clear::Once,
        .gateway = Gateway::TerminationUnproven, .gatewayRecord = GR::Unconfirmed}},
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

// Waits until the server has ended a closed lease's thread.
bool LeaseGone(unsigned long thread)
{
    std::string left;
    for (int i = 0; i < 40 && left != "0"; ++i)
    {
        if (i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        left = Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " + std::to_string(thread));
    }
    return left == "0";
}

// #208: applies a drift on a lease's own connection, between its statements.
bool ApplyDrift(MYSQL* handle, Drift drift)
{
    if (!handle)
        return false;
    switch (drift)
    {
        case Drift::None: return true;
        case Drift::RowWait: return !mysql_query(handle, "SET SESSION innodb_lock_wait_timeout = 5");
        case Drift::MetadataWait: return !mysql_query(handle, "SET SESSION lock_wait_timeout = 5");
        case Drift::Role: return !mysql_query(handle, "SET ROLE NONE");
        case Drift::Strict: return !mysql_query(handle, "SET SESSION sql_mode = ''");
        case Drift::Schema: return !mysql_query(handle, "USE acore_characters");
        case Drift::PoolReset: return !mysql_reset_connection(handle);
        case Drift::Principal:
            return !mysql_change_user(handle, "acore_world", worldPassword.c_str(), Characters.c_str());
        case Drift::OtherRole: return false;   // a start-only variant: the settings name another role
    }
    return false;
}

// The same setting, already different when the lease is handed over.
std::string StartStatement(Drift drift)
{
    switch (drift)
    {
        case Drift::RowWait: return "SET SESSION innodb_lock_wait_timeout = 3";
        case Drift::MetadataWait: return "SET SESSION lock_wait_timeout = 3";
        case Drift::Role: return "SET ROLE NONE";
        case Drift::Strict: return "SET SESSION sql_mode = ''";
        case Drift::Schema: return "USE acore_characters";
        default: return {};
    }
}

// The recovery (child) attempt the exact Writer records under the root, and its replay for the clearance case.
std::string const ChildFixture = "1,2,2,1,1,500,11,12,13,14,16,0,1,1,3|101,102,103";

std::string ChildRows()
{
    return Scalar("SELECT CONCAT_WS('|', (SELECT CONCAT_WS(',', generation, ordinal, kind, root_generation, "
        "root_ordinal, owner_guid, owner_incarnation, session_incarnation, operation_ticket, stamp_session, "
        "stamp_revision, receipt_slot, receipt_serial, save_sequence, item_count) FROM pb59_custody_attempt WHERE "
        "kind = 2), (SELECT GROUP_CONCAT(item_guid ORDER BY `position`) FROM pb59_custody_member WHERE ordinal = 2))");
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
    for (auto const& digest : {ApprovalA, ApprovalB, ApprovalC, ApprovalD})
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

bool HeaderTrigger(std::string const& body)
{
    return Admin().Raw("CREATE TRIGGER " + C + "pb59_test_header_alter BEFORE INSERT ON " + C +
        "pb59_custody_grant_write_set FOR EACH ROW BEGIN " + body + " END");
}

bool MemberTrigger(std::string const& body)
{
    return Admin().Raw("CREATE TRIGGER " + C + "pb59_test_member_alter BEFORE INSERT ON " + C +
        "pb59_custody_grant_write_member FOR EACH ROW BEGIN " + body + " END");
}

// As root, before the grant runs.
bool PrepareGrantFault(Grant fault)
{
    switch (fault)
    {
        case Grant::JournalPreseeded:
            return Admin().Raw("INSERT INTO " + C + "pb59_custody_grant_write_set VALUES (7, 1, 1, 1, "
                "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(Fill(0x11)) + ", 1, 1, NULL)");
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
            return Admin().Raw("REVOKE INSERT ON " + C + "pb59_custody_grant_write_set FROM pb59_writer_role");
        case Grant::HeaderPlanTrigger:
            return HeaderTrigger("SET NEW.plan_serial = NEW.plan_serial + 1;");
        case Grant::HeaderEpochTrigger:
            return HeaderTrigger("SET NEW.restore_epoch = UNHEX(REPEAT('EE', 16));");
        case Grant::HeaderCountTrigger:
            return HeaderTrigger("SET NEW.selected_count = NEW.selected_count + 1;");
        case Grant::MemberMovedTrigger:
            return MemberTrigger("IF NEW.`position` = 1 THEN SET NEW.`position` = 7; END IF;");
        case Grant::MemberGuidTrigger:
            return MemberTrigger("IF NEW.`position` = 1 THEN SET NEW.item_guid = NEW.item_guid + 1000; END IF;");
        case Grant::ExtraMemberTrigger:
            // The trigger runs as its definer (root): the writer itself has no second member to insert.
            return Admin().Raw("CREATE TRIGGER " + C + "pb59_test_extra_member AFTER INSERT ON " + C +
                "pb59_custody_grant_write_set FOR EACH ROW INSERT INTO " + C + "pb59_custody_grant_write_member "
                "VALUES (NEW.installation_id, NEW.realm_id, NEW.generation, NEW.ordinal, 9, 999999, 0x00)");
        case Grant::NoPayloadRead:
            return Admin().Raw("REVOKE SELECT (payload) ON " + C + "pb59_custody_grant_write_member "
                "FROM pb59_writer_role");
        case Grant::NoPlanRead:
            return Admin().Raw("REVOKE SELECT (plan_serial) ON " + C + "pb59_custody_grant_write_set "
                "FROM pb59_writer_role");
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
        "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(JournalDigest({1})) + ", 2, 1, " +
        std::to_string(PlanSerial) + ")";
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

// As root, before the record or clear process starts.
bool ApplyTamper(Scenario const& s, Tamper tamper)
{
    std::string const set = C + "pb59_custody_grant_write_set", marker = C + "pb59_custody_restart_marker";
    auto remove = [](std::uint32_t guid) {
        return Admin().Raw("DELETE FROM " + K + "character_inventory WHERE item = " + std::to_string(guid)) &&
            Admin().Raw("DELETE FROM " + K + "item_instance WHERE guid = " + std::to_string(guid));
    };
    std::string const instance = "INSERT INTO " + K + "item_instance (guid, itemEntry, owner_guid, creatorGuid, "
        "giftCreatorGuid, count, duration, charges, flags, enchantments, randomPropertyId, durability, playedTime, "
        "text) VALUES ";
    std::string const link = "INSERT INTO " + K + "character_inventory (guid, bag, slot, item) VALUES ";
    switch (tamper)
    {
        case Tamper::None: return true;
        case Tamper::DeleteSelected: return remove(778);
        case Tamper::DeleteOriginal: return remove(103);
        case Tamper::DeleteOtherEquipment: return remove(104);
        case Tamper::AlterSelected:
            return Admin().Raw("UPDATE " + K + "item_instance SET durability = durability - 1 WHERE guid = 777");
        case Tamper::MailSelected:
            return Admin().Raw("DELETE FROM " + K + "character_inventory WHERE item = 777") &&
                Admin().Raw("INSERT INTO " + K + "mail_items (mail_id, item_guid, receiver) VALUES (1, 777, 500)");
        case Tamper::AuctionSelected:
            return Admin().Raw("DELETE FROM " + K + "character_inventory WHERE item = 777") &&
                Admin().Raw("INSERT INTO " + K + "auctionhouse (id, houseid, itemguid, itemowner) VALUES "
                    "(1, 7, 777, 500)");
        case Tamper::GiftSelected:
            return Admin().Raw("INSERT INTO " + K + "character_gifts (guid, item_guid, entry, flags) VALUES "
                "(500, 777, 2589, 0)");
        case Tamper::ForeignUnselected:
            return Admin().Raw(instance + GrantItemValues(1)) &&
                Admin().Raw(link + "(500, 0, " + std::to_string(slotBase + 1) + ", 778)");
        case Tamper::OrphanUnselected:
            return Admin().Raw(instance + GrantItemValues(1));
        case Tamper::OtherOwnerUnselected:
            return Admin().Raw(instance + "(778, 2589, 900, 0, 0, 1, 0, '0 0 0 0 0 ', 1, '" + GrantEnchants +
                    "', -7, 41, 3, '')") &&
                Admin().Raw(link + "(900, 0, " + std::to_string(slotBase + 1) + ", 778)");
        case Tamper::LegacyJournal:
            // A complete, self-consistent format-1 journal for the same rows: it carries no plan authority.
            return Admin().Raw("UPDATE " + set + " SET format_version = 1, plan_serial = NULL, selection_digest = " +
                Hex(JournalDigest(s.reviewed, Root, Scope().epoch, LegacyGrantJournalFormat)));
        case Tamper::PlanChanged:
            return Admin().Raw("UPDATE " + set + " SET plan_serial = " + std::to_string(PlanSerial + 1));
        case Tamper::PlanChangedRedigested:
            return Admin().Raw("UPDATE " + set + " SET plan_serial = " + std::to_string(PlanSerial + 1) +
                ", selection_digest = " + Hex(JournalDigest(s.reviewed, Root, Scope().epoch, GrantJournalFormat,
                    PlanSerial + 1)));
        case Tamper::PlanNull:
            return Admin().Raw("UPDATE " + set + " SET plan_serial = NULL");
        case Tamper::MarkerOperatorChanged:
            return Admin().Raw("UPDATE " + marker + " SET operator_id = 'pb59_other_operator@localhost'");
        case Tamper::MarkerApprovalChanged:
            return Admin().Raw("UPDATE " + marker + " SET review_digest = " + Hex(Fill(0xE5)));
        case Tamper::MarkerSelectionChanged:
            return Admin().Raw("UPDATE " + marker + " SET selection_digest = " + Hex(JournalDigest({0})));
        case Tamper::MarkerDeleted:
            return Admin().Raw("DELETE FROM " + marker);
        case Tamper::AlterOtherEquipment:
            return Admin().Raw("UPDATE " + K + "item_instance SET durability = 55 WHERE guid = 104");
        case Tamper::ChildAttempt:
            // A root replay of exactly the rows the Writer records in marker_child_attempt_by_writer.
            return Admin().Raw("INSERT INTO " + C + "pb59_custody_attempt (installation_id, realm_id, generation, "
                    "ordinal, kind, root_generation, root_ordinal, owner_guid, owner_incarnation, session_incarnation, "
                    "operation_ticket, stamp_session, stamp_revision, receipt_slot, receipt_serial, save_sequence, "
                    "item_count) VALUES (7, 1, 1, 2, 2, 1, 1, 500, 11, 12, 13, 14, 16, 0, 1, 1, 3)") &&
                Admin().Raw("INSERT INTO " + C + "pb59_custody_member (installation_id, realm_id, generation, "
                    "ordinal, `position`, item_guid) VALUES (7, 1, 1, 2, 0, 101), (7, 1, 1, 2, 1, 102), "
                    "(7, 1, 1, 2, 2, 103)") && ChildRows() == ChildFixture;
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

    // #208: every writer lease is handed over with both positive bounds, which its settings name and it verifies.
    grantSessionSetup = {"SET SESSION lock_wait_timeout = " + std::to_string(Bound),
        "SET SESSION innodb_lock_wait_timeout = " + std::to_string(Bound)};
    grantSettings = MySqlCustodySessionSettings{Custody, Characters,
        s.grantStart == Drift::Principal ? "pb59_other_writer@localhost" : WriterId,
        s.grantStart == Drift::OtherRole ? RoleId : WriterRoleId, Bound, Bound};
    if (auto const statement = StartStatement(s.grantStart); !statement.empty())
        grantSessionSetup.push_back(statement);
    grantResetAfterSetup = s.grantStart == Drift::PoolReset;
    if (s.grant == Grant::HandedInTransaction)
    {
        grantSessionSetup.push_back("START TRANSACTION");
        grantSessionSetup.push_back("INSERT INTO " + K + "item_instance (guid, itemEntry, owner_guid, enchantments) "
            "VALUES (779, 1, 900, '')");
    }
    std::unique_ptr<MySqlSession> holder;
    bool const locked = s.grant == Grant::JournalMetadataLock || s.grant == Grant::JournalRowLock;
    if (locked)
    {
        holder = std::make_unique<MySqlSession>(socketPath, Custody, Expected());
        if (s.grant == Grant::JournalMetadataLock)
            Check("holder_locks_journal_table", holder->Raw("LOCK TABLES pb59_custody_grant_write_set WRITE"));
        else
            // foreign_key_checks = 0 in the holder only: otherwise its insert also share-locks the parent seal row,
            // and the writer would wait at its seal read instead of at the journal INSERT.
            Check("holder_inserts_uncommitted_header", holder->Raw("SET SESSION foreign_key_checks = 0") &&
                holder->Raw("START TRANSACTION") &&
                holder->Raw("INSERT INTO pb59_custody_grant_write_set VALUES (7, 1, 1, 1, "
                    "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " + Hex(Fill(0x11)) +
                    ", 1, 1, NULL)"));
    }
    {
        bool const viaProxy = std::string(s.setupMode) != "none";
        std::string const saved = grantSocket;
        if (!viaProxy)
            grantSocket = socketPath;
        Faults faults;
        if (s.grantDrift != Drift::None)
            faults.beforeCommit = [&s] {
                Check("grant_session_drifted_before_commit", ApplyDrift(grantHandle, s.grantDrift));
            };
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
    Check("grant_lease_closed", LeaseGone(grantThread));
    if (s.childByWriter)
    {
        // A recovery (child) attempt under the root, by the exact custody Writer that wrote the root.
        RecoveryEvidence evidence{Root, ItemWriteEvidence{500, 11, 12, 13, 14, 16, Originals}, 0, 1, 1};
        auto child = writer.ReserveRecoveryAttempt(Root);
        Check("child_attempt_by_exact_writer", child &&
            writer.InsertRecovery(std::move(*child), evidence).status == WriteStatus::InsertedDurably);
        std::string const rows = ChildRows();
        Check("child_rows_match_replayed_fixture", rows == ChildFixture, rows);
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
        Check("stored_digest_matches_independent_format2", digest == Hex(JournalDigest(positions)).substr(2), digest);
        std::string const plan = Scalar("SELECT CONCAT(format_version, '|', plan_serial) FROM "
            "pb59_custody_grant_write_set");
        Check("stored_format2_with_authenticated_plan", plan == "2|" + std::to_string(PlanSerial), plan);
    }
    Check("after_commit", ApplyAfter(s.after));
    if (s.approvalConsumed)
        Check("approval_a_consumed", Admin().Raw("UPDATE " + C + "pb59_test_restart_approval SET consumed = 1 "
            "WHERE approval_digest = " + Hex(ApprovalA)));
    if (s.revokeMarkerInsert)
        Check("role_marker_insert_revoked", Admin().Raw("REVOKE INSERT ON " + C + "pb59_custody_restart_marker "
            "FROM pb59_restart_role"));
    for (auto const& trigger : {C + "pb59_test_member_fail", K + "pb59_test_item_alter",
             C + "pb59_test_payload_alter", C + "pb59_test_header_alter", C + "pb59_test_member_alter",
             C + "pb59_test_extra_member"})
        Check("fixture_trigger_dropped", Admin().Raw("DROP TRIGGER IF EXISTS " + trigger));
}

// ---- record ----------------------------------------------------------------------------------------------------

AllocatorIncarnation LeaseAllocator()
{
    AllocatorIncarnation lease{};
    lease.fill(0x6E);    // the live operator lease has its own identity, distinct from the seal allocator
    return lease;
}

// The server's errno for a statement, including one that fails while its rows are fetched (a row-lock wait on a
// SELECT), which Try reports only as 1.
unsigned Errno(MySqlSession& session, std::string const& sql)
{
    MYSQL* handle = session.Handle();
    if (!handle)
        return 2006;
    if (mysql_real_query(handle, sql.data(), sql.size()))
        return mysql_errno(handle);
    if (MYSQL_RES* result = mysql_store_result(handle))
        mysql_free_result(result);
    return mysql_errno(handle);
}

// What the store gate looked like when a source was about to spend its approval: the lease's own exclusive locks on
// the store row, and a writer's exclusive read and admission read (FOR SHARE NOWAIT) from another session.
struct GateAtSpend
{
    bool probed = false;
    std::string held;
    unsigned update = 0, nowait = 0;
};
GateAtSpend gateAtSpend;

void ProbeGate(unsigned long connection)
{
    gateAtSpend.probed = true;
    gateAtSpend.held = Scalar("SELECT COUNT(*) FROM performance_schema.data_locks l JOIN performance_schema.threads t "
        "USING (THREAD_ID) WHERE t.PROCESSLIST_ID = " + std::to_string(connection) + " AND l.OBJECT_SCHEMA = "
        "'acore_pb59_custody' AND l.OBJECT_NAME = 'pb59_custody_store' AND l.LOCK_TYPE = 'RECORD' AND "
        "l.LOCK_MODE LIKE 'X%'");
    MySqlSession writer(socketPath, Custody, Expected(), account, password);
    bool const bounded = writer.Raw("SET SESSION innodb_lock_wait_timeout = 1");
    gateAtSpend.update = bounded ? Errno(writer, "SELECT last_generation FROM pb59_custody_store FOR UPDATE") : 1;
    gateAtSpend.nowait = Errno(writer, "SELECT last_generation FROM pb59_custody_store FOR SHARE NOWAIT");
}

void CheckGateAtSpend(std::string const& name)
{
    std::string const detail = "held=" + gateAtSpend.held + " writer_update=" + std::to_string(gateAtSpend.update) +
        " writer_nowait=" + std::to_string(gateAtSpend.nowait);
    Check("DEFECT_" + name + "_approval_spent_under_store_gate", gateAtSpend.probed && gateAtSpend.held != "0" &&
        gateAtSpend.held != "<error>" && gateAtSpend.update == 1205 && gateAtSpend.nowait == 3572, detail);
    gateAtSpend = {};
}

// Consumes a one-use approval on its own root connection, independently of any lease transaction.
bool ConsumeApproval(ClearanceDigest const& approval)
{
    MySqlSession source(socketPath, Custody, Expected());
    return source.Raw("UPDATE pb59_test_restart_approval SET consumed = 1 WHERE approval_digest = " + Hex(approval) +
        " AND consumed = 0") && mysql_affected_rows(source.Handle()) == 1;
}

// The fixture review both sources serve: the original binding, the old seal, the plan and the reviewed inventory.
ReviewedRestartGrant FixtureReview(Scenario const& s, RestartGrantMarkerRequest const& request,
    std::string const& operatorId)
{
    ReviewedRestartGrant review;
    review.binding = InventoryReviewBinding{request.scope, request.root, ReviewedItemWrite::Capture(Original()),
        std::nullopt, operatorId, Resolution::VerifiedRecovered, request.approval};
    review.sealAllocator = Allocator();
    review.sealedCandidates = {Candidates.begin(), Candidates.end()};
    review.planSerial = PlanSerial;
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

bool LeaseLive(MySqlSession& root, ClearanceTransaction const& transaction, std::string const& account)
{
    auto const live = root.Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " +
        std::to_string(transaction.connection) + " AND USER = '" + account + "'");
    return live && *live == "1";
}

// Whether the lease's open transaction has modified at least `rows` rows. InnoDB refreshes its INFORMATION_SCHEMA
// transaction cache at most every 100 ms, hence the wait.
bool RowsModified(MySqlSession& root, ClearanceTransaction const& lease, std::uint64_t rows)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    auto const modified = root.Scalar("SELECT trx_rows_modified FROM information_schema.INNODB_TRX WHERE "
        "trx_mysql_thread_id = " + std::to_string(lease.connection));
    return modified && std::strtoull(modified->c_str(), nullptr, 10) >= rows;
}

// HARNESS review source for the marker. It owns its root connection, so two can run at once.
struct Source
{
    Scenario const& s;
    ClearanceTransaction lease;
    std::size_t calls = 0;
    bool killed = false, reviewServed = false, drifted = false, driftApplied = false;
    std::shared_ptr<MySqlSession> root = std::make_shared<MySqlSession>(socketPath, Custody, Expected());

    // #208: once the lease's transaction has written the marker row, drift its session (or report another operator).
    void DriftAfterInsert() noexcept
    {
        if (drifted || (s.recordDrift == Drift::None && !s.operatorDrift) || !RowsModified(*root, lease, 1))
            return;
        drifted = true;
        driftApplied = s.recordDrift == Drift::None || ApplyDrift(leaseHandle, s.recordDrift);
    }

    bool LeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        ++calls;
        if (transaction != lease || scope != Scope())
            return false;
        if (s.during == During::LeaseRevoked && calls > 6)
            return false;
        if (s.during == During::ConnectionKilled && calls == 6 && !killed)
            killed = root->Raw("KILL CONNECTION " + std::to_string(lease.connection));
        // A killed lease, and the session faults, deliberately get past the source: the transport must refuse alone.
        if (killed || s.session != Session::Exact)
            return true;
        return LeaseLive(*root, transaction, OperatorAccount);
    }

    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != lease)
            return std::nullopt;
        // The marker core reads the operator again right after its INSERT, before the commit.
        if (reviewServed)
            DriftAfterInsert();
        if (s.operatorDrift && drifted)
            return std::string_view("pb59_other_operator@localhost");
        return std::string_view(OperatorId);
    }

    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& transaction,
        RestartGrantMarkerRequest const& request)
    {
        if (transaction != lease)
            return std::nullopt;
        if (s.gateProbe)
            ProbeGate(lease.connection);
        if (!ConsumeApproval(request.approval))
            return std::nullopt;
        reviewServed = true;
        return FixtureReview(s, request, OperatorId);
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
    leaseHandle = mysql;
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
        s.session == Session::LeaseIdMismatch ? thread + 1000 : thread, 1}, MySqlCustodySessionSettings{Custody,
        s.session == Session::SameSchemas ? Custody : Characters,
        s.session == Session::OtherPrincipalExpected ? ClearerId : OperatorId,
        s.session == Session::OtherRoleExpected ? ClearRoleId : RoleId, Bound, Bound}};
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
    Check("lease_closed_after_record", LeaseGone(thread));
    if (s.recordDrift != Drift::None || s.operatorDrift)
        Check("lease_drifted_after_marker_insert", source.drifted && source.driftApplied);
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

ClearanceStatus ExistingClearance(Resolution resolution, GrantDisposition disposition, bool grantRows,
    std::optional<ClearanceRecovery> recovery = std::nullopt)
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
    ClearanceRequest request{Scope(), Root, Original(), recovery, "operator-1", resolution, Fill(0xEE)};
    WholeInventoryClearance<ClearTransport> clearance(transport, Scope());
    return clearance.Clear(request);
}

// Row counts and an order-independent hash of every column of every inventory, mail, auction and gift row.
std::string InventoryFingerprint()
{
    auto rows = [](std::string const& table, std::string const& columns) {
        return "(SELECT CONCAT(COUNT(*), ':', COALESCE(HEX(BIT_XOR(CAST(CONV(LEFT(SHA2(CONCAT_WS(',', " + columns +
            "), 256), 16), 16, 10) AS UNSIGNED))), '0')) FROM " + K + table + ")";
    };
    return Scalar("SELECT CONCAT_WS('|', " +
        rows("character_inventory", "guid, bag, slot, item") + ", " +
        rows("item_instance", "guid, itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, charges, "
            "flags, enchantments, randomPropertyId, durability, playedTime, text") + ", " +
        rows("mail_items", "mail_id, item_guid, receiver") + ", " +
        rows("auctionhouse", "id, houseid, itemguid, itemowner") + ", " +
        rows("character_gifts", "guid, item_guid, entry, flags") + ")");
}

// The root's identity columns, its members, seal and candidates: everything but the clearance columns.
std::string CustodyFingerprint()
{
    return Scalar("SELECT CONCAT_WS('|', (SELECT CONCAT_WS(',', kind, owner_guid, owner_incarnation, "
        "session_incarnation, operation_ticket, stamp_session, stamp_revision, item_count) FROM "
        "pb59_custody_attempt WHERE generation = 1 AND ordinal = 1), (SELECT GROUP_CONCAT(item_guid ORDER BY "
        "`position`) FROM pb59_custody_member WHERE generation = 1 AND ordinal = 1), (SELECT COUNT(*) FROM "
        "pb59_custody_attempt), (SELECT COUNT(*) FROM pb59_custody_grant_set), (SELECT GROUP_CONCAT(item_guid "
        "ORDER BY item_guid) FROM pb59_custody_grant_candidate), (SELECT last_generation FROM pb59_custody_store))");
}

// The journal and marker rows, byte for byte.
std::string EvidenceFingerprint()
{
    return Scalar("SELECT CONCAT_WS('|', (SELECT CONCAT_WS(',', HEX(restore_epoch), HEX(allocator_incarnation), "
        "HEX(selection_digest), format_version, selected_count, COALESCE(plan_serial, 'NULL')) FROM "
        "pb59_custody_grant_write_set), (SELECT GROUP_CONCAT(CONCAT(`position`, ':', item_guid, ':', "
        "SHA2(payload, 256)) ORDER BY `position`) FROM pb59_custody_grant_write_member), (SELECT CONCAT_WS(',', "
        "HEX(seal_allocator), HEX(selection_digest), HEX(review_digest), operator_id, recorded_at) FROM "
        "pb59_custody_restart_marker))");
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

// Runs two attempts on separate threads after both are waiting on the store row a root holder locks, so they
// overlap for certain. Each thread only calls the entry point; every check runs on this thread afterwards.
template<class Attempt>
std::array<std::pair<int, double>, 2> Simultaneously(Attempt&& attempt)
{
    MySqlSession holder(socketPath, Custody, Expected());
    Check("holder_locks_store_row", holder.Raw("START TRANSACTION") &&
        holder.Raw("SELECT COUNT(*) FROM pb59_custody_store FOR UPDATE"));
    std::array<std::future<std::pair<int, double>>, 2> runs;
    for (std::size_t i = 0; i < runs.size(); ++i)
        runs[i] = std::async(std::launch::async, [&attempt, i] {
            mysql_thread_init();
            auto const start = std::chrono::steady_clock::now();
            int const status = attempt(i);
            double const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            mysql_thread_end();
            return std::pair{status, took};
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Check("holder_released", holder.Raw("ROLLBACK"));
    return {runs[0].get(), runs[1].get()};
}

// Simultaneous markers for the same root with approvals A and B.
void ConcurrentRecord(Scenario const& s)
{
    std::array<unsigned long, 2> threads{};
    std::array<MySqlCustodyConnection::Connection, 2> connections{MySqlCustodyConnection::Connection(nullptr),
        MySqlCustodyConnection::Connection(nullptr)};
    std::vector<MySqlRestartGrantMarkerSettings> settings;
    std::vector<std::unique_ptr<Source>> sources;
    for (std::size_t i = 0; i < 2; ++i)
    {
        connections[i] = OperatorConnection(s, socketPath, threads[i]);
        settings.push_back({Scope(), ClearanceTransaction{LeaseAllocator(), threads[i], 1},
            MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}});
        sources.push_back(std::make_unique<Source>(Source{s, settings.back().lease}));
    }
    std::array const approvals{ApprovalA, ApprovalB};
    auto const results = Simultaneously([&](std::size_t i) {
        return static_cast<int>(RecordMySqlRestartGrantMarker(std::move(connections[i]), settings[i], *sources[i],
            RestartGrantMarkerRequest{Scope(), Root, approvals[i]}));
    });
    int recorded = 0;
    for (std::size_t i = 0; i < 2; ++i)
    {
        auto const status = static_cast<S>(results[i].first);
        recorded += status == S::RecordedDurably;
        Emit("concurrent_marker_" + std::to_string(i), true, std::string(Name(status)) + " " +
            std::to_string(results[i].second) + "s served=" + std::to_string(sources[i]->reviewServed));
        Check("lease_closed_after_record", LeaseGone(threads[i]));
    }
    Check("exactly_one_concurrent_marker_recorded", recorded == 1, std::to_string(recorded));
}

void ForgePhase(Scenario const& s);
void GatewayRecord(Scenario const& s);
void GatewayClear(Scenario const& s);

void Record(Scenario const& s)
{
    if (s.forge != Forge::None)
    {
        ForgePhase(s);
        return;
    }
    if (s.gateway != Gateway::None)
    {
        GatewayRecord(s);
        return;
    }
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    PrivilegeChecks();
    Check("before_record", ApplyTamper(s, s.beforeRecord));
    std::string const before = InventoryFingerprint();
    if (s.concurrentRecord)
    {
        ConcurrentRecord(s);
        Verify(s, before);
        return;
    }
    bool const proxied = std::string(s.recordMode) != "none";
    auto const first = RecordOnce(s, proxied ? grantSocket : socketPath, ApprovalA);
    Check("status", first.status == s.expect, Name(first.status));
    if (s.gateProbe)
        CheckGateAtSpend("marker");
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
        fresh.recordDrift = Drift::None;
        fresh.operatorDrift = false;
        auto const again = RecordOnce(fresh, socketPath, ApprovalB);
        Check("fresh_session_fresh_approval_status", again.status == s.expectSecond, Name(again.status));
    }
    Emit("approvals_consumed_A_B_C", true, Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval"));
    Verify(s, before);
}


// ---- clear (#206) ----------------------------------------------------------------------------------------------

char const* Name(BootStatus status)
{
    return status == BootStatus::Ready ? "Ready" : status == BootStatus::Unresolved ? "Unresolved" : "Unconfirmed";
}

AllocatorIncarnation ClearLeaseAllocator()
{
    AllocatorIncarnation lease{};
    lease.fill(0x6F);
    return lease;
}

// The approval the fixture provider issued for the marker it recorded. After simultaneous markers the provider
// reconciles which of its two approvals won.
ClearanceDigest MarkerApprovalFor(Scenario const& s)
{
    if (s.concurrentRecord)
        return Scalar("SELECT HEX(review_digest) FROM pb59_custody_restart_marker") == Hex(ApprovalB).substr(2)
            ? ApprovalB : ApprovalA;
    return s.reattempt && s.expectSecond == S::RecordedDurably ? ApprovalB : ApprovalA;
}

bool SessionFault(ClearFault fault)
{
    switch (fault)
    {
        case ClearFault::ZeroRowBound: case ClearFault::RowWaitMismatch: case ClearFault::RoleNone:
        case ClearFault::MarkerPrincipal: case ClearFault::ReconnectOn: case ClearFault::InTransaction:
            return true;
        default:
            return false;
    }
}

// HARNESS clearance source: the lease check, the clearance operator, and a fixture review that states the marker
// this provider issued. Some faults make it serve forged or replayed reviews deliberately; the entry point must
// refuse them alone. The kill faults end the lease from here once the open transaction has modified rows.
struct ClearSource
{
    Scenario const& s;
    ClearanceTransaction lease;
    ClearanceDigest markerApproval;
    std::size_t calls = 0;
    bool killed = false, reviewServed = false, drifted = false, driftApplied = false;
    std::string killedAt{};
    std::shared_ptr<MySqlSession> root = std::make_shared<MySqlSession>(socketPath, Custody, Expected());

    std::string_view Operator() const noexcept
    {
        return s.clearFault == ClearFault::MarkerPrincipal ? OperatorId : ClearerId;
    }

    bool ClearanceLeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        ++calls;
        if (transaction != lease || scope != Scope())
            return false;
        if (s.clearFault == ClearFault::LeaseRevoked && reviewServed)
            return false;
        if (killed || SessionFault(s.clearFault))
            return true;
        return LeaseLive(*root, transaction, ClearerAccount);
    }

    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != lease)
            return std::nullopt;
        std::uint64_t const threshold = s.clearFault == ClearFault::KillAfterAudit ? 1
            : s.clearFault == ClearFault::KillAfterItems ? 4 : s.clearFault == ClearFault::KillBeforeCommit ? 5 : 0;
        if (s.clearDrift != Drift::None && !drifted && RowsModified(*root, lease, 5))
        {
            // #208: every clearance row is written; drift the lease's own session before its commit.
            drifted = true;
            driftApplied = ApplyDrift(leaseHandle, s.clearDrift);
        }
        if (threshold && !killed)
        {
            // InnoDB refreshes its INFORMATION_SCHEMA transaction cache at most every 100 ms.
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            auto const rows = root->Scalar("SELECT trx_rows_modified FROM information_schema.INNODB_TRX WHERE "
                "trx_mysql_thread_id = " + std::to_string(lease.connection));
            if (rows && std::strtoull(rows->c_str(), nullptr, 10) >= threshold)
            {
                killedAt = *rows;
                killed = root->Raw("KILL CONNECTION " + std::to_string(lease.connection));
            }
        }
        return Operator();
    }

    std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(
        ClearanceTransaction const& transaction, RestartGrantClearanceRequest const& request)
    {
        if (transaction != lease)
            return std::nullopt;
        if (s.gateProbe)
            ProbeGate(lease.connection);
        // A defective provider serving the marker's own approval again skips its one-use check here.
        if (s.clearFault != ClearFault::SameApprovalAsMarker && !ConsumeApproval(request.approval))
            return std::nullopt;
        reviewServed = true;
        ReviewedRestartGrantClearance review{FixtureReview(s, {request.scope, request.root, request.approval},
            std::string(Operator())), {Scope(), Root, Allocator(), JournalDigest(s.reviewed), markerApproval,
            OperatorId}};
        switch (s.clearFault)
        {
            case ClearFault::ForgedMarkerApproval: review.marker.markerApproval = Fill(0xF6); break;
            case ClearFault::ForgedMarkerOperator: review.marker.operatorId = "pb59_other_operator@localhost"; break;
            case ClearFault::ReviewOperatorMismatch: review.inventory.binding.operatorId = OperatorId; break;
            case ClearFault::ForgedPlan: review.inventory.planSerial = PlanSerial + 1; break;
            case ClearFault::ForgedSelection:
                review.inventory.selectionDigest = review.marker.selectionDigest = JournalDigest({0});
                break;
            default: break;
        }
        if (s.reviewFollowsDb)
            for (auto& instance : review.inventory.expectedInventory.instances)
                if (instance.guid == 104)
                    instance.durability = 55;   // what the DB now holds, not what approval C's review saw
        return review;
    }
};

static_assert(MySqlRestartGrantClearanceSource<ClearSource>);

MySqlCustodyConnection::Connection ClearerConnection(Scenario const& s, std::string const& socket,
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
    bool const marker = s.clearFault == ClearFault::MarkerPrincipal;
    std::string const user = marker ? OperatorAccount : ClearerAccount;
    std::string const secret = marker ? operatorPassword : clearerPassword;
    if (!mysql_real_connect(mysql, nullptr, user.c_str(), secret.c_str(), Custody.c_str(), 0, socket.c_str(), 0))
    {
        Check("clearer_connection", false, std::to_string(mysql_errno(mysql)));
        mysql_close(mysql);
        return MySqlCustodyConnection::Connection(nullptr);
    }
    thread = mysql_thread_id(mysql);
    bool const reconnect = s.clearFault == ClearFault::ReconnectOn;
    mysql_options(mysql, MYSQL_OPT_RECONNECT, &reconnect);
    unsigned const rowWait = s.clearFault == ClearFault::RowWaitMismatch ? Bound + 2 : Bound;
    std::vector<std::string> setup{"SET SESSION lock_wait_timeout = " + std::to_string(Bound),
        "SET SESSION innodb_lock_wait_timeout = " + std::to_string(rowWait)};
    if (s.clearFault == ClearFault::RoleNone)
        setup.push_back("SET ROLE NONE");
    if (s.clearFault == ClearFault::InTransaction)
        setup.push_back("START TRANSACTION");
    for (auto const& statement : setup)
        if (mysql_query(mysql, statement.c_str()))
            Check("clearer_session_setup", false, statement + " " + std::to_string(mysql_errno(mysql)));
    leaseHandle = mysql;
    return MySqlCustodyConnection::Connection(mysql);
}

MySqlRestartGrantClearanceSettings ClearSettings(Scenario const& s, unsigned long thread)
{
    bool const marker = s.clearFault == ClearFault::MarkerPrincipal;
    return {Scope(), ClearanceTransaction{ClearLeaseAllocator(), thread, 1}, MySqlCustodySessionSettings{Custody,
        Characters, marker ? OperatorId : ClearerId, marker ? RoleId : ClearRoleId, Bound,
        s.clearFault == ClearFault::ZeroRowBound ? 0u : Bound}};
}

struct ClearAttempted
{
    CS status;
    double seconds;
    bool reviewServed;
    std::string killedAt{};
};

ClearAttempted ClearOnce(Scenario const& s, std::string const& socket, ClearanceDigest approval,
    ClearanceDigest markerApproval)
{
    unsigned long thread = 0;
    auto connection = ClearerConnection(s, socket, thread);
    auto settings = ClearSettings(s, thread);
    ClearSource source{s, settings.lease, markerApproval};

    std::unique_ptr<MySqlSession> holder;
    bool const tableLock = s.clearFault == ClearFault::MarkerTableLock;
    if (tableLock || s.clearFault == ClearFault::MarkerRowLock || s.clearFault == ClearFault::RootRowLock)
    {
        holder = std::make_unique<MySqlSession>(socketPath, Custody, Expected());
        if (tableLock)
            Check("holder_locks_marker_table", holder->Raw("LOCK TABLES pb59_custody_restart_marker WRITE"));
        else
            Check("holder_locks_row", holder->Raw("START TRANSACTION") && holder->Raw(
                s.clearFault == ClearFault::MarkerRowLock
                    ? "SELECT COUNT(*) FROM pb59_custody_restart_marker FOR UPDATE"
                    : "SELECT COUNT(*) FROM pb59_custody_attempt WHERE generation = 1 AND ordinal = 1 FOR UPDATE"));
    }
    auto const start = std::chrono::steady_clock::now();
    auto const status = ClearMySqlRestartGrant(std::move(connection), std::move(settings), source,
        RestartGrantClearanceRequest{Scope(), Root, approval});
    double const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (holder)
        Check("holder_released", holder->Raw(tableLock ? "UNLOCK TABLES" : "ROLLBACK"));
    Check("lease_closed_after_clear", LeaseGone(thread));
    if (s.clearDrift != Drift::None)
        Check("lease_drifted_after_clearance_writes", source.drifted && source.driftApplied);
    return {status, took, source.reviewServed, source.killedAt};
}

// Simultaneous clearances for the same root with approvals C and D, on separate leases.
void ConcurrentClear(Scenario const& s, ClearanceDigest markerApproval)
{
    std::array<unsigned long, 2> threads{};
    std::array<MySqlCustodyConnection::Connection, 2> connections{MySqlCustodyConnection::Connection(nullptr),
        MySqlCustodyConnection::Connection(nullptr)};
    std::vector<MySqlRestartGrantClearanceSettings> settings;
    std::vector<std::unique_ptr<ClearSource>> sources;
    for (std::size_t i = 0; i < 2; ++i)
    {
        connections[i] = ClearerConnection(s, socketPath, threads[i]);
        settings.push_back(ClearSettings(s, threads[i]));
        sources.push_back(std::make_unique<ClearSource>(ClearSource{s, settings.back().lease, markerApproval}));
    }
    std::array const approvals{ApprovalC, ApprovalD};
    auto const results = Simultaneously([&](std::size_t i) {
        return static_cast<int>(ClearMySqlRestartGrant(std::move(connections[i]), settings[i], *sources[i],
            RestartGrantClearanceRequest{Scope(), Root, approvals[i]}));
    });
    int cleared = 0;
    for (std::size_t i = 0; i < 2; ++i)
    {
        auto const status = static_cast<CS>(results[i].first);
        cleared += status == CS::ClearedDurably;
        Check("concurrent_clear_" + std::to_string(i) + "_cleared_or_unconfirmed", status != CS::Refused,
            std::string(Name(status)) + " " + std::to_string(results[i].second) + "s served=" +
            std::to_string(sources[i]->reviewServed));
        Check("lease_closed_after_clear", LeaseGone(threads[i]));
    }
    Check("exactly_one_concurrent_clearance_committed", cleared == 1, std::to_string(cleared));
}

void ClearPrivilegeChecks()
{
    auto denied = [](MySqlSession& session, std::string const& who, char const* name, std::string const& sql) {
        unsigned const error = Try(session, sql);
        Check(who + "_denied_" + name, error == 1142 || error == 1143, std::to_string(error));
    };
    std::string const set = C + "pb59_custody_grant_write_set", member = C + "pb59_custody_grant_write_member";
    std::string const marker = C + "pb59_custody_restart_marker", attempt = C + "pb59_custody_attempt";
    MySqlSession clr(socketPath, Custody, Expected(), ClearerAccount, clearerPassword);
    Check("clearer_connects", clr.Open());
    auto const role = clr.Scalar("SELECT CURRENT_ROLE()");
    Check("clearer_default_role_active", role && *role == ClearRoleId, role.value_or("<error>"));
    denied(clr, "clearer", "journal_insert", "INSERT INTO " + set + " (installation_id) VALUES (7)");
    denied(clr, "clearer", "journal_update", "UPDATE " + set + " SET selected_count = 1");
    denied(clr, "clearer", "journal_delete", "DELETE FROM " + set);
    denied(clr, "clearer", "member_insert", "INSERT INTO " + member + " (installation_id) VALUES (7)");
    denied(clr, "clearer", "member_update", "UPDATE " + member + " SET payload = 0x00");
    denied(clr, "clearer", "member_delete", "DELETE FROM " + member);
    denied(clr, "clearer", "marker_insert", "INSERT INTO " + marker + " (installation_id) VALUES (7)");
    denied(clr, "clearer", "marker_update", "UPDATE " + marker + " SET operator_id = 'x'");
    denied(clr, "clearer", "marker_delete", "DELETE FROM " + marker);
    denied(clr, "clearer", "root_identity_update", "UPDATE " + attempt + " SET owner_guid = 1");
    denied(clr, "clearer", "root_delete", "DELETE FROM " + attempt);
    denied(clr, "clearer", "root_insert", "INSERT INTO " + attempt + " (installation_id) VALUES (7)");
    denied(clr, "clearer", "store_update", "UPDATE " + C + "pb59_custody_store SET last_generation = 9");
    denied(clr, "clearer", "key_insert", "INSERT INTO " + C + "pb59_custody_active_item (installation_id) VALUES (7)");
    denied(clr, "clearer", "member_key_delete", "DELETE FROM " + C + "pb59_custody_member");
    denied(clr, "clearer", "write_inventory", "UPDATE " + K + "item_instance SET durability = 0");
    denied(clr, "clearer", "delete_inventory", "DELETE FROM " + K + "character_inventory");
    denied(clr, "clearer", "consume_approval", "UPDATE " + C + "pb59_test_restart_approval SET consumed = 1");
    // CHARACTERIZATION: table grants are not row-scoped. The clearance principal itself can release a root's keys
    // with a bare DELETE outside the entry point. Run inside a transaction and rolled back.
    bool const began = clr.Raw("START TRANSACTION");
    bool const deleted = began && clr.Raw("DELETE FROM " + C + "pb59_custody_active_item");
    auto const affected = deleted ? mysql_affected_rows(clr.Handle()) : 0;
    Check("clearer_bare_delete_rolled_back", began && clr.Raw("ROLLBACK"));
    Emit("clearer_can_release_keys_outside_entry_point_CHARACTERIZATION", true,
        std::string(deleted ? "deleted " : "denied ") + std::to_string(affected) + " rolled back");
    MySqlSession world(socketPath, Characters, Expected(), "acore_world", worldPassword);
    Check("world_connects", world.Open());
    denied(world, "world", "root_clear", "UPDATE " + attempt + " SET cleared_at = NOW(6)");
    denied(world, "world", "key_release", "DELETE FROM " + C + "pb59_custody_active_item");
}

std::string RootState()
{
    return Scalar("SELECT CONCAT_WS('|', cleared_at IS NOT NULL, COALESCE(CAST(resolved_by AS CHAR), '-'), "
        "COALESCE(resolution_code, '-'), COALESCE(HEX(evidence_digest), '-')) FROM pb59_custody_attempt WHERE "
        "generation = 1 AND ordinal = 1");
}

std::string HeldKeys()
{
    return Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner WHERE owner_guid = 500), "
        "(SELECT COUNT(*) FROM pb59_custody_active_item))");
}

void VerifyClear(Scenario const& s, std::string const& inventory, std::string const& evidence,
    std::string const& custody)
{
    std::string const root = RootState(), held = HeldKeys();
    if (s.released)
    {
        // The evidence digest is the approval of the attempt that committed: C first time, D for a fresh session.
        std::string const prefix = "1|" + ClearerId + "|3|";
        std::string const c = prefix + Hex(ApprovalC).substr(2), d = prefix + Hex(ApprovalD).substr(2);
        bool const first = s.clearExpect == CS::ClearedDurably || std::string(s.clearMode) == "applied";
        bool const ok = s.clear == Clear::Concurrent ? root == c || root == d : root == (first ? c : d);
        Check("root_cleared_by_clearer_as_verified_restart_recovered", ok, root);
        Check("root_owner_and_keys_released", held == "0|0", held);
    }
    else
    {
        Check("root_still_uncleared", root == "0|-|-|-", root);
        Check("root_owner_and_keys_still_held", held == "1|3", held);
    }
    std::string const custodyAfter = CustodyFingerprint();
    Check("root_identity_members_and_seal_unchanged", custodyAfter == custody, custody + " -> " + custodyAfter);
    std::string const inventoryAfter = InventoryFingerprint();
    Check("inventory_unchanged_by_clear", inventoryAfter == inventory, inventory + " -> " + inventoryAfter);
    std::string const evidenceAfter = EvidenceFingerprint();
    Check("journal_and_marker_unchanged_by_clear", evidenceAfter == evidence, evidence + " -> " + evidenceAfter);
    BootStatus boot;
    {
        MySqlSession session(socketPath, Custody, Expected());
        boot = InspectBeforeUpdates(session, Scope());
    }
    if (s.released)
        Emit("boot_after_release", true, Name(boot));
    else
        Check("boot_still_unresolved", boot == BootStatus::Unresolved, Name(boot));
    // The #197 partial controls: whole-inventory clearance never treats the in-inventory grants as releasable, and
    // after a restart clearance there is nothing left for it to clear.
    if (s.released || (s.beforeClear == Tamper::None && s.reviewed.size() == 2 && s.markers))
    {
        auto const status = ExistingClearance(Resolution::VerifiedRecovered, GrantDisposition::InInventory, true);
        Check(s.released ? "existing_route_finds_nothing_after_restart_clear" : "marker_grants_no_release_authority",
            status != CS::ClearedDurably, Name(status));
    }
    if (s.released)
    {
        auto const status = ExistingClearance(Resolution::VerifiedUnchanged, GrantDisposition::Absent, false);
        Check("verified_absent_route_finds_nothing_after_restart_clear", status != CS::ClearedDurably, Name(status));
    }
    Emit("approvals_consumed_A_B_C_D", true, Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval"));
}

void ClearPhase(Scenario const& s)
{
    if (s.gateway != Gateway::None)
    {
        GatewayClear(s);
        return;
    }
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_before_clear", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    ClearPrivilegeChecks();
    auto const markerApproval = MarkerApprovalFor(s);
    Check("before_clear", ApplyTamper(s, s.beforeClear));
    if (s.clearFault == ClearFault::ApprovalConsumed)
        Check("approval_c_consumed", Admin().Raw("UPDATE " + C + "pb59_test_restart_approval SET consumed = 1 "
            "WHERE approval_digest = " + Hex(ApprovalC)));
    std::string const trigger = C + "pb59_test_owner_release_fail";
    if (s.clearFault == ClearFault::OwnerReleaseFails)
        Check("owner_release_trigger", Admin().Raw("CREATE TRIGGER " + trigger + " BEFORE DELETE ON " + C +
            "pb59_custody_active_owner FOR EACH ROW SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = "
            "'test owner release failure'"));
    std::string const inventory = InventoryFingerprint(), evidence = EvidenceFingerprint();
    std::string const custody = CustodyFingerprint();

    if (s.clear == Clear::Concurrent)
        ConcurrentClear(s, markerApproval);
    else
    {
        bool const proxied = std::string(s.clearMode) != "none";
        ClearanceDigest const approval = s.clearFault == ClearFault::SameApprovalAsMarker ||
            s.clearFault == ClearFault::MarkerApprovalReplayed ? markerApproval : ApprovalC;
        auto const first = ClearOnce(s, proxied ? grantSocket : socketPath, approval, markerApproval);
        Check("clear_status", first.status == s.clearExpect, Name(first.status));
        if (s.gateProbe)
            CheckGateAtSpend("clear");
        Check("clear_elapsed_within_expectation", first.seconds >= s.clearMin && first.seconds <= s.clearMax,
            std::to_string(first.seconds));
        if (s.clearFault == ClearFault::KillAfterAudit || s.clearFault == ClearFault::KillAfterItems ||
            s.clearFault == ClearFault::KillBeforeCommit)
            Check("lease_killed_mid_clear_at_rows_modified", !first.killedAt.empty(), first.killedAt);
        if (s.clearApprovalUnused)
        {
            std::string const consumed = Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE "
                "approval_digest = " + Hex(ApprovalC));
            Check("refused_before_consuming_clear_approval", !first.reviewServed && consumed == "0", consumed);
        }
        Check("fixture_trigger_dropped", Admin().Raw("DROP TRIGGER IF EXISTS " + trigger));
        if (s.clear == Clear::ThenFresh)
        {
            bool const applied = s.clearExpect == CS::ClearedDurably || std::string(s.clearMode) == "applied";
            std::string const state = RootState().substr(0, 1) + "|" + HeldKeys();
            Check("state_after_first_attempt", state == (applied ? "1|0|0" : "0|1|3"), state);
            Scenario fresh = s;
            fresh.clearFault = ClearFault::None;
            fresh.clearDrift = Drift::None;
            auto const second = ClearOnce(fresh, socketPath, ApprovalD, markerApproval);
            Check("fresh_session_fresh_approval_clear_status", second.status == s.clearSecond, Name(second.status));
        }
    }
    VerifyClear(s, inventory, evidence, custody);
}

// ---- #213 negative controls (CS01 #80 7445056183) ----------------------------------------------------------------

// Every row of a query, columns joined by ',' and rows by "; ".
std::string Lines(MySqlSession& session, std::string const& sql)
{
    if (mysql_query(session.Handle(), sql.c_str()))
        return "<error " + std::to_string(mysql_errno(session.Handle())) + ">";
    MYSQL_RES* result = mysql_store_result(session.Handle());
    if (!result)
        return "<no result>";
    std::string out;
    unsigned const columns = mysql_num_fields(result);
    while (MYSQL_ROW row = mysql_fetch_row(result))
    {
        out += out.empty() ? "" : "; ";
        for (unsigned i = 0; i < columns; ++i)
            out += std::string(i ? "," : "") + (row[i] ? row[i] : "NULL");
    }
    mysql_free_result(result);
    return out;
}

std::string RootStateOf(int generation)
{
    return Scalar("SELECT CONCAT_WS('|', cleared_at IS NOT NULL, COALESCE(CAST(resolved_by AS CHAR), '-'), "
        "COALESCE(resolution_code, '-')) FROM pb59_custody_attempt WHERE generation = " + std::to_string(generation) +
        " AND ordinal = 1");
}

std::string HeldKeysOf(int generation)
{
    std::string const where = " WHERE generation = " + std::to_string(generation) + " AND ordinal = 1";
    return Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM pb59_custody_active_owner" + where + "), "
        "(SELECT COUNT(*) FROM pb59_custody_active_item" + where + "))");
}

std::string const ChildAttemptInsert = "INSERT INTO " + C + "pb59_custody_attempt (installation_id, realm_id, "
    "generation, ordinal, kind, root_generation, root_ordinal, owner_guid, owner_incarnation, session_incarnation, "
    "operation_ticket, stamp_session, stamp_revision, receipt_slot, receipt_serial, save_sequence, item_count) VALUES "
    "(7, 1, 1, 2, 2, 1, 1, 500, 11, 12, 13, 14, 16, 0, 1, 1, 3)";
std::string const ChildMemberInsert = "INSERT INTO " + C + "pb59_custody_member (installation_id, realm_id, "
    "generation, ordinal, `position`, item_guid) VALUES (7, 1, 1, 2, 0, 101), (7, 1, 1, 2, 1, 102), "
    "(7, 1, 1, 2, 2, 103)";

// The legacy #197 whole-inventory route, as a recovery of root (1,1) by child (1,2) with the grants in inventory.
ClearanceStatus LegacyRecoveredClear()
{
    RecoveryEvidence evidence{Root, ItemWriteEvidence{500, 11, 12, 13, 14, 16, Originals}, 0, 1, 1};
    return ExistingClearance(Resolution::VerifiedRecovered, GrantDisposition::InInventory, true,
        ClearanceRecovery{Attempt{1, 2}, evidence});
}

// The operator principal inserts a marker for the root with approval A's values, without Record.
void ForgeOperatorMarker()
{
    MySqlSession op(socketPath, Custody, Expected(), OperatorAccount, operatorPassword);
    Check("operator_connects", op.Open());
    std::string const values = "(7, 1, 1, 1, 0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", " +
        Hex(JournalDigest({0, 1})) + ", ";
    std::string const insert = "INSERT INTO pb59_custody_restart_marker (installation_id, realm_id, generation, "
        "ordinal, restore_epoch, seal_allocator, selection_digest, review_digest, operator_id) VALUES " + values;
    // The marker's operator_id is free text: the operator can name any operator. Rolled back.
    bool const began = op.Raw("START TRANSACTION");
    unsigned const other = Try(op, insert + Hex(Fill(0x99)) + ", 'pb59_other_operator@localhost')");
    Check("operator_names_other_operator_rolled_back", began && op.Raw("ROLLBACK"));
    Emit("DEFECT_operator_marker_names_any_operator", other == 0, std::to_string(other));
    unsigned const error = Try(op, insert + Hex(ApprovalA) + ", '" + OperatorId + "')");
    Check("DEFECT_operator_raw_marker_inserted", error == 0, std::to_string(error));
    std::string const consumed = Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = " +
        Hex(ApprovalA));
    Check("approval_a_never_read_or_consumed", consumed == "0", consumed);
    std::string const row = Scalar("SELECT CONCAT_WS('|', HEX(m.seal_allocator), m.selection_digest = "
        "sw.selection_digest, m.operator_id) FROM pb59_custody_restart_marker m JOIN pb59_custody_grant_write_set sw "
        "USING (installation_id, realm_id, generation, ordinal)");
    Check("raw_marker_indistinguishable_from_record",
        row == "5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A|1|" + OperatorId, row);
}

// The writer principal inserts a recovery child under the root, and the legacy route releases the root.
void ForgeWriterChild(bool forged)
{
    std::string const inventory = InventoryFingerprint();
    if (forged)
    {
        MySqlSession world(socketPath, Characters, Expected(), "acore_world", worldPassword);
        unsigned const denied = Try(world, ChildAttemptInsert);
        Check("world_child_insert_denied_1142", denied == 1142, std::to_string(denied));
        MySqlSession writer(socketPath, Custody, Expected(), account, password);
        unsigned const a = Try(writer, ChildAttemptInsert), b = Try(writer, ChildMemberInsert);
        Check("DEFECT_writer_raw_child_inserted", a == 0 && b == 0, std::to_string(a) + "/" + std::to_string(b));
        std::string const rows = ChildRows();
        Check("forged_child_equals_exact_writer_child", rows == ChildFixture, rows);
        std::string const store = Scalar("SELECT last_generation FROM pb59_custody_store");
        Emit("store_allocation_untouched_by_forgery", store == "1", store);
    }
    Check("root_held_before_legacy_clear", RootStateOf(1) == "0|-|-" && HeldKeysOf(1) == "1|3",
        RootStateOf(1) + " " + HeldKeysOf(1));
    auto const status = LegacyRecoveredClear();
    std::string const root = RootStateOf(1), held = HeldKeysOf(1);
    if (forged)
    {
        Check("DEFECT_legacy_route_cleared_with_forged_child", status == CS::ClearedDurably, Name(status));
        Check("DEFECT_root_cleared_as_verified_recovered", root.substr(0, 1) == "1", root);
        Check("DEFECT_root_owner_and_keys_released", held == "0|0", held);
    }
    else
    {
        Check("legacy_route_refused_without_child", status != CS::ClearedDurably, Name(status));
        Check("root_still_uncleared", root == "0|-|-", root);
        Check("root_owner_and_keys_still_held", held == "1|3", held);
    }
    std::string const grants = Scalar("SELECT COUNT(*) FROM " + K + "character_inventory WHERE item IN (777, 778)");
    Check("restart_grants_still_in_inventory", grants == "2", grants);
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == inventory, inventory + " -> " + after);
}

// The clearance principal clears and releases a second root that no request or approval names, and commits.
void ForgeClearerOtherRoot()
{
    bool const made = Admin().Raw("UPDATE " + C + "pb59_custody_store SET last_generation = 2") &&
        Admin().Raw("INSERT INTO " + C + "pb59_custody_attempt (installation_id, realm_id, generation, ordinal, kind, "
            "owner_guid, owner_incarnation, session_incarnation, operation_ticket, stamp_session, stamp_revision, "
            "item_count) VALUES (7, 1, 2, 1, 1, 600, 21, 22, 23, 24, 25, 1)") &&
        Admin().Raw("INSERT INTO " + C + "pb59_custody_member (installation_id, realm_id, generation, ordinal, "
            "`position`, item_guid) VALUES (7, 1, 2, 1, 0, 201)") &&
        Admin().Raw("INSERT INTO " + C + "pb59_custody_active_owner VALUES (7, 1, 600, 2, 1)") &&
        Admin().Raw("INSERT INTO " + C + "pb59_custody_active_item VALUES (7, 1, 201, 2, 1)");
    Check("second_root_held", made && RootStateOf(2) == "0|-|-" && HeldKeysOf(2) == "1|1",
        RootStateOf(2) + " " + HeldKeysOf(2));
    std::string const custody = CustodyFingerprint(), inventory = InventoryFingerprint();
    std::string const approvals = Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval");
    MySqlSession clr(socketPath, Custody, Expected(), ClearerAccount, clearerPassword);
    Check("clearer_connects", clr.Open());
    std::string const where = " WHERE installation_id = 7 AND realm_id = 1 AND generation = 2 AND ordinal = 1";
    auto affected = [&clr](std::string const& sql) {
        return clr.Raw(sql) ? std::to_string(mysql_affected_rows(clr.Handle())) : "e" + std::to_string(
            clr.Errors().empty() ? 0u : clr.Errors().back());
    };
    bool const began = clr.Raw("START TRANSACTION");
    std::string const audit = affected("UPDATE pb59_custody_attempt SET cleared_at = NOW(6), resolved_by = '" +
        ClearerId + "', resolution_code = 3, evidence_digest = " + Hex(Fill(0x77)) + where);
    std::string const items = affected("DELETE FROM pb59_custody_active_item" + where);
    std::string const owner = affected("DELETE FROM pb59_custody_active_owner" + where);
    bool const committed = began && clr.Raw("COMMIT");
    Check("DEFECT_clearer_cleared_other_root_without_request", committed && audit == "1" && items == "1" &&
        owner == "1", audit + "/" + items + "/" + owner);
    Check("DEFECT_other_root_cleared_and_released", RootStateOf(2) == "1|" + ClearerId + "|3" &&
        HeldKeysOf(2) == "0|0", RootStateOf(2) + " " + HeldKeysOf(2));
    Check("own_root_untouched", RootStateOf(1) == "0|-|-" && HeldKeysOf(1) == "1|3",
        RootStateOf(1) + " " + HeldKeysOf(1));
    std::string const approvalsAfter = Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval");
    Check("no_approval_consumed", approvalsAfter == approvals && approvals == "0,0,0,0", approvalsAfter);
    std::string const custodyAfter = CustodyFingerprint(), inventoryAfter = InventoryFingerprint();
    Check("root_1_identity_and_inventory_unchanged", custodyAfter == custody && inventoryAfter == inventory,
        custodyAfter);
    MySqlSession boot(socketPath, Custody, Expected());
    Check("boot_still_unresolved_for_root_1", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
}

std::string ProbePassword()
{
    std::random_device random;
    std::string out;
    for (int i = 0; i < 32; ++i)
        out += "0123456789abcdef"[random() & 15];
    return out;
}

// What each principal can do with LOCK TABLES and locking reads, and what the server grants it.
void ForgeGrants()
{
    for (auto const& [user, role] : {std::pair{std::string("pb59_writer"), WriterRoleId},
             std::pair{OperatorAccount, RoleId}, std::pair{ClearerAccount, ClearRoleId}})
        Emit("effective_grants_" + user, true, Lines(Admin(), "SHOW GRANTS FOR '" + user + "'@'localhost' USING " +
            role));
    Emit("effective_grants_acore_world", true, Lines(Admin(), "SHOW GRANTS FOR 'acore_world'@'localhost'"));
    std::string const global = Scalar("SELECT CONCAT_WS('|', @@global.mandatory_roles, "
        "@@global.activate_all_roles_on_login)");
    Check("no_mandatory_roles_and_no_role_auto_activation", global == "|0", global);
    std::string const objects = Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM information_schema.TRIGGERS "
        "WHERE TRIGGER_SCHEMA IN ('acore_pb59_custody', 'acore_characters')), (SELECT COUNT(*) FROM "
        "information_schema.ROUTINES WHERE ROUTINE_SCHEMA IN ('acore_pb59_custody', 'acore_characters')), "
        "(SELECT COUNT(*) FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'acore_pb59_custody'))");
    Check("no_triggers_routines_or_events_today", objects == "0|0|0", objects);

    // DEFECT: schema-wide LOCK TABLES lets every role hold the store gate; others' locking reads then time out.
    for (auto const& [user, secret] : {std::pair{std::string("pb59_writer"), password},
             std::pair{OperatorAccount, operatorPassword}, std::pair{ClearerAccount, clearerPassword}})
    {
        MySqlSession holder(socketPath, Custody, Expected(), user, secret);
        unsigned const locked = Try(holder, "LOCK TABLES pb59_custody_store WRITE");
        MySqlSession other(socketPath, Custody, Expected());
        bool const wait = other.Raw("SET SESSION lock_wait_timeout = 1");
        unsigned const blocked = Try(other, "SELECT last_generation FROM pb59_custody_store FOR UPDATE");
        Check("DEFECT_" + user + "_holds_store_gate", locked == 0 && wait && blocked == 1205,
            std::to_string(locked) + "/" + std::to_string(blocked));
        Check(user + "_unlocks", holder.Raw("UNLOCK TABLES"));
    }

    // The 8.0.22+ locking-read rule, on a disposable probe principal created and dropped here.
    std::string const probe = "'pb59_probe'@'localhost'", secret = ProbePassword();
    bool const created = Admin().Raw("CREATE USER " + probe + " IDENTIFIED BY '" + secret + "'") &&
        Admin().Raw("GRANT SELECT ON " + C + "pb59_custody_store TO " + probe);
    Check("probe_created_select_only", created);
    auto reads = [&](char const* label) {
        MySqlSession session(socketPath, Custody, Expected(), "pb59_probe", secret);
        unsigned const plain = Try(session, "SELECT last_generation FROM pb59_custody_store");
        unsigned const share = Try(session, "SELECT last_generation FROM pb59_custody_store FOR SHARE");
        unsigned const update = Try(session, "SELECT last_generation FROM pb59_custody_store FOR UPDATE");
        Emit(std::string("locking_reads_") + label, true, "plain=" + std::to_string(plain) + " share=" +
            std::to_string(share) + " update=" + std::to_string(update));
        return std::array{plain, share, update};
    };
    auto const selectOnly = reads("select_only");
    // On 8.0.22+ FOR SHARE needs SELECT only; FOR UPDATE needs SELECT and one of DELETE, LOCK TABLES or UPDATE.
    Check("select_only_allows_share_refuses_update", selectOnly[0] == 0 && selectOnly[1] == 0 &&
        selectOnly[2] == 1142);
    Check("probe_column_update", Admin().Raw("GRANT UPDATE (last_generation) ON " + C + "pb59_custody_store TO " +
        probe));
    auto const columnUpdate = reads("select_and_column_update");
    Check("probe_lock_tables", Admin().Raw("REVOKE UPDATE (last_generation) ON " + C + "pb59_custody_store FROM " +
        probe) && Admin().Raw("GRANT LOCK TABLES ON " + C.substr(0, C.size() - 1) + ".* TO " + probe));
    auto const lockTables = reads("select_and_lock_tables");
    Check("lock_tables_allows_both_locking_reads", lockTables[1] == 0 && lockTables[2] == 0);
    Check("column_update_allows_locking_reads", columnUpdate[1] == 0 && columnUpdate[2] == 0,
        std::to_string(columnUpdate[1]) + "/" + std::to_string(columnUpdate[2]));
    Check("probe_dropped", Admin().Raw("DROP USER " + probe));

    // Without the schema-wide LOCK TABLES, the marker's and clearance's own FOR UPDATE reads on tables they only
    // read are refused; FOR SHARE is not. Each grant is restored before the next.
    std::string const schema = C.substr(0, C.size() - 1) + ".*";
    for (auto const& [user, secret, role, table] : {
             std::tuple{OperatorAccount, operatorPassword, std::string("pb59_restart_role"),
                 std::string("pb59_custody_grant_write_set")},
             std::tuple{ClearerAccount, clearerPassword, std::string("pb59_restart_clearance_role"),
                 std::string("pb59_custody_member")}})
    {
        bool const revoked = Admin().Raw("REVOKE LOCK TABLES ON " + schema + " FROM " + role);
        MySqlSession session(socketPath, Custody, Expected(), user, secret);
        unsigned const update = Try(session, "SELECT COUNT(*) FROM " + table + " FOR UPDATE");
        unsigned const share = Try(session, "SELECT COUNT(*) FROM " + table + " FOR SHARE");
        bool const restored = Admin().Raw("GRANT LOCK TABLES ON " + schema + " TO " + role);
        Check(user + "_for_update_needs_lock_tables_for_share_does_not", revoked && restored && update == 1142 &&
            share == 0, std::to_string(update) + "/" + std::to_string(share));
    }

    // The writer's journal SELECT has no row predicate: it reads every root's header and payloads.
    MySqlSession writer(socketPath, Custody, Expected(), account, password);
    std::string const all = writer.Scalar("SELECT CONCAT_WS('|', (SELECT COUNT(*) FROM "
        "pb59_custody_grant_write_set), (SELECT COUNT(*) FROM pb59_custody_grant_write_member WHERE payload IS NOT "
        "NULL))").value_or("<error>");
    Check("writer_reads_journal_without_row_predicate_CHARACTERIZATION", all == "1|2", all);
}

// Every role x custody table x {SELECT, FOR SHARE, FOR UPDATE}: '+' allowed, '-' 1142, else the errno.
std::string Matrix(std::string const& user, std::string const& secret)
{
    static std::array<char const*, 10> const tables{"pb59_custody_store", "pb59_custody_attempt",
        "pb59_custody_member", "pb59_custody_active_owner", "pb59_custody_active_item", "pb59_custody_grant_set",
        "pb59_custody_grant_candidate", "pb59_custody_grant_write_set", "pb59_custody_grant_write_member",
        "pb59_custody_restart_marker"};
    MySqlSession session(socketPath, Custody, Expected(), user, secret);
    std::string out;
    for (auto const* table : tables)
    {
        out += std::string(out.empty() ? "" : " ") + (table + 12) + ":";
        for (char const* mode : {"", " FOR SHARE", " FOR UPDATE"})
        {
            unsigned const error = Errno(session, std::string("SELECT COUNT(*) FROM ") + table + mode);
            out += error == 0 ? "+" : error == 1142 ? "-" : "(" + std::to_string(error) + ")";
        }
    }
    return out;
}

// The store-gate cell of a matrix: SELECT, FOR SHARE, FOR UPDATE.
std::string Cell(std::string const& matrix, std::string const& table)
{
    auto const at = matrix.find(table + ":");
    return at == std::string::npos ? "?" : matrix.substr(at + table.size() + 1, 3);
}

void ForgeGateMatrix()
{
    std::string const schema = C.substr(0, C.size() - 1) + ".*";
    struct Principal { std::string user, secret, role; };
    std::array<Principal, 3> const principals{Principal{account, password, "pb59_writer_role"},
        Principal{OperatorAccount, operatorPassword, "pb59_restart_role"},
        Principal{ClearerAccount, clearerPassword, "pb59_restart_clearance_role"}};
    std::map<std::string, std::pair<std::string, std::string>> matrices;
    for (auto const& p : principals)
    {
        std::string const now = Matrix(p.user, p.secret);
        bool const revoked = Admin().Raw("REVOKE LOCK TABLES ON " + schema + " FROM " + p.role);
        std::string const without = Matrix(p.user, p.secret);
        bool const restored = Admin().Raw("GRANT LOCK TABLES ON " + schema + " TO " + p.role);
        Check(p.user + "_lock_tables_revoked_and_restored", revoked && restored);
        Emit("matrix_" + p.user + "_current", true, now);
        Emit("matrix_" + p.user + "_without_lock_tables", true, without);
        matrices[p.user] = {now, without};
        // FOR SHARE needs nothing beyond SELECT: wherever SELECT is allowed, so is FOR SHARE, with or without.
        bool share = true;
        for (auto const& m : {now, without})
            for (std::size_t at = 0; (at = m.find(':', at)) != std::string::npos; ++at)
                share = share && (m[at + 1] != '+' || m[at + 2] == '+');
        Check(p.user + "_for_share_follows_select", share);
    }
    // The store gate today: every role's exclusive read works, through LOCK TABLES or a column UPDATE.
    for (auto const& p : principals)
        Check(p.user + "_store_gate_exclusive_today", Cell(matrices[p.user].first, "store") == "+++",
            Cell(matrices[p.user].first, "store"));
    // Without LOCK TABLES only the writer keeps it (its UPDATE (last_generation)); the operator's and clearer's
    // LockStore, and the operator's write-set and marker locks, fail closed.
    Check("writer_store_gate_from_column_update", Cell(matrices[account].second, "store") == "+++",
        Cell(matrices[account].second, "store"));
    for (auto const& user : {OperatorAccount, ClearerAccount})
        Check(user + "_store_gate_needs_lock_tables", Cell(matrices[user].second, "store") == "++-",
            Cell(matrices[user].second, "store"));
    Check("clearer_root_and_keys_lock_from_own_mutation_grants",
        Cell(matrices[ClearerAccount].second, "attempt") == "+++" &&
        Cell(matrices[ClearerAccount].second, "active_item") == "+++" &&
        Cell(matrices[ClearerAccount].second, "member") == "++-",
        matrices[ClearerAccount].second);

    // Candidate: a dedicated gate column that nothing treats as evidence, UPDATE granted on it alone.
    std::string const probe = "'pb59_probe'@'localhost'", secret = ProbePassword();
    bool const made = Admin().Raw("ALTER TABLE " + C + "pb59_custody_store ADD COLUMN pb59_test_gate TINYINT "
            "UNSIGNED NOT NULL DEFAULT 0") &&
        Admin().Raw("CREATE USER " + probe + " IDENTIFIED BY '" + secret + "'") &&
        Admin().Raw("GRANT SELECT, UPDATE (pb59_test_gate) ON " + C + "pb59_custody_store TO " + probe);
    Check("candidate_gate_column_and_probe", made);
    {
        MySqlSession gate(socketPath, Custody, Expected(), "pb59_probe", secret);
        unsigned const epoch = Try(gate, "UPDATE pb59_custody_store SET restore_epoch = restore_epoch");
        unsigned const generation = Try(gate, "UPDATE pb59_custody_store SET last_generation = last_generation");
        unsigned const lockTables = Try(gate, "LOCK TABLES pb59_custody_store WRITE");
        Check("candidate_gate_denies_epoch_generation_and_lock_tables", epoch == 1143 && generation == 1143 &&
            lockTables != 0, std::to_string(epoch) + "/" + std::to_string(generation) + "/" +
            std::to_string(lockTables));
        Emit("candidate_gate_other_tables", true, Matrix("pb59_probe", secret).substr(0, 40));
        bool const held = gate.Raw("START TRANSACTION") &&
            gate.Raw("SELECT last_generation FROM pb59_custody_store FOR UPDATE");
        MySqlSession writer(socketPath, Custody, Expected(), account, password);
        bool const bounded = writer.Raw("SET SESSION innodb_lock_wait_timeout = 1");
        unsigned const update = Errno(writer, "SELECT last_generation FROM pb59_custody_store FOR UPDATE");
        unsigned const nowait = Errno(writer, "SELECT last_generation FROM pb59_custody_store FOR SHARE NOWAIT");
        Check("candidate_gate_excludes_writer_and_admission", held && bounded && update == 1205 && nowait == 3572,
            std::to_string(update) + "/" + std::to_string(nowait));
        Check("candidate_gate_released", gate.Raw("ROLLBACK"));
    }
    Check("candidate_gate_dropped", Admin().Raw("DROP USER " + probe) &&
        Admin().Raw("ALTER TABLE " + C + "pb59_custody_store DROP COLUMN pb59_test_gate"));
}

// ---- #220 gateway, test-only child (CS01 #80 7445532774) --------------------------------------------------------
//
// What is real here: the exact RestartRecoveryGateway, the exact native marker and clearance transports, the dedicated
// operator and clearer logins with their actual grants, the journal, marker and custody rows, and the one-use approval
// rows (spent on their own root connection, as before). What is HARNESS: the authority (FakeAuthority) and the
// lease's identity source (GatewayLeaseSource). The authority's "signature" is a SHA-256 tag anyone can compute, its
// issuer key is a constant, and its intent, witness and published marker are fixture records: nothing here
// authenticates them, and no result below says that an authority would.

char const* Name(GR result)
{
    switch (result)
    {
        case GR::RecordedDurably: return "RecordedDurably";
        case GR::ClearedDurably: return "ClearedDurably";
        case GR::Unconfirmed: return "Unconfirmed";
        default: return "Refused";
    }
}

ClearanceDigest Sha256(std::string_view bytes)
{
    ClearanceDigest digest{};
    unsigned size = 0;
    if (!EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) || size != digest.size())
        digest = {};
    return digest;
}

template<std::size_t N>
std::array<std::uint8_t, N> FromHex(std::string_view text)
{
    std::array<std::uint8_t, N> bytes{};
    for (std::size_t i = 0; i < N && 2 * i + 1 < text.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(std::stoul(std::string(text.substr(2 * i, 2)), nullptr, 16));
    return bytes;
}

std::vector<std::string> Split(std::string const& text)
{
    std::vector<std::string> parts{""};
    for (char c : text)
    {
        if (c == '|')
            parts.emplace_back();
        else
            parts.back().push_back(c);
    }
    return parts;
}

std::uint64_t Seconds() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Fixture identities: the provisioned lineage (timeline), the executor, the authorized review issuer.
ClearanceDigest const GatewayTimeline = Fill(0x7E), GatewayExecutor = Fill(0x7D);
RP::ReviewIssuer const AuthorizedIssuer{Fill(0x15), 1};
std::string const AuthorityMarkers = C + "pb59_test_authority_marker";

// HARNESS stand-in for the native transports' identity source. The gateway lease keeps the approval and review with
// the authority, but each native transport still learns its operator from ReadAuthenticated*. This source answers
// with the lease's own operator and nothing else: no approval, no review content, no I/O but the liveness query.
struct GatewayLeaseSource
{
    ClearanceTransaction lease;
    std::string account, operatorId;
    std::shared_ptr<MySqlSession> root = std::make_shared<MySqlSession>(socketPath, Custody, Expected());

    bool LeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        return transaction == lease && scope == Scope() && LeaseLive(*root, transaction, account);
    }
    bool ClearanceLeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        return LeaseAttested(transaction, scope);
    }
    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& transaction) noexcept
    {
        return transaction == lease ? std::optional<std::string_view>(operatorId) : std::nullopt;
    }
    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& transaction) noexcept
    {
        return CurrentRecoveryOperator(transaction);
    }
    std::optional<ReviewedRestartGrant> ReadAuthenticatedRestartReview(ClearanceTransaction const& transaction,
        RestartGrantMarkerRequest const&)
    {
        if (transaction != lease)
            return std::nullopt;
        ReviewedRestartGrant identity;
        identity.binding.operatorId = operatorId;
        return identity;
    }
    std::optional<ReviewedRestartGrantClearance> ReadAuthenticatedRestartClearance(
        ClearanceTransaction const& transaction, RestartGrantClearanceRequest const& request)
    {
        auto identity = ReadAuthenticatedRestartReview(transaction, {request.scope, request.root, request.approval});
        if (!identity)
            return std::nullopt;
        return ReviewedRestartGrantClearance{*identity, {}};
    }
};

static_assert(MySqlRestartGrantSource<GatewayLeaseSource>);
static_assert(MySqlRestartGrantClearanceSource<GatewayLeaseSource>);

// HARNESS gateway lease over the exact native transports. Attest opens the dedicated login for the purpose (operator
// for the marker, clearer for the clearance) before any BEGIN; the transport is primed with its operator right after
// the store row is locked, which is the first point the native transports accept it.
class GatewayDbLease
{
public:
    explicit GatewayDbLease(Scenario const& s) : _s(s) {}
    GatewayDbLease(GatewayDbLease const&) = delete;
    GatewayDbLease& operator=(GatewayDbLease const&) = delete;

    unsigned long thread = 0;
    std::size_t attests = 0, opens = 0;

    // #222: one owner for the lease's whole lifetime, whichever gateway object asks.
    bool TryClaimOwner() noexcept { return !_owned.exchange(true); }

    std::optional<RP::ExecutionLease> Attest(RP::RootIdentity const& target, RP::Purpose purpose) noexcept
    {
        try
        {
            ++attests;
            bool const clear = purpose == RP::Purpose::ClearRestart;
            if (_source || target.scope != Scope() || (!clear && purpose != RP::Purpose::RecordRestartMarker))
                return std::nullopt;
            unsigned long id = 0;
            // A case with a proxy mode for this phase reaches the server through the fault proxy.
            bool const proxied = std::string(clear ? _s.clearMode : _s.recordMode) != "none";
            std::string const& socket = proxied ? grantSocket : socketPath;
            auto connection = clear ? ClearerConnection(_s, socket, id) : OperatorConnection(_s, socket, id);
            if (!id)
                return std::nullopt;
            thread = id;
            MySqlRestartGrantMarkerSettings const settings = clear ? ClearSettings(_s, id)
                : MySqlRestartGrantMarkerSettings{Scope(), ClearanceTransaction{LeaseAllocator(), id, 1},
                    MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}};
            _source.emplace(GatewayLeaseSource{settings.lease, clear ? ClearerAccount : OperatorAccount,
                clear ? ClearerId : OperatorId});
            if (clear)
                _clear.emplace(std::move(connection), settings, *_source);
            else
                _marker.emplace(std::move(connection), settings, *_source);
            _root = target.root;
            _execution = RP::ExecutionLease{settings.lease, GatewayExecutor, GatewayTimeline};
            return LeaseLive(*_source->root, settings.lease, _source->account) ? _execution : std::nullopt;
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<RP::ExecutionLease> CurrentExecution() noexcept
    {
        if (!_execution || _closed)
            return std::nullopt;
        // Before BEGIN the native connection is not current by definition; the lease checks its own login.
        if (!_opened)
            return LeaseLive(*_source->root, _execution->transaction, _source->account) ? _execution : std::nullopt;
        auto const current = _clear ? _clear->CurrentTransaction() : _marker->CurrentTransaction();
        return current == _execution->transaction ? _execution : std::nullopt;
    }

    std::optional<std::string_view> Operator() noexcept
    {
        return _source && !_closed ? std::optional<std::string_view>(_source->operatorId) : std::nullopt;
    }

    std::uint64_t Now() noexcept { return Seconds(); }

    std::optional<ClearanceTransaction> Open(StoreScope const& scope) noexcept
    {
        ++opens;
        if (!_execution || _opened || _closed)
            return std::nullopt;
        _opened = true;
        return _clear ? _clear->Open(scope) : _marker->Open(scope);
    }

    std::optional<RecordedRestartGrantMarker> ReadLockedRestartMarker(ClearanceTransaction const& transaction,
        StoreScope const& scope, Attempt root)
    {
        return _clear ? _clear->ReadLockedRestartMarker(transaction, scope, root) : std::nullopt;
    }

    std::optional<CommittedGrantSelection> ReadLockedGrantSelection(ClearanceTransaction const& transaction,
        StoreScope const& scope, Attempt root)
    {
        return _clear ? _clear->ReadLockedGrantSelection(transaction, scope, root)
            : _marker ? _marker->ReadLockedGrantSelection(transaction, scope, root) : std::nullopt;
    }

    std::optional<WholeInventoryObservation> ReadInventory(ClearanceTransaction const& transaction,
        std::uint32_t owner, std::span<std::uint32_t const> keys)
    {
        return _clear ? _clear->ReadInventory(transaction, owner, keys)
            : _marker ? _marker->ReadInventory(transaction, owner, keys) : std::nullopt;
    }

    std::optional<std::uint64_t> ReadInteger(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        if (!_opened || _closed)
            return std::nullopt;
        auto const value = _clear ? _clear->ReadInteger(transaction, sql, parameters)
                                  : _marker->ReadInteger(transaction, sql, parameters);
        if (!value || sql != Statement::LockStore)
            return value;
        try
        {
            RestartGrantClearanceRequest const identity{Scope(), _root, GatewayExecutor};
            bool const primed = _clear ? _clear->ReadAuthenticatedRestartClearance(transaction, identity).has_value()
                : _marker->ReadAuthenticatedRestartReview(transaction, {Scope(), _root, GatewayExecutor}).has_value();
            return primed ? value : std::nullopt;
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<std::uint64_t> Execute(ClearanceTransaction const& transaction, std::string_view sql,
        std::span<ClearanceParameter const> parameters) noexcept
    {
        if (!_opened || _closed)
            return std::nullopt;
        return _clear ? _clear->Execute(transaction, sql, parameters) : _marker->Execute(transaction, sql, parameters);
    }

    bool CommitDurably(ClearanceTransaction const& transaction) noexcept
    {
        if (!_opened || _closed)
            return false;
        bool const committed = _clear ? _clear->CommitDurably(transaction) : _marker->CommitDurably(transaction);
        Abandon();
        return committed;
    }

    void Abandon() noexcept
    {
        if (_clear)
            _clear->Abandon();
        if (_marker)
            _marker->Abandon();
        _closed = _execution.has_value();
    }

private:
    Scenario const& _s;
    std::optional<GatewayLeaseSource> _source;
    std::optional<MySqlRestartGrantMarkerTransport<GatewayLeaseSource>> _marker;
    std::optional<RestartGrantDetail::MySqlRestartGrantClearanceTransport<GatewayLeaseSource>> _clear;
    std::optional<RP::ExecutionLease> _execution;
    Attempt _root{};
    bool _opened = false, _closed = false;
    std::atomic<bool> _owned{false};
};

static_assert(RP::RestartGatewayLease<GatewayDbLease>);

// The published-marker store: one row, written only by PublishMarker (root connection, outside every lease).
std::optional<RP::AcknowledgedMarker> PublishedMarker()
{
    auto const row = Scalar("SELECT CONCAT_WS('|', generation, ordinal, HEX(seal_allocator), HEX(selection_digest), "
        "HEX(marker_approval), operator_id, HEX(approval), HEX(timeline)) FROM " + AuthorityMarkers);
    auto const f = Split(row);
    if (f.size() != 8)
        return std::nullopt;
    RP::AcknowledgedMarker published;
    published.marker = RecordedRestartGrantMarker{Scope(), Attempt{std::stoull(f[0]), std::stoull(f[1])},
        FromHex<16>(f[2]), FromHex<32>(f[3]), FromHex<32>(f[4]), f[5]};
    published.approval = FromHex<32>(f[6]);
    published.timeline = FromHex<32>(f[7]);
    return published;
}

enum class AuthorityFault { None, ReplayReceipt, OtherRoot, UnauthorizedIssuer, AlterAfterSigning,
    TerminationUnproven };

std::string FixtureTag(std::string_view bytes)
{
    return Hex(Sha256("pb59 fixture issuer v1|" + std::string(bytes)));
}

// HARNESS authority. Spend probes the store gate (the lease has attested but not begun), consumes the one-use
// approval row on its own root connection, and returns a review whose digest is SHA-256 of its exact encoding.
struct FakeAuthority
{
    FakeAuthority(Scenario const& scenario, AuthorityFault f = AuthorityFault::None,
        std::optional<RP::PreSpentRestartReview> replay = std::nullopt)
        : s(scenario), fault(f), last(std::move(replay)) {}

    Scenario const& s;
    AuthorityFault fault = AuthorityFault::None;
    std::atomic<std::size_t> spends = 0;
    std::size_t verifies = 0, publishes = 0, confirms = 0;
    bool consumed = false;
    std::optional<RP::PreSpentRestartReview> last;
    std::function<void()> inSpend;   // runs first in Spend: the concurrency cases hold the winner here

    std::optional<RP::PreSpentRestartReview> Spend(RP::GatewayRequest const& request,
        RP::ExecutionLease const& execution)
    {
        ++spends;
        if (inSpend)
            inSpend();
        ProbeGate(execution.transaction.connection);
        if (fault == AuthorityFault::ReplayReceipt && last)
            return last;   // the receipt an earlier lease spent, presented again
        bool const clear = request.purpose == RP::Purpose::ClearRestart;
        std::optional<RP::AcknowledgedMarker> prior;
        if (clear && !(prior = PublishedMarker()))
            return std::nullopt;   // nothing was published for this root: refused before any approval is spent
        if (!ConsumeApproval(request.approval))
            return std::nullopt;
        consumed = true;

        RP::RootIdentity target = request.target;
        if (fault == AuthorityFault::OtherRoot)
            target.root = Attempt{1, 2};
        RP::ApprovalBinding binding{target, request.purpose, clear ? ClearerId : OperatorId, request.approval,
            Fill(0x01), prior ? std::optional(prior->marker) : std::nullopt};
        auto review = FixtureReview(s, {target.scope, target.root, binding.reviewDigest}, binding.operatorId);
        auto issuer = AuthorizedIssuer;
        if (fault == AuthorityFault::UnauthorizedIssuer)
            issuer.issuer = Fill(0x16);
        auto const bytes = RP::EncodeRestartReview(binding, review, issuer);
        if (!bytes)
            return std::nullopt;
        // The digest is not part of the encoding, so it is computed over the bytes it then names.
        binding.reviewDigest = review.binding.digest = Sha256(*bytes);
        auto const named = RP::EncodeRestartReview(binding, review, issuer);
        if (!named || *named != *bytes)
            return std::nullopt;

        RP::Materialization grant{target, review.binding.original, Allocator(),
            {Candidates.begin(), Candidates.end()}, {Candidates.begin(), Candidates.end()}, JournalDigest({0, 1}),
            PlanSerial};
        ClearanceDigest const intent = Fill(0x17), executionId = Fill(0x18);
        auto const now = Seconds();
        RP::PreSpentRestartReview proof{RP::SpentApproval{binding, execution, now, now, now + 600}, review, issuer,
            FixtureTag(*bytes), RP::ClaimedIntent{grant, intent, executionId, GatewayTimeline, 1, 2, now + 600},
            RP::CommitWitness{grant, intent, executionId, GatewayTimeline, RP::CommitOutcome::Acknowledged, 3}, prior};
        if (fault == AuthorityFault::AlterAfterSigning)
            for (auto& instance : proof.review.expectedInventory.instances)
                if (instance.guid == 104)
                    instance.durability = 55;
        last = proof;
        return proof;
    }

    bool VerifyReview(RP::ReviewIssuer const& issuer, std::string_view bytes, std::string_view signature,
        ClearanceDigest const& digest)
    {
        ++verifies;
        return issuer.issuer == AuthorizedIssuer.issuer && issuer.keyVersion == AuthorizedIssuer.keyVersion &&
            signature == FixtureTag(bytes) && digest == Sha256(bytes);
    }

    // The only real part: the lease's server thread has left PROCESSLIST. Nothing proves the check independent.
    bool ConfirmTerminated(RP::ExecutionLease const& execution)
    {
        ++confirms;
        return fault != AuthorityFault::TerminationUnproven && LeaseGone(execution.transaction.connection);
    }

    bool PublishMarker(RP::AcknowledgedMarker const& published)
    {
        ++publishes;
        auto const& m = published.marker;
        return Admin().Raw("INSERT INTO " + AuthorityMarkers + " VALUES (1, " + std::to_string(m.root.generation) +
            ", " + std::to_string(m.root.ordinal) + ", " + Hex(m.sealAllocator) + ", " + Hex(m.selectionDigest) +
            ", " + Hex(m.markerApproval) + ", '" + m.operatorId + "', " + Hex(published.approval) + ", " +
            Hex(published.timeline) + ")");
    }
};

static_assert(RP::RestartGatewayAuthority<FakeAuthority>);

// At Spend the lease has attested its login but has not begun: it holds no store-row lock and a writer is not blocked.
void CheckSpendBeforeGate(std::string const& phase)
{
    std::string const detail = "held=" + gateAtSpend.held + " writer_update=" + std::to_string(gateAtSpend.update) +
        " writer_nowait=" + std::to_string(gateAtSpend.nowait);
    Check("gateway_" + phase + "_spends_before_store_gate", gateAtSpend.probed && gateAtSpend.held == "0" &&
        gateAtSpend.update == 0 && gateAtSpend.nowait == 0, detail);
    gateAtSpend = {};
}

std::string Consumed(ClearanceDigest const& approval)
{
    return Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = " + Hex(approval));
}

struct GatewayRun
{
    GR result;
    std::size_t spends, opens;
    unsigned long thread;
};

GatewayRun RunGateway(Scenario const& s, RP::Purpose purpose, ClearanceDigest approval,
    AuthorityFault fault = AuthorityFault::None, std::optional<RP::PreSpentRestartReview> replay = std::nullopt,
    std::optional<RP::PreSpentRestartReview>* spent = nullptr, std::size_t* confirms = nullptr)
{
    FakeAuthority authority(s, fault, std::move(replay));
    GatewayDbLease lease(s);
    RP::RestartRecoveryGateway gateway(authority, lease);
    RP::GatewayRequest const request{{Scope(), Root}, purpose, approval};
    auto const result = gateway.Run(request);
    if (spent)
        *spent = authority.last;
    if (confirms)
        *confirms = authority.confirms;
    // The same gateway object refuses a second Run without reaching the authority or the lease.
    std::size_t const spends = authority.spends, attests = lease.attests;
    auto const again = gateway.Run(request);
    Check("gateway_second_run_same_object_refused_without_spend", again == GR::Refused &&
        authority.spends == spends && lease.attests == attests, Name(again));
    if (lease.thread)
        Check("gateway_lease_closed", LeaseGone(lease.thread));
    return {result, spends, lease.opens, lease.thread};
}

// The marker row is the one the gateway expected and the authority published, and its review_digest is the
// SHA-256 of the review the authority encoded.
void CheckPublished(std::optional<RP::PreSpentRestartReview> const& spent)
{
    auto const published = PublishedMarker();
    auto const row = Scalar("SELECT CONCAT_WS('|', HEX(seal_allocator), HEX(selection_digest), HEX(review_digest), "
        "operator_id) FROM pb59_custody_restart_marker WHERE generation = 1 AND ordinal = 1");
    bool const ok = spent && published && published->approval == spent->spent.binding.approval &&
        published->timeline == GatewayTimeline && published->marker.markerApproval == spent->spent.binding.reviewDigest &&
        row == Hex(published->marker.sealAllocator).substr(2) + "|" +
            Hex(published->marker.selectionDigest).substr(2) + "|" + Hex(published->marker.markerApproval).substr(2) +
            "|" + published->marker.operatorId;
    Check("gateway_marker_row_equals_published_marker_and_review_digest", ok, row);
}

// ---- #222 child: owner claims, status and startup (CS01 #80 7445532774) -----------------------------------------
//
// Real: RecoveryStatusReader, InspectGatewayStartup, InspectBeforeUpdates on a real read session, the primary snapshot
// (one consistent read-only transaction on the disposable database, with the journal digest recomputed from the
// stored payloads), and the termination check (the lease's server thread has left PROCESSLIST). HARNESS: the
// authenticated attempt record (the fake authority's proof, held in this process), the attested timeline (the
// database stores none), the startup fence and the execution disposition.

char const* Name(RP::ReconciliationResult result)
{
    using R = RP::ReconciliationResult;
    return result == R::MatchingDurableSuccess ? "MatchingDurableSuccess"
        : result == R::StillHeld ? "StillHeld" : "ConflictingOrUnknown";
}

std::vector<std::string> Column(MySqlSession& db, std::string const& sql)
{
    std::vector<std::string> values;
    std::string const all = Lines(db, sql);
    if (all.empty())
        return values;
    for (std::size_t start = 0;;)
    {
        auto const end = all.find("; ", start);
        values.push_back(all.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos)
            return values;
        start = end + 2;
    }
}

std::string BytesFromHex(std::string_view hex)
{
    std::string bytes;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        bytes.push_back(static_cast<char>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    return bytes;
}

std::optional<RP::CustodyStatusSnapshot> PrimarySnapshot(RP::RootIdentity const& target)
{
    MySqlSession db(socketPath, Custody, Expected());
    if (!db.Raw("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY"))
        return std::nullopt;
    std::string const scope = " WHERE installation_id = " + std::to_string(target.scope.installation) +
        " AND realm_id = " + std::to_string(target.scope.realm);
    std::string const where = scope + " AND generation = " + std::to_string(target.root.generation) +
        " AND ordinal = " + std::to_string(target.root.ordinal);
    auto const root = Split(db.Scalar("SELECT CONCAT_WS('|', owner_guid, owner_incarnation, session_incarnation, "
        "operation_ticket, stamp_session, stamp_revision, cleared_at IS NOT NULL, resolved_by IS NOT NULL, "
        "COALESCE(CAST(resolved_by AS CHAR), ''), COALESCE(resolution_code, 0), COALESCE(HEX(evidence_digest), '')) "
        "FROM pb59_custody_attempt" + where).value_or(""));
    auto const children = db.Scalar("SELECT COUNT(*) FROM pb59_custody_attempt" + scope + " AND kind = 2 AND "
        "root_generation = " + std::to_string(target.root.generation) + " AND root_ordinal = " +
        std::to_string(target.root.ordinal));
    if (root.size() != 11 || children != "0")
        return std::nullopt;   // a recovery child is outside these cases

    RP::CustodyStatusSnapshot snapshot;
    snapshot.target = target;
    snapshot.timeline = GatewayTimeline;   // HARNESS: the database stores no lineage
    snapshot.original = ReviewedItemWrite{static_cast<std::uint32_t>(std::stoul(root[0])), std::stoull(root[1]),
        std::stoull(root[2]), std::stoull(root[3]), std::stoull(root[4]), std::stoull(root[5]), {}};
    for (auto const& item : Column(db, "SELECT item_guid FROM pb59_custody_member" + where + " ORDER BY `position`"))
        snapshot.original.items.push_back(static_cast<std::uint32_t>(std::stoul(item)));

    auto const header = Split(db.Scalar("SELECT CONCAT_WS('|', HEX(allocator_incarnation), HEX(selection_digest), "
        "format_version, COALESCE(plan_serial, 0)) FROM pb59_custody_grant_write_set" + where).value_or(""));
    if (header.size() == 4)
    {
        std::vector<LockedGrantJournal::Member> members;
        RP::Materialization journal{target, snapshot.original, FromHex<16>(header[0]), {}, {},
            FromHex<32>(header[1]), std::stoull(header[3])};
        for (auto const& row : Column(db, "SELECT CONCAT(item_guid, ',', HEX(payload)) FROM "
                 "pb59_custody_grant_write_member" + where + " ORDER BY `position`"))
        {
            auto const comma = row.find(',');
            members.push_back({static_cast<std::uint32_t>(std::stoul(row.substr(0, comma))),
                BytesFromHex(row.substr(comma + 1))});
            journal.selected.push_back(members.back().item);
        }
        std::ranges::sort(journal.selected);
        for (auto const& item : Column(db, "SELECT item_guid FROM pb59_custody_grant_candidate" + where +
                 " ORDER BY item_guid"))
            journal.sealed.push_back(static_cast<std::uint32_t>(std::stoul(item)));
        // The status source recomputes the canonical digest from the stored bytes, like the locked read.
        if (GrantJournalCodec::Digest(target.scope, target.root, journal.sealAllocator, members,
                static_cast<std::uint32_t>(std::stoul(header[2])), journal.planSerial) != journal.journalDigest)
            return std::nullopt;
        snapshot.journal = journal;
    }
    else if (!header.empty() && !(header.size() == 1 && header[0].empty()))
        return std::nullopt;

    auto const marker = Split(db.Scalar("SELECT CONCAT_WS('|', HEX(seal_allocator), HEX(selection_digest), "
        "HEX(review_digest), operator_id) FROM pb59_custody_restart_marker" + where).value_or(""));
    if (marker.size() == 4)
        snapshot.marker = RecordedRestartGrantMarker{target.scope, target.root, FromHex<16>(marker[0]),
            FromHex<32>(marker[1]), FromHex<32>(marker[2]), marker[3]};

    bool const cleared = root[6] == "1", resolved = root[7] == "1";
    auto const code = std::stoul(root[9]);
    bool const complete = cleared && resolved && code && !root[10].empty();
    bool const none = !cleared && !resolved && !code && root[10].empty();
    snapshot.audit = RP::CustodyAudit{complete ? RP::AuditState::Complete : none ? RP::AuditState::Unresolved
        : RP::AuditState::Invalid, static_cast<Resolution>(code), root[8],
        root[10].empty() ? ClearanceDigest{} : FromHex<32>(root[10])};
    for (auto const& owner : Column(db, "SELECT owner_guid FROM pb59_custody_active_owner" + where))
        snapshot.activeOwners.push_back(static_cast<std::uint32_t>(std::stoul(owner)));
    for (auto const& item : Column(db, "SELECT item_guid FROM pb59_custody_active_item" + where))
        snapshot.activeItems.push_back(static_cast<std::uint32_t>(std::stoul(item)));
    if (!db.Raw("COMMIT"))
        return std::nullopt;
    return snapshot;
}

RP::ReconciliationAttempt AttemptOf(RP::PreSpentRestartReview const& proof)
{
    return {proof.spent.binding, proof.review.binding.original, std::nullopt,
        proof.witness ? std::optional(proof.witness->grant) : std::nullopt, proof.spent.lease};
}

struct GatewayStatusDb
{
    std::optional<RP::ReconciliationAttempt> attempt;   // HARNESS: the authority's record of the spent attempt
    std::size_t fenceChecks = 0;

    std::optional<RP::ReconciliationAttempt> ReadAuthenticatedAttempt(RP::GatewayRequest const& request)
    {
        if (!attempt || attempt->approved.approval != request.approval)
            return std::nullopt;
        return attempt;
    }
    bool ExecutionFencedAndTerminal(RP::ReconciliationAttempt const& expected)
    {
        ++fenceChecks;
        return LeaseGone(expected.execution.transaction.connection);
    }
    std::optional<RP::CustodyStatusSnapshot> ReadPrimarySnapshot(RP::ReconciliationAttempt const& expected)
    {
        return PrimarySnapshot(expected.approved.target);
    }
};

static_assert(RP::GatewayStatusSource<GatewayStatusDb>);

RP::ReconciliationResult Inspect(std::optional<RP::PreSpentRestartReview> const& proof, RP::Purpose purpose,
    ClearanceDigest const& approval, std::optional<std::uint64_t> liveConnection = std::nullopt)
{
    GatewayStatusDb source;
    if (proof)
        source.attempt = AttemptOf(*proof);
    if (source.attempt && liveConnection)
        source.attempt->execution.transaction.connection = *liveConnection;
    RP::RecoveryStatusReader reader(source);
    return reader.Inspect({{Scope(), Root}, purpose, approval});
}

// A real read session whose attested lineage is the fixture timeline.
class GatewayBootSession final : public MySqlSession
{
public:
    using MySqlSession::MySqlSession;
    ClearanceDigest timeline = GatewayTimeline;
    std::optional<ClearanceDigest> AttestedTimeline() noexcept { return timeline; }
};

struct FakeBootAuthority
{
    std::optional<RP::StartupFence> fence;
    std::optional<RP::ExecutionDisposition> disposition;
    bool moveFence = false;   // the fence changes while the disposition is read

    std::optional<RP::StartupFence> CurrentStartupFence() noexcept { return fence; }
    std::optional<RP::ExecutionDisposition> ReadExecutionDisposition(RP::StartupFence const&) noexcept
    {
        if (moveFence && fence)
            ++fence->token;
        return disposition;
    }
};

static_assert(RP::GatewayBootReader<GatewayBootSession>);
static_assert(RP::GatewayBootAuthority<FakeBootAuthority>);

RP::StartupFence const BootFence{Scope(), GatewayTimeline, 1};

BootStatus GatewayStartup(std::optional<RP::StartupFence> fence, std::optional<RP::ExecutionDisposition> disposition,
    bool moveFence = false, ClearanceDigest const& attested = GatewayTimeline)
{
    GatewayBootSession reader(socketPath, Custody, Expected());
    reader.timeline = attested;
    FakeBootAuthority authority{fence, disposition, moveFence};
    return RP::InspectGatewayStartup(reader, authority, Scope());
}

BootStatus DbOnlyBoot()
{
    MySqlSession boot(socketPath, Custody, Expected());
    return InspectBeforeUpdates(boot, Scope());
}

// A live connection id: the status reader must not reconcile while the attempt's execution could still be running.
template<class Body>
void WithLiveConnection(Body const& body)
{
    MySqlSession live(socketPath, Custody, Expected());
    if (live.Open() && live.Handle())
        body(std::uint64_t(mysql_thread_id(live.Handle())));
    else
        Check("live_connection_opened", false);
}

void StartupFenceControls(bool applied)
{
    using D = RP::ExecutionDisposition;
    auto const unfenced = GatewayStartup(std::nullopt, D::AllReconciled);
    Check("gateway_startup_unconfirmed_without_fence", unfenced == BootStatus::Unconfirmed, Name(unfenced));
    auto const lineage = GatewayStartup(BootFence, D::AllReconciled, false, Fill(0x7F));
    Check("gateway_startup_unconfirmed_on_other_timeline", lineage == BootStatus::Unconfirmed, Name(lineage));
    // With custody keys held, the custody read decides first; the disposition is read only once keys are empty.
    auto const expected = applied ? BootStatus::Unconfirmed : BootStatus::Unresolved;
    auto const moved = GatewayStartup(BootFence, D::AllReconciled, true);
    Check("gateway_startup_when_fence_moves_during_disposition", moved == expected, Name(moved));
    auto const unknown = GatewayStartup(BootFence, std::nullopt);
    Check("gateway_startup_when_disposition_unreadable", unknown == expected, Name(unknown));
}

// After the clearance's acknowledgement is lost: the database alone, the gateway startup, and the status reader.
void GatewayAfterLostAck(Scenario const& s, std::optional<RP::PreSpentRestartReview>& spent)
{
    using D = RP::ExecutionDisposition;
    using R = RP::ReconciliationResult;
    bool const applied = std::string(s.clearMode) == "applied";
    Check("lost_ack_attempt_spent_approval_c", spent.has_value() && Consumed(ApprovalC) == "1");
    std::string const state = RootState().substr(0, 1) + "|" + HeldKeys();
    Check("state_after_lost_ack", state == (applied ? "1|0|0" : "0|1|3"), state);
    auto const db = DbOnlyBoot();
    if (applied)
        Check("DEFECT_db_only_boot_ready_with_empty_keys_and_pending_disposition", db == BootStatus::Ready, Name(db));
    else
        Check("db_only_boot_unresolved_keys_held", db == BootStatus::Unresolved, Name(db));
    auto const pending = GatewayStartup(BootFence, D::PendingOrUnknown);
    Check("gateway_startup_unresolved_while_disposition_pending", pending == BootStatus::Unresolved, Name(pending));
    StartupFenceControls(applied);

    auto const status = Inspect(spent, RP::Purpose::ClearRestart, ApprovalC);
    Check("status_reconciles_lost_ack_attempt", status == (applied ? R::MatchingDurableSuccess : R::StillHeld),
        Name(status));
    auto const unissued = Inspect(spent, RP::Purpose::ClearRestart, ApprovalD);
    Check("status_unknown_for_approval_without_attempt", unissued == R::ConflictingOrUnknown, Name(unissued));
    auto const purpose = Inspect(spent, RP::Purpose::RecordRestartMarker, ApprovalC);
    Check("status_unknown_for_other_purpose", purpose == R::ConflictingOrUnknown, Name(purpose));
    WithLiveConnection([&](std::uint64_t connection) {
        auto const live = Inspect(spent, RP::Purpose::ClearRestart, ApprovalC, connection);
        Check("status_unknown_while_execution_connection_live", live == R::ConflictingOrUnknown, Name(live));
    });

    if (!applied)
    {
        // A fresh session with a fresh approval, directly (no proxy).
        Scenario direct = s;
        direct.clearMode = "none";
        std::optional<RP::PreSpentRestartReview> fresh;
        auto const run = RunGateway(direct, RP::Purpose::ClearRestart, ApprovalD, AuthorityFault::None, std::nullopt,
            &fresh);
        Check("fresh_gateway_clear_after_not_applied", run.result == GR::ClearedDurably, Name(run.result));
        CheckSpendBeforeGate("fresh_clear");
        auto const old = Inspect(spent, RP::Purpose::ClearRestart, ApprovalC);
        Check("status_lost_attempt_conflicts_after_fresh_clear", old == R::ConflictingOrUnknown, Name(old));
        auto const now = Inspect(fresh, RP::Purpose::ClearRestart, ApprovalD);
        Check("status_fresh_attempt_matches", now == R::MatchingDurableSuccess, Name(now));
        spent = fresh;
    }
    auto const ready = GatewayStartup(BootFence, D::AllReconciled);
    Check("gateway_startup_ready_after_reconciliation", ready == BootStatus::Ready, Name(ready));
}

RP::GatewayRequest RecordRequest(ClearanceDigest const& approval)
{
    return {{Scope(), Root}, RP::Purpose::RecordRestartMarker, approval};
}

template<class Body>
std::future<GR> OnThread(Body body)
{
    return std::async(std::launch::async, [body] {
        mysql_thread_init();
        auto const result = body();
        mysql_thread_end();
        return result;
    });
}

// Holds the gateway that reaches Spend first until another Run has returned, so the two overlap for certain.
struct HeldInSpend
{
    std::promise<void> entered, released;
    std::shared_future<void> release = released.get_future().share();
    void operator()()
    {
        entered.set_value();
        release.wait_for(std::chrono::seconds(10));
    }
};

void GatewayConcurrent(Scenario const& s)
{
    // 1. One gateway object: a second Run while the first is inside Spend.
    {
        FakeAuthority authority(s);
        GatewayDbLease lease(s);
        RP::RestartRecoveryGateway gateway(authority, lease);
        auto hold = std::make_shared<HeldInSpend>();
        authority.inSpend = [hold] { (*hold)(); };
        auto entered = hold->entered.get_future();
        auto first = OnThread([&] { return gateway.Run(RecordRequest(ApprovalA)); });
        entered.wait();
        auto const second = OnThread([&] { return gateway.Run(RecordRequest(ApprovalB)); }).get();
        hold->released.set_value();
        auto const winner = first.get();
        Check("same_object_first_records", winner == GR::RecordedDurably, Name(winner));
        Check("same_object_second_run_refused_while_first_in_spend", second == GR::Refused &&
            authority.spends == 1, std::string(Name(second)) + " spends=" + std::to_string(authority.spends));
        CheckSpendBeforeGate("same_object_winner");
        Check("same_object_lease_closed", LeaseGone(lease.thread));
    }
    // 2. Two gateway objects, each with its own authority, aliasing one lease.
    {
        FakeAuthority first(s), second(s);
        GatewayDbLease lease(s);
        RP::RestartRecoveryGateway one(first, lease), two(second, lease);
        auto hold = std::make_shared<HeldInSpend>();
        first.inSpend = [hold] { (*hold)(); };
        auto entered = hold->entered.get_future();
        auto owner = OnThread([&] { return one.Run(RecordRequest(ApprovalB)); });
        entered.wait();
        auto const alias = OnThread([&] { return two.Run(RecordRequest(ApprovalC)); }).get();
        hold->released.set_value();
        auto const owned = owner.get();
        Check("aliased_lease_second_gateway_refused_without_spend", alias == GR::Refused && second.spends == 0 &&
            lease.attests == 1, std::string(Name(alias)) + " spends=" + std::to_string(second.spends) +
            " attests=" + std::to_string(lease.attests));
        // The owner spends B and then finds the marker already recorded.
        Check("aliased_lease_owner_unconfirmed_marker_exists", owned == GR::Unconfirmed, Name(owned));
        gateAtSpend = {};
        Check("aliased_lease_closed", LeaseGone(lease.thread));
    }
    // 3. One gateway object, two Runs released together.
    {
        FakeAuthority authority(s);
        GatewayDbLease lease(s);
        RP::RestartRecoveryGateway gateway(authority, lease);
        std::latch start(2);
        auto a = OnThread([&] { start.arrive_and_wait(); return gateway.Run(RecordRequest(ApprovalC)); });
        auto b = OnThread([&] { start.arrive_and_wait(); return gateway.Run(RecordRequest(ApprovalD)); });
        auto const ra = a.get(), rb = b.get();
        bool const one = (ra == GR::Refused) != (rb == GR::Refused);
        Check("simultaneous_runs_exactly_one_proceeds", one && authority.spends == 1, std::string(Name(ra)) + "," +
            Name(rb) + " spends=" + std::to_string(authority.spends));
        gateAtSpend = {};
        if (lease.thread)
            Check("simultaneous_lease_closed", LeaseGone(lease.thread));
    }
    std::string const consumed = Consumed(ApprovalA) + Consumed(ApprovalB) + Consumed(ApprovalC) +
        Consumed(ApprovalD);
    Check("approvals_spent_only_by_owners", consumed == "1110" || consumed == "1101", consumed);
}

void GatewayBindingFaults(Scenario const& s)
{
    // Each proof is internally consistent (signed bytes, digest, spent receipt on this lease); only what the gateway
    // compares it against differs.
    auto const otherRoot = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalA, AuthorityFault::OtherRoot);
    Check("gateway_binding_for_other_root_refused_before_begin", otherRoot.result == GR::Refused &&
        otherRoot.spends == 1 && otherRoot.opens == 0, Name(otherRoot.result));
    CheckSpendBeforeGate("other_root");
    auto const issuer = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalB,
        AuthorityFault::UnauthorizedIssuer);
    Check("gateway_unauthorized_issuer_refused_before_begin", issuer.result == GR::Refused && issuer.opens == 0,
        Name(issuer.result));
    CheckSpendBeforeGate("unauthorized_issuer");
    Check("faulted_approvals_spent", Consumed(ApprovalA) == "1" && Consumed(ApprovalB) == "1");
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker");
    Check("no_marker_after_refusals", markers == "0", markers);
    std::optional<RP::PreSpentRestartReview> spent;
    auto const genuine = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalC, AuthorityFault::None,
        std::nullopt, &spent);
    Check("gateway_genuine_record_after_refusals", genuine.result == GR::RecordedDurably, Name(genuine.result));
    CheckSpendBeforeGate("record");
    CheckPublished(spent);
}

void GatewayRecord(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    Check("authority_marker_store_created", Admin().Raw("CREATE TABLE " + AuthorityMarkers + " (id TINYINT "
        "PRIMARY KEY, generation INT UNSIGNED NOT NULL, ordinal INT UNSIGNED NOT NULL, seal_allocator BINARY(16) NOT "
        "NULL, selection_digest BINARY(32) NOT NULL, marker_approval BINARY(32) NOT NULL, operator_id VARCHAR(128) "
        "NOT NULL, approval BINARY(32) NOT NULL, timeline BINARY(32) NOT NULL)"));
    std::string const before = InventoryFingerprint();
    if (s.gateway == Gateway::RawMarker)
        ForgeOperatorMarker();
    else if (s.gateway == Gateway::BindingFaults)
        GatewayBindingFaults(s);
    else if (s.gateway == Gateway::Concurrent)
        GatewayConcurrent(s);
    else
    {
        bool const unproven = s.gateway == Gateway::TerminationUnproven;
        std::optional<RP::PreSpentRestartReview> spent;
        std::size_t confirms = 0;
        auto const run = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalA,
            unproven ? AuthorityFault::TerminationUnproven : AuthorityFault::None, std::nullopt, &spent, &confirms);
        Check("gateway_record_status", run.result == s.gatewayRecord, Name(run.result));
        CheckSpendBeforeGate("record");
        if (run.result == GR::RecordedDurably)
            CheckPublished(spent);
        if (run.result == GR::RecordedDurably || unproven)
            Check("termination_confirmed_once_after_commit", confirms == 1, std::to_string(confirms));
        if (unproven)
        {
            // Committed, not published: the status reader still finds the matching durable marker.
            auto const status = Inspect(spent, RP::Purpose::RecordRestartMarker, ApprovalA);
            Check("status_finds_unpublished_marker_durable", status == RP::ReconciliationResult::MatchingDurableSuccess,
                Name(status));
            WithLiveConnection([&](std::uint64_t connection) {
                auto const live = Inspect(spent, RP::Purpose::RecordRestartMarker, ApprovalA, connection);
                Check("status_unknown_while_execution_connection_live",
                    live == RP::ReconciliationResult::ConflictingOrUnknown, Name(live));
            });
            auto const boot = GatewayStartup(BootFence, RP::ExecutionDisposition::AllReconciled);
            Check("gateway_startup_unresolved_keys_held", boot == BootStatus::Unresolved, Name(boot));
        }
        if (s.gateway == Gateway::Exact)
        {
            // The spent receipt presented again by the authority, on a fresh lease of the same login.
            auto const replayed = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalA,
                AuthorityFault::ReplayReceipt, spent);
            Check("gateway_receipt_replayed_on_new_lease_refused_before_begin", replayed.result == GR::Refused &&
                replayed.opens == 0, Name(replayed.result));
            gateAtSpend = {};
            // The spent approval presented again to a fresh authority.
            auto const again = RunGateway(s, RP::Purpose::RecordRestartMarker, ApprovalA);
            Check("gateway_spent_approval_replay_refused_before_begin", again.result == GR::Refused &&
                again.opens == 0, Name(again.result));
            gateAtSpend = {};
        }
    }
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker WHERE generation = 1 AND "
        "ordinal = 1");
    Check("markers_for_root", markers == std::to_string(s.markers), markers);
    std::string const published = Scalar("SELECT COUNT(*) FROM " + AuthorityMarkers);
    bool const publishes = s.gateway != Gateway::RawMarker && s.gatewayRecord == GR::RecordedDurably;
    Check("published_markers", published == (publishes ? "1" : "0"), published);
    std::string const held = HeldKeys() + "|" + RootState();
    Check("root_owner_and_keys_still_held", held == "1|3|0|-|-|-", held);
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == before, before + " -> " + after);
}

void GatewayClear(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_before_clear", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    Check("before_clear", ApplyTamper(s, s.beforeClear));
    std::string const inventory = InventoryFingerprint(), evidence = EvidenceFingerprint();
    std::string const custody = CustodyFingerprint();
    if (s.gateway == Gateway::Exact)
    {
        // Cross-purpose replay: the marker's approval A presented for the clearance.
        auto const crossed = RunGateway(s, RP::Purpose::ClearRestart, ApprovalA);
        Check("gateway_marker_approval_for_clearance_refused_before_begin", crossed.result == GR::Refused &&
            crossed.opens == 0, Name(crossed.result));
        gateAtSpend = {};
    }
    auto const fault = s.gateway == Gateway::AlterAfterSigning ? AuthorityFault::AlterAfterSigning
                                                                : AuthorityFault::None;
    std::optional<RP::PreSpentRestartReview> spent;
    auto const run = RunGateway(s, RP::Purpose::ClearRestart, ApprovalC, fault, std::nullopt, &spent);
    Check("gateway_clear_status", run.result == s.gatewayClear, Name(run.result));
    if (s.gateway == Gateway::RawMarker || s.gateway == Gateway::TerminationUnproven)
    {
        Check("refused_without_published_marker_before_spend", run.opens == 0 && Consumed(ApprovalC) == "0",
            Consumed(ApprovalC));
        gateAtSpend = {};
    }
    else
        CheckSpendBeforeGate("clear");
    if (s.gateway == Gateway::AlterAfterSigning)
        Check("altered_review_refused_before_begin", run.opens == 0 && Consumed(ApprovalC) == "1");
    if (s.gateway == Gateway::Exact)
    {
        auto const again = RunGateway(s, RP::Purpose::ClearRestart, ApprovalC);
        Check("gateway_spent_clear_approval_replay_refused", again.result == GR::Refused && again.opens == 0,
            Name(again.result));
        gateAtSpend = {};
    }
    if (s.gateway == Gateway::AckLost)
        GatewayAfterLostAck(s, spent);

    std::string const root = RootState(), held = HeldKeys();
    if (s.released)
    {
        // The audit evidence is the clearance review digest the authority signed, not the approval identifier.
        bool const ok = spent && root == "1|" + ClearerId + "|3|" + Hex(spent->spent.binding.reviewDigest).substr(2);
        Check("root_cleared_with_clear_review_digest_as_evidence", ok, root);
        Check("root_owner_and_keys_released", held == "0|0", held);
    }
    else
    {
        Check("root_still_uncleared", root == "0|-|-|-", root);
        Check("root_owner_and_keys_still_held", held == "1|3", held);
    }
    std::string const custodyAfter = CustodyFingerprint();
    Check("root_identity_members_and_seal_unchanged", custodyAfter == custody, custody + " -> " + custodyAfter);
    std::string const inventoryAfter = InventoryFingerprint();
    Check("inventory_unchanged_by_clear", inventoryAfter == inventory, inventory + " -> " + inventoryAfter);
    std::string const evidenceAfter = EvidenceFingerprint();
    Check("journal_and_marker_unchanged_by_clear", evidenceAfter == evidence, evidence + " -> " + evidenceAfter);
    BootStatus boot;
    {
        MySqlSession session(socketPath, Custody, Expected());
        boot = InspectBeforeUpdates(session, Scope());
    }
    if (s.released)
        Emit("boot_after_release", true, Name(boot));
    else
        Check("boot_still_unresolved", boot == BootStatus::Unresolved, Name(boot));
    Emit("approvals_consumed_A_B_C_D", true, Scalar("SELECT GROUP_CONCAT(consumed ORDER BY approval_digest) FROM "
        "pb59_test_restart_approval"));
    if (s.gateway == Gateway::AckLost && std::string(s.clearMode) == "applied")
    {
        // Last, after every fingerprint: a changed marker makes the reconciled attempt conflict.
        Check("marker_operator_changed", ApplyTamper(s, Tamper::MarkerOperatorChanged));
        auto const changed = Inspect(spent, RP::Purpose::ClearRestart, ApprovalC);
        Check("status_conflicts_when_marker_changed", changed == RP::ReconciliationResult::ConflictingOrUnknown,
            Name(changed));
    }
}

void ForgePhase(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    switch (s.forge)
    {
        case Forge::OperatorMarker: ForgeOperatorMarker(); break;
        case Forge::WriterChildLegacy: ForgeWriterChild(true); break;
        case Forge::LegacyChildAbsent: ForgeWriterChild(false); break;
        case Forge::ClearerOtherRoot: ForgeClearerOtherRoot(); break;
        case Forge::Grants: ForgeGrants(); break;
        case Forge::GateMatrix: ForgeGateMatrix(); break;
        case Forge::None: break;
    }
}
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--list")
    {
        for (auto const& [name, s] : Cases)
            std::cout << name << ' ' << s.setupMode << ' ' << s.recordMode << ' '
                      << (s.clear == Clear::None ? "skip" : s.clearMode) << '\n';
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
    if (found == Cases.end() || (phase != "setup" && phase != "record" && phase != "clear"))
        return 64;
    for (auto [name, target] : {std::pair{"PB59_PASSWORD", &password}, std::pair{"PB59_OPERATOR_PASSWORD",
             &operatorPassword}, std::pair{"PB59_WORLD_PASSWORD", &worldPassword},
             std::pair{"PB59_CLEARER_PASSWORD", &clearerPassword}})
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
    else if (phase == "record")
        Record(found->second);
    else
        ClearPhase(found->second);
    return allOk ? 0 : 1;
}
