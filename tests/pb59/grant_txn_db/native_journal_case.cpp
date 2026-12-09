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

#include "PB59MySqlRecoveryFence.h"
#include "PB59MySqlRecoveryStatusOwner.h"
#include "PB59MySqlGatewayStartup.h"
#include "../fixtures/PB59Ed25519Fixture.h"
#include <filesystem>
#include <unistd.h>
#include "PB59MySqlRestartGrantClearance.h"

// Core #253 (with #252) replaced the transports and settlement surface this harness was written against. Built
// against #253's headers, only the admission and settlement controls at the end of this file compile and run
// (PB59_ADMISSION); every earlier case needs the 8c8cf0ef API and builds unchanged against those headers.
#if __has_include("PB59RecoverySettlementAuthority.h")
#define PB59_ADMISSION 1
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#else
#define PB59_ADMISSION 0
#endif

#include <chrono>
#include <csignal>
#include <fstream>
#include <future>
#include <latch>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <random>
#include <stdexcept>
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
// #228 physical fence: the record phase exercises MySqlRecoveryFence on real sessions.
enum class Fence { None, BindRecordTerminated, NoThreadsSelect, LookupRevokedAfterBind, ObserverLost, WrongPrimary,
    IdentitySpoofed, SessionStates, UncertainCommit, ClientClosedServerRunning,
    // #232 enforcement
    GatewayAbsentBind, FailedBindGates, GatewayBoundRecordAndClear, DriftBeforeBegin, DriftBeforeCommit,
    DriftBeforeCommitUnfenced,
    // #243 pinned transport identity
    DriftBeforeInsert, EntryPointBinding,
    // #240 status owner
    StatusMatchingRecord, StatusOutcomeVsTermination, StatusCaller, StatusLedgerReceipt, StatusObservers,
    StatusEvidenceAndTermination,
    // #244 retained terminal status
    RetainedAfterObserverLoss, RetainedAbsentBeforeRetention, RetainedWitnessForgeries, RetainedRevocationAndLedger,
    // #244 characterization child
    StartupReconciledThenCleared, StartupClearedBeforeReconcile, StartupUnspentExecutions, LaunderRawMarker,
    LaunderRawClearAfterStillHeld, LaunderRawClearBeforeReconcile, SettleForgedSource, SettleRetainedOwnerBacked,
    RoleTerminalKeyRoles,
    // Future-pin refusal controls (prepared, not run on 8c8cf0ef)
    RefuseNonOwnerStillHeld, RefuseNonOwnerSuccess, RefuseOwnerSurface, RefuseRevokedCaller, RefuseRevokedGrant,
    RefuseRawMarker, RefuseRawClear, RefuseUnspentRecord, RefuseUnspentClear, RefuseTerminalOverlap,
#if PB59_ADMISSION
    // Core #253 admission and settlement controls (CS01 #80 7516150605, Codex #80 7518369323)
    AdmitRecord, AdmitSettleRefusals, AdmitRevokedCaller, AdmitRevokedStatusGrant, AdmitSettlementCallerChanged,
    AdmitSettlementGrantExpired, AdmitSettlementGrantRevoked, AdmitTerminalOverlap, AdmitClearChain,
    // E3 marker settlement before clearance (CS01 #80 7547483865; prepared for the E3 pin, not run)
    E3PriorDisposition, E3PriorMismatch, E3ConcurrentClear, E3ConcurrentSameApproval, E3LedgerLocked,
    E3RestartAfterMarker, E3RestartChain, E3UncertainClearSpend, E3HistoricalClearBeforeReconcile,
    // F1 one live clearance per prior marker receipt (CS01 #80 7548432783; prepared for the F1 pin, not run)
    F1CrossProcess, F1ConcurrentProcesses, F1StillHeldRetry, F1LostAckAfterCommit,
#endif
};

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
    Fence fence = Fence::None;
    bool fenceCleared = false;          // #232: the fence case ends with the root cleared by a fenced clearance
    bool refusalOpenEnd = false;        // future-pin refusal controls: the end state depends on the refusing layer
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
    // ---- #228 physical fence (CS01 #80 7446631156, Codex #81 7446611740) ----
    // Real sessions and performance_schema answers; the primary attestation is a simulated claim (one server).
    {"fence_pre_begin_bind_record_after_close_absent", {.markers = 1, .fence = Fence::BindRecordTerminated}},
    {"fence_observer_without_threads_select", {.fence = Fence::NoThreadsSelect}},
    {"fence_lookup_revoked_after_bind", {.fence = Fence::LookupRevokedAfterBind}},
    {"fence_observer_lost", {.fence = Fence::ObserverLost}},
    {"fence_wrong_primary_timeline_same_connection_id", {.fence = Fence::WrongPrimary}},
    {"fence_execution_identity_reused_or_spoofed", {.fence = Fence::IdentitySpoofed}},
    {"fence_lookup_session_states", {.fence = Fence::SessionStates}},
    // The COMMIT applies and its reply is lost, or it is dropped before the server: terminated either way.
    {"fence_commit_applied_ack_lost_terminated", {.markers = 1, .recordMode = "applied",
        .fence = Fence::UncertainCommit}},
    {"fence_commit_not_applied_terminated", {.recordMode = "not_applied", .fence = Fence::UncertainCommit}},
    {"fence_client_closed_server_still_running", {.fence = Fence::ClientClosedServerRunning}},
    // #232 enforcement (CS01 #80 7457273006): admission before BEGIN and physical identity at BEGIN and COMMIT.
    {"fence232_gateway_absent_bind_refused", {.fence = Fence::GatewayAbsentBind}},
    {"fence232_failed_bind_gates_admission", {.fence = Fence::FailedBindGates}},
    {"fence232_gateway_bound_record_and_clear", {.markers = 1, .fence = Fence::GatewayBoundRecordAndClear,
        .fenceCleared = true}},
    {"fence232_identity_drift_before_begin", {.markers = 1, .fence = Fence::DriftBeforeBegin}},
    {"fence232_identity_drift_before_commit", {.fence = Fence::DriftBeforeCommit}},
    // #243 (CS01 #80 7457976636): the #241 DEFECT flips. The case keeps its #241 setup under a new name.
    {"fence243_unfenced_identity_drift_before_commit_refused", {.fence = Fence::DriftBeforeCommitUnfenced}},
    {"fence243_identity_drift_after_begin_before_insert", {.fence = Fence::DriftBeforeInsert}},
    {"fence243_entry_point_binding_record_and_clear", {.markers = 1, .fence = Fence::EntryPointBinding,
        .fenceCleared = true}},
    // #240 status owner (CS01 #80 7457976636): MySqlRecoveryStatusOwner::Inspect on a real recorded marker, with a
    // real SQLite ledger and real Ed25519 evidence.
    {"status240_owner_matching_record", {.markers = 1, .fence = Fence::StatusMatchingRecord}},
    {"status240_ack_lost_applied_outcome_vs_termination", {.markers = 1, .recordMode = "applied",
        .fence = Fence::StatusOutcomeVsTermination}},
    {"status240_ack_lost_not_applied_outcome_vs_termination", {.recordMode = "not_applied",
        .fence = Fence::StatusOutcomeVsTermination}},
    {"status240_wrong_or_revoked_caller", {.markers = 1, .fence = Fence::StatusCaller}},
    {"status240_ledger_receipt_mismatch", {.markers = 1, .fence = Fence::StatusLedgerReceipt}},
    {"status240_observer_loss_closure_sharing", {.markers = 1, .fence = Fence::StatusObservers}},
    {"status240_missing_evidence_live_or_unbound_worker", {.fence = Fence::StatusEvidenceAndTermination}},
    // #244 retained terminal status (CS01 #80 7458968643): the owner pinned to a terminal signer instead of the live
    // observer, with a witness signed from the original observer's real absence check.
    {"status244_retained_witness_after_observer_loss", {.markers = 1, .fence = Fence::RetainedAfterObserverLoss}},
    {"status244_absent_or_lost_before_retention", {.markers = 1, .fence = Fence::RetainedAbsentBeforeRetention}},
    {"status244_wrong_signer_stale_timeline_tampered_witness", {.markers = 1,
        .fence = Fence::RetainedWitnessForgeries}},
    {"status244_revocation_and_exact_ledger_retained_mode", {.markers = 1,
        .fence = Fence::RetainedRevocationAndLedger}},
    // #244 characterization child (CS01 #80 7515494858): E3 real ledger and startup gate, E4 raw-role laundering,
    // E1 settlement composed without the owner's Inspect, E6 terminal key roles. DEFECT_* checks pass on the defect.
    {"startup244_reconciled_record_then_fenced_clear", {.markers = 1, .fence = Fence::StartupReconciledThenCleared,
        .fenceCleared = true}},
    {"startup244_fenced_clear_before_reconcile", {.markers = 1, .fence = Fence::StartupClearedBeforeReconcile,
        .fenceCleared = true}},
    {"startup244_unspent_record_and_clear", {.markers = 1, .fence = Fence::StartupUnspentExecutions,
        .fenceCleared = true}},
    {"launder244_operator_raw_marker_settles_unrecorded_spend", {.markers = 1, .fence = Fence::LaunderRawMarker,
        .fenceCleared = true}},
    {"launder244_raw_clear_after_still_held", {.fence = Fence::LaunderRawClearAfterStillHeld,
        .fenceCleared = true}},
    {"launder244_raw_clear_before_reconcile", {.markers = 1, .fence = Fence::LaunderRawClearBeforeReconcile,
        .fenceCleared = true}},
    {"settle244_forged_status_source", {.markers = 1, .fence = Fence::SettleForgedSource, .fenceCleared = true}},
    {"settle244_retained_owner_backed_reconcile", {.markers = 1, .fence = Fence::SettleRetainedOwnerBacked}},
    {"role244_terminal_key_roles", {.markers = 1, .fence = Fence::RoleTerminalKeyRoles}},
    // Future-pin refusal controls (CS01 #80 7516150605). PREPARED, NOT RUN: they state the refusal the exact new pin
    // must give and fail by design on 8c8cf0ef, where the #250 DEFECT_* checks pass.
    {"refuse_e1_non_owner_false_still_held", {.fence = Fence::RefuseNonOwnerStillHeld, .refusalOpenEnd = true}},
    {"refuse_e1_non_owner_false_success", {.fence = Fence::RefuseNonOwnerSuccess, .refusalOpenEnd = true}},
    {"refuse_e1_owner_surface_without_inspect", {.fence = Fence::RefuseOwnerSurface, .refusalOpenEnd = true}},
    {"refuse_e1_caller_revoked_across_settlement", {.fence = Fence::RefuseRevokedCaller, .refusalOpenEnd = true}},
    {"refuse_e1_grant_revoked_across_settlement", {.fence = Fence::RefuseRevokedGrant, .refusalOpenEnd = true}},
    {"refuse_e4_raw_marker_settle_or_ready", {.fence = Fence::RefuseRawMarker, .refusalOpenEnd = true}},
    {"refuse_e4_raw_clear_ready", {.fence = Fence::RefuseRawClear, .refusalOpenEnd = true}},
    {"refuse_e5_unspent_record", {.fence = Fence::RefuseUnspentRecord, .refusalOpenEnd = true}},
    {"refuse_e5_unspent_clear", {.fence = Fence::RefuseUnspentClear, .refusalOpenEnd = true}},
    {"refuse_e6_terminal_signer_overlap", {.fence = Fence::RefuseTerminalOverlap, .refusalOpenEnd = true}},
#if PB59_ADMISSION
    {"admit253_e5_record_refusals_then_spent_record", {.fence = Fence::AdmitRecord}},
    {"admit253_e1_settle_refusals_then_owner_settles", {.fence = Fence::AdmitSettleRefusals}},
    {"admit253_e1_caller_revoked_across_settlement", {.fence = Fence::AdmitRevokedCaller}},
    {"admit253_e1_status_grant_revoked_across_settlement", {.fence = Fence::AdmitRevokedStatusGrant}},
    {"admit253_e1_settlement_caller_changed_across_settlement", {.fence = Fence::AdmitSettlementCallerChanged}},
    {"admit253_e1_settlement_grant_expired_across_settlement", {.fence = Fence::AdmitSettlementGrantExpired}},
    {"admit253_e1_settlement_grant_revoked_across_settlement", {.fence = Fence::AdmitSettlementGrantRevoked}},
    {"admit253_e6_terminal_signer_overlap_before_settle", {.fence = Fence::AdmitTerminalOverlap}},
    {"admit253_e5_clear_refusals_then_spent_clear_to_ready", {.fence = Fence::AdmitClearChain}},
    {"e3_prior_marker_disposition_refusals_then_exact_success", {.fence = Fence::E3PriorDisposition}},
    {"e3_prior_receipt_mismatch_refusals_then_exact_success", {.fence = Fence::E3PriorMismatch}},
    {"e3_concurrent_clearances_one_marker", {.fence = Fence::E3ConcurrentClear}},
    {"e3_concurrent_same_clearance_approval", {.fence = Fence::E3ConcurrentSameApproval}},
    {"e3_ledger_write_locked_at_clearance_spend", {.fence = Fence::E3LedgerLocked}},
    {"e3_process_restart_after_marker_before_settlement",
        {.clear = Clear::Once, .fence = Fence::E3RestartAfterMarker}},
    {"e3_restart_between_each_stage_to_ready", {.fence = Fence::E3RestartChain}},
    {"e3_uncertain_clearance_spend_then_restart", {.fence = Fence::E3UncertainClearSpend}},
    {"e3_historical_clear_before_reconcile_not_inferred", {.fence = Fence::E3HistoricalClearBeforeReconcile}},
    {"f1_sibling_refused_while_first_pending_across_processes", {.clear = Clear::Once, .fence = Fence::F1CrossProcess}},
    {"f1_concurrent_distinct_approvals_separate_processes", {.fence = Fence::F1ConcurrentProcesses}},
    {"f1_still_held_retry_unknown_and_mismatch", {.fence = Fence::F1StillHeldRetry}},
    {"f1_lost_ack_after_commit_then_successful_sibling", {.fence = Fence::F1LostAckAfterCommit}},
#endif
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

// #232: a session swap armed to happen once the lease's transaction has inserted its marker, before COMMIT.
struct SessionSwap;
SessionSwap* commitSwap = nullptr;
SessionSwap* reviewSwap = nullptr;     // #243: swapped once the review is served, after BEGIN and before the INSERT
bool ApplyReviewSwap();
void ApplyArmedSwap(MySqlSession& root, ClearanceTransaction const& lease);

#if !PB59_ADMISSION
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
        {
            DriftAfterInsert();
            if (commitSwap)
                ApplyArmedSwap(*root, lease);
        }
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
        if (reviewSwap)
            ApplyReviewSwap();
        return FixtureReview(s, request, OperatorId);
    }
};

static_assert(MySqlRestartGrantSource<Source>);
#endif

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

#if !PB59_ADMISSION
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
#endif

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
#if !PB59_ADMISSION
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
#endif

void ForgePhase(Scenario const& s);
void FencePhase(Scenario const& s);

#if !PB59_ADMISSION
void Record(Scenario const& s)
{
    if (s.forge != Forge::None)
    {
        ForgePhase(s);
        return;
    }
    if (s.fence != Fence::None)
    {
        FencePhase(s);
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
#endif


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

#if !PB59_ADMISSION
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
#endif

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

#if !PB59_ADMISSION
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
#endif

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

#if !PB59_ADMISSION
void ClearPhase(Scenario const& s)
{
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
#endif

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

// ---- #228 physical fence (CS01 #80 7446631156, Codex #81 7446611740) ---------------------------------------------
//
// Real: MySqlRecoveryFence and BindPhysicalFence on the exact native marker transport, the operator's dedicated login,
// a dedicated observer login, performance_schema.threads, PROCESSLIST, the proxy faults, and every answer the server
// gives. SIMULATED: the primary attestation (server UUID and timeline) the fence is handed. There is one server here,
// so "another primary", "another incarnation" and "another timeline" are claims that the real server is asked to
// match, not other servers.

ClearanceDigest const FenceTimeline = Fill(0x7E), FenceExecutor = Fill(0x7D);
std::string const ObserverAccount = "pb59_fence_observer", ObserverId = "'pb59_fence_observer'@'localhost'";
std::string observerPassword;

std::string ServerUuid()
{
    return Scalar("SELECT @@global.server_uuid");
}

std::string OtherUuid()
{
    auto uuid = ServerUuid();
    uuid[0] = uuid[0] == 'a' ? 'b' : 'a';
    return uuid;
}

RP::MySqlRecoveryPrimary Primary(ClearanceDigest const& timeline = FenceTimeline, std::string uuid = ServerUuid())
{
    return {timeline, std::move(uuid)};
}

bool CreateObserver(bool threadsSelect)
{
    observerPassword = ProbePassword();
    return Admin().Raw("CREATE USER " + ObserverId + " IDENTIFIED BY '" + observerPassword + "'") &&
        (!threadsSelect || Admin().Raw("GRANT SELECT ON performance_schema.threads TO " + ObserverId));
}

enum class Link { Exact, AutocommitOff, InTransaction, ReconnectOn };

// A raw connection for the observer (its own login, no default schema) or for root.
MySqlCustodyConnection::Connection RawConnection(bool observer, Link link = Link::Exact,
    unsigned long* thread = nullptr)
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
    std::string const user = observer ? ObserverAccount : "root";
    if (!mysql_real_connect(mysql, nullptr, user.c_str(), observer ? observerPassword.c_str() : nullptr, nullptr, 0,
            socketPath.c_str(), 0))
    {
        Check(user + "_connection", false, std::to_string(mysql_errno(mysql)));
        mysql_close(mysql);
        return MySqlCustodyConnection::Connection(nullptr);
    }
    bool const reconnect = link == Link::ReconnectOn;
    mysql_options(mysql, MYSQL_OPT_RECONNECT, &reconnect);
    if (link == Link::AutocommitOff)
        Check("observer_autocommit_off", mysql_query(mysql, "SET autocommit = 0") == 0);
    if (link == Link::InTransaction)
        Check("observer_in_transaction", mysql_query(mysql, "START TRANSACTION") == 0);
    if (thread)
        *thread = mysql_thread_id(mysql);
    return MySqlCustodyConnection::Connection(mysql);
}

#if !PB59_ADMISSION
// The operator's dedicated lease with the exact native marker transport, not yet opened.
struct FencedWorker
{
    explicit FencedWorker(Scenario const& scenario, std::string const& socket = socketPath, bool require = false)
        : s(scenario), connection(OperatorConnection(s, socket, thread)),
          settings{Scope(), ClearanceTransaction{LeaseAllocator(), thread, 1},
              MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}, require},
          source(std::make_unique<Source>(Source{s, settings.lease})),
          transport(std::move(connection), settings, *source),
          execution{settings.lease, FenceExecutor, FenceTimeline}, raw(leaseHandle) {}

    Scenario const& s;
    unsigned long thread = 0;
    MySqlCustodyConnection::Connection connection;
    MySqlRestartGrantMarkerSettings settings;
    std::unique_ptr<Source> source;
    MySqlRestartGrantMarkerTransport<Source> transport;
    RP::ExecutionLease execution;
    MYSQL* raw;

    bool Bind(RP::MySqlRecoveryFence& fence, RP::MySqlRecoveryPrimary const& primary)
    {
        return transport.BindPhysicalFence(fence, execution, primary);
    }
    S Record(ClearanceDigest const& approval)
    {
        RestartGrantMarker marker(transport);
        return marker.Record({Scope(), Root, approval});
    }
    bool Close()
    {
        transport.Abandon();
        return LeaseGone(thread);
    }
};
#endif

bool ThreadGoneWithin(unsigned long thread, int milliseconds)
{
    for (int waited = 0; waited <= milliseconds; waited += 100)
    {
        if (Scalar("SELECT COUNT(*) FROM performance_schema.threads WHERE PROCESSLIST_ID = " +
                std::to_string(thread)) == "0")
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

#if !PB59_ADMISSION
void FenceBindRecordTerminated(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    Emit("observer_grants", true, Lines(Admin(), "SHOW GRANTS FOR " + ObserverId));
    auto const primary = Primary();
    Check("attested_primary_is_this_server", primary.Valid(), primary.serverUuid);
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s);
    Check("unbound_fence_does_not_confirm", !fence.ConfirmTerminated(worker.execution, primary));
    Check("pre_begin_bind_positive", worker.Bind(fence, primary));
    Check("bound_live_worker_not_terminated", !fence.ConfirmTerminated(worker.execution, primary));
    Check("second_bind_refused", !worker.Bind(fence, primary));
    auto const status = worker.Record(ApprovalA);
    Check("native_record_after_bind", status == S::RecordedDurably, Name(status));
    Check("worker_thread_gone", LeaseGone(worker.thread));
    Check("after_close_absent_confirms_terminated", fence.ConfirmTerminated(worker.execution, primary));
    // Claims that differ from what was bound (simulated attestations) are refused without a lookup.
    auto other = worker.execution;
    other.executor = Fill(0x7C);
    Check("other_execution_identity_not_confirmed", !fence.ConfirmTerminated(other, primary));
    Check("other_primary_uuid_not_confirmed", !fence.ConfirmTerminated(worker.execution,
        Primary(FenceTimeline, OtherUuid())));
    Check("other_timeline_not_confirmed", !fence.ConfirmTerminated(worker.execution, Primary(Fill(0x7F))));
    Check("bound_claim_still_confirms", fence.ConfirmTerminated(worker.execution, primary));
}

void FenceNoThreadsSelect(Scenario const& s)
{
    Check("observer_created_without_grants", CreateObserver(false));
    {
        auto probe = RawConnection(true);
        unsigned const error = probe && mysql_query(probe.get(), "SELECT COUNT(*) FROM performance_schema.threads")
            ? mysql_errno(probe.get()) : 0;
        Check("observer_threads_read_denied", error == 1142, std::to_string(error));
    }
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s);
    Check("bind_refused_without_threads_select", !worker.Bind(fence, primary));
    // #232: a refused bind now gates the native lease before BEGIN (at #228 this recorded durably).
    auto const status = worker.Record(ApprovalA);
    Check("refused_bind_gates_native_record", status == S::Unconfirmed, Name(status));
    Check("approval_a_not_consumed", Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = "
        + Hex(ApprovalA)) == "0");
    Check("worker_thread_gone", LeaseGone(worker.thread));
    Check("unbound_fence_never_confirms", !fence.ConfirmTerminated(worker.execution, primary));
}

std::string ObserverSessions()
{
    return Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER = '" + ObserverAccount + "'");
}

void FenceLookupRevokedAfterBind(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s);
    Check("pre_begin_bind_positive", worker.Bind(fence, primary));
    Check("threads_select_revoked", Admin().Raw("REVOKE SELECT ON performance_schema.threads FROM " + ObserverId));
    Check("worker_closed", worker.Close());
    Check("failed_lookup_not_terminated", !fence.ConfirmTerminated(worker.execution, primary));
    Check("failed_lookup_closes_observer", ObserverSessions() == "0", ObserverSessions());
    Check("threads_select_regranted", Admin().Raw("GRANT SELECT ON performance_schema.threads TO " + ObserverId));
    Check("lost_observer_never_confirms_after_regrant", !fence.ConfirmTerminated(worker.execution, primary));
}

void FenceObserverLost(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    unsigned long observer = 0;
    RP::MySqlRecoveryFence fence(RawConnection(true, Link::Exact, &observer), primary);
    FencedWorker worker(s);
    Check("pre_begin_bind_positive", worker.Bind(fence, primary));
    Check("observer_killed", Admin().Raw("KILL CONNECTION " + std::to_string(observer)) && LeaseGone(observer));
    Check("worker_closed", worker.Close());
    Check("lost_observer_not_terminated", !fence.ConfirmTerminated(worker.execution, primary));
    RP::MySqlRecoveryFence replacement(RawConnection(true), primary);
    Check("replacement_observer_cannot_confirm_unbound_execution",
        !replacement.ConfirmTerminated(worker.execution, primary));
}

void FenceWrongPrimary(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    auto attempt = [&](char const* name, RP::MySqlRecoveryPrimary const& attested,
                       RP::MySqlRecoveryPrimary const& claimed, std::optional<ClearanceDigest> timeline) {
        RP::MySqlRecoveryFence fence(RawConnection(true), attested);
        FencedWorker worker(s);
        if (timeline)
            worker.execution.timeline = *timeline;
        bool const bound = worker.Bind(fence, claimed);
        Check(name, !bound, "worker connection " + std::to_string(worker.thread));
        Check("worker_closed", worker.Close());
    };
    // The worker's and observer's numeric connection IDs are this server's own; only the primary identity differs.
    attempt("other_primary_same_connection_id_bind_refused", Primary(FenceTimeline, OtherUuid()),
        Primary(FenceTimeline, OtherUuid()), std::nullopt);
    attempt("bind_claim_differs_from_attested_primary_refused", primary, Primary(FenceTimeline, OtherUuid()),
        std::nullopt);
    attempt("execution_timeline_differs_from_primary_refused", primary, primary, Fill(0x7F));
    auto shortUuid = primary;
    shortUuid.serverUuid.pop_back();
    attempt("malformed_primary_uuid_refused", shortUuid, shortUuid, std::nullopt);

    // Bound under another (attested) timeline or incarnation: the original lineage cannot confirm it.
    auto const other = Primary(Fill(0x7F));
    RP::MySqlRecoveryFence fence(RawConnection(true), other);
    FencedWorker worker(s);
    worker.execution.timeline = other.timeline;
    Check("bind_under_other_attested_timeline", worker.Bind(fence, other));
    Check("worker_closed", worker.Close());
    Check("other_lineage_not_confirmed_as_original", !fence.ConfirmTerminated(worker.execution, primary));
    Check("same_lineage_confirms", fence.ConfirmTerminated(worker.execution, other));
}

// A worker login held directly, so the fence's own Bind is exercised without the transport's lease-equality check.
struct DirectWorker
{
    explicit DirectWorker(Scenario const& s) : connection(OperatorConnection(s, socketPath, thread)) {}
    unsigned long thread = 0;
    MySqlCustodyConnection connection;
    RP::ExecutionLease Execution(std::uint64_t id) const
    {
        return {ClearanceTransaction{LeaseAllocator(), id, 1}, FenceExecutor, FenceTimeline};
    }
    bool Close()
    {
        connection.Close();
        return LeaseGone(thread);
    }
};

std::string ConnectionIdOf(MYSQL* raw)
{
    std::string reported;
    if (mysql_query(raw, "SELECT CONNECTION_ID()") == 0)
        if (MYSQL_RES* result = mysql_store_result(raw))
        {
            if (MYSQL_ROW row = mysql_fetch_row(result))
                reported = row[0] ? row[0] : "";
            mysql_free_result(result);
        }
    return reported;
}

void FenceIdentitySpoofed(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    {
        // The execution names the observer's own connection.
        unsigned long observer = 0;
        RP::MySqlRecoveryFence fence(RawConnection(true, Link::Exact, &observer), primary);
        DirectWorker worker(s);
        Check("execution_naming_observer_refused", !fence.Bind(worker.connection, worker.Execution(observer),
            primary));
        Check("worker_closed", worker.Close());
    }
    {
        // The execution names another live operator session; the positive control binds the worker's own.
        DirectWorker other(s), worker(s);
        RP::MySqlRecoveryFence fence(RawConnection(true), primary), control(RawConnection(true), primary);
        Check("execution_naming_other_live_session_refused", !fence.Bind(worker.connection,
            worker.Execution(other.thread), primary));
        DirectWorker own(s);
        Check("direct_bind_positive_control", control.Bind(own.connection, own.Execution(own.thread), primary));
        Check("workers_closed", other.Close() && worker.Close() && own.Close());
    }

    // pseudo_thread_id needs SESSION_VARIABLES_ADMIN (root here): CONNECTION_ID() then names the victim.
    {
        MySqlSession root(socketPath, Custody, Expected());
        Emit("operator_roles_lack_session_variables_admin", true, Lines(root, "SELECT COUNT(*) FROM "
            "information_schema.USER_PRIVILEGES WHERE GRANTEE LIKE '%pb59_restart%' AND PRIVILEGE_TYPE IN "
            "('SESSION_VARIABLES_ADMIN', 'SYSTEM_VARIABLES_ADMIN', 'SUPER')"));
    }
    DirectWorker victim(s);
    std::string const set = "SET SESSION pseudo_thread_id = " + std::to_string(victim.thread);
    unsigned long impostorThread = 0;
    auto handle = RawConnection(false, Link::Exact, &impostorThread);
    MYSQL* raw = handle.get();
    MySqlCustodyConnection impostor(std::move(handle));
    bool const spoofed = raw && mysql_query(raw, set.c_str()) == 0;
    std::string const reported = spoofed ? ConnectionIdOf(raw) : "";
    Check("impostor_connection_id_reports_victim", reported == std::to_string(victim.thread),
        reported + " real=" + std::to_string(impostorThread));
    RP::MySqlRecoveryFence whileLive(RawConnection(true), primary);
    Check("impostor_bind_refused_while_victim_live", !whileLive.Bind(impostor, victim.Execution(victim.thread),
        primary));

    // A genuine bind on the victim; the victim ends while another impostor claims its ID.
    RP::MySqlRecoveryFence genuine(RawConnection(true), primary);
    Check("genuine_victim_bind", genuine.Bind(victim.connection, victim.Execution(victim.thread), primary));
    auto second = RawConnection(false);
    MYSQL* secondRaw = second.get();
    MySqlCustodyConnection late(std::move(second));
    Check("victim_closed", victim.Close());
    bool const respoofed = secondRaw && mysql_query(secondRaw, set.c_str()) == 0 &&
        ConnectionIdOf(secondRaw) == std::to_string(victim.thread);
    Check("impostor_claims_ended_victim_id", respoofed);
    Check("impostor_claim_does_not_keep_ended_victim_live", genuine.ConfirmTerminated(victim.Execution(victim.thread),
        primary));
    RP::MySqlRecoveryFence afterVictim(RawConnection(true), primary);
    Check("impostor_bind_refused_after_victim_ended", !afterVictim.Bind(late, victim.Execution(victim.thread),
        primary));

    // The ended execution's identifier presented again: to a fresh fence, to the fence on a new worker, and to the
    // native transport of a new lease.
    RP::MySqlRecoveryFence fresh(RawConnection(true), primary);
    Check("ended_execution_not_confirmed_by_fresh_fence", !fresh.ConfirmTerminated(victim.Execution(victim.thread),
        primary));
    DirectWorker next(s);
    RP::MySqlRecoveryFence nextFence(RawConnection(true), primary);
    Check("ended_execution_id_on_new_worker_refused_by_fence", !nextFence.Bind(next.connection,
        next.Execution(victim.thread), primary));
    FencedWorker lease(s);
    RP::MySqlRecoveryFence leaseFence(RawConnection(true), primary);
    Check("ended_execution_refused_by_native_lease", !lease.transport.BindPhysicalFence(leaseFence,
        victim.Execution(victim.thread), primary));
    Emit("connection_ids_increase_no_reuse_observed", next.thread > victim.thread,
        std::to_string(victim.thread) + " -> " + std::to_string(next.thread));
    Check("workers_closed", next.Close() && lease.Close());
}

void FenceSessionStates(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    for (auto [name, link] : {std::pair{"observer_autocommit_off_bind_refused", Link::AutocommitOff},
             std::pair{"observer_in_transaction_bind_refused", Link::InTransaction},
             std::pair{"observer_reconnect_on_bind_refused", Link::ReconnectOn}})
    {
        RP::MySqlRecoveryFence fence(RawConnection(true, link), primary);
        FencedWorker worker(s);
        Check(name, !worker.Bind(fence, primary));
        Check("worker_closed", worker.Close());
    }
    {
        Scenario inTransaction = s;
        inTransaction.session = Session::InTransaction;
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(inTransaction);
        Check("worker_in_transaction_bind_refused", !worker.Bind(fence, primary));
        Check("worker_closed", worker.Close());
    }
    {
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s);
        Check("worker_opened", worker.transport.Open(Scope()).has_value());
        Check("bind_after_begin_refused", !worker.Bind(fence, primary));
        Check("worker_closed", worker.Close());
    }
}

// The COMMIT's outcome is uncertain to the client either way; the worker's server thread ends either way.
void FenceUncertainCommit(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s, grantSocket);
    Check("pre_begin_bind_positive_through_proxy", worker.Bind(fence, primary));
    auto const status = worker.Record(ApprovalA);
    Check("record_outcome_unconfirmed", status == S::Unconfirmed, Name(status));
    Check("worker_thread_gone", LeaseGone(worker.thread));
    Check("terminated_regardless_of_commit_outcome", fence.ConfirmTerminated(worker.execution, primary));
    Emit("approval_a_spent", true, Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = " +
        Hex(ApprovalA)));
}

// The client closes its socket while the server thread is still executing.
void FenceClientClosedServerRunning(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s);
    Check("pre_begin_bind_positive", worker.Bind(fence, primary));
    std::string const sleep = "SELECT SLEEP(3)";
    Check("worker_statement_sent", mysql_send_query(worker.raw, sleep.data(), sleep.size()) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    worker.transport.Abandon();   // mysql_close: the client is gone
    std::string const running = Scalar("SELECT CONCAT_WS('|', COMMAND, INFO) FROM information_schema.PROCESSLIST "
        "WHERE ID = " + std::to_string(worker.thread));
    Check("server_thread_still_running_after_client_close", running.find("SLEEP") != std::string::npos, running);
    Check("client_closed_server_running_not_terminated", !fence.ConfirmTerminated(worker.execution, primary));
    Check("server_thread_ends", ThreadGoneWithin(worker.thread, 8000));
    Check("terminated_after_server_thread_ends", fence.ConfirmTerminated(worker.execution, primary));
}
#endif

// ---- #232 fence enforcement (CS01 #80 7457273006, Codex #81 7446932286) ---------------------------------------------
//
// Real: the exact #232 transports (requirePhysicalFence, BindPhysicalFence, Begin and Commit with the bound
// PS_CURRENT_THREAD_ID), the operator's and clearer's dedicated logins, the observer, performance_schema statement
// history, and every answer the server gives. SIMULATED: a session swap under an unchanged client handle. The test
// duplicates a donor session's socket onto the lease's descriptor in this process, standing in for anything that
// changes the physical server session behind the handle. The donor is a second operator login; it can claim the
// lease's CONNECTION_ID() only because this case grants the operator SESSION_VARIABLES_ADMIN, which the operator
// roles do not hold. As before, the primary attestation is simulated.

std::string const OperatorGrantee = "'" + OperatorAccount + "'@'localhost'";

std::string RawScalar(MYSQL* raw, std::string const& sql)
{
    std::string value;
    if (raw && mysql_query(raw, sql.c_str()) == 0)
        if (MYSQL_RES* result = mysql_store_result(raw))
        {
            if (MYSQL_ROW row = mysql_fetch_row(result))
                value = row[0] ? row[0] : "NULL";
            mysql_free_result(result);
        }
    return value;
}

std::string Consumed(ClearanceDigest const& approval)
{
    return Scalar("SELECT consumed FROM pb59_test_restart_approval WHERE approval_digest = " + Hex(approval));
}

std::string PsThreadOf(unsigned long connection)
{
    return Scalar("SELECT IFNULL(MAX(THREAD_ID), 0) FROM performance_schema.threads WHERE PROCESSLIST_ID = " +
        std::to_string(connection));
}

bool StatementHistory(bool enabled)
{
    return Admin().Raw(std::string("UPDATE performance_schema.setup_consumers SET ENABLED = '") +
        (enabled ? "YES" : "NO") + "' WHERE NAME = 'events_statements_history_long'");
}

std::string HistoryMark(std::string const& psThread)
{
    return Scalar("SELECT IFNULL(MAX(EVENT_ID), 0) FROM performance_schema.events_statements_history_long WHERE "
        "THREAD_ID = " + psThread);
}

// What a session ran after `mark`: prepared-statement executions (performance_schema records no text for them, so
// the count is the evidence; each comes with its Prepare and Close stmt), BEGINs, COMMITs, all statements but the
// final Quit, and their names.
struct Ran
{
    int executes = 0, begins = 0, commits = 0, total = 0;
    std::string text;
};

Ran RanSince(std::string const& psThread, std::string const& mark)
{
    std::string const where = " FROM performance_schema.events_statements_history_long WHERE THREAD_ID = " +
        psThread + " AND EVENT_ID > " + mark;
    std::string const counts = Scalar("SELECT CONCAT_WS('|', IFNULL(SUM(EVENT_NAME = 'statement/com/Execute'), 0), "
        "IFNULL(SUM(EVENT_NAME = 'statement/sql/begin'), 0), IFNULL(SUM(EVENT_NAME = 'statement/sql/commit'), 0), "
        "IFNULL(SUM(EVENT_NAME <> 'statement/com/Quit'), 0))" + where);
    Ran ran;
    std::sscanf(counts.c_str(), "%d|%d|%d|%d", &ran.executes, &ran.begins, &ran.commits, &ran.total);
    ran.text = Scalar("SELECT IFNULL(GROUP_CONCAT(CONCAT(SUBSTRING_INDEX(EVENT_NAME, '/', -1), ':', "
        "LEFT(IFNULL(SQL_TEXT, ''), 48)) ORDER BY EVENT_ID SEPARATOR ' ; '), '')" + where);
    return ran;
}

// The donor: a second operator login that claims the lease's CONNECTION_ID(), optionally inside its own transaction.
// After Apply() the lease's client handle talks to the donor's server session; the lease's original session stays
// open (and unreachable) until EndOriginal(). The donor's MYSQL is leaked on purpose: closing it would send COM_QUIT
// on the session the lease now uses.
struct SessionSwap
{
    explicit SessionSwap(MYSQL* handle) : lease(handle) {}

    MYSQL* lease = nullptr;
    MYSQL* donor = nullptr;
    int saved = -1;
    unsigned long donorThread = 0;
    std::string donorPs, mark;
    bool armed = false, done = false, applied = false;

    bool Prepare(Scenario const& s, unsigned long leaseThread, bool inTransaction)
    {
        MYSQL* const keep = leaseHandle;
        donor = OperatorConnection(s, socketPath, donorThread).release();
        leaseHandle = keep;
        std::string const claim = "SET SESSION pseudo_thread_id = " + std::to_string(leaseThread);
        bool ok = donor && mysql_query(donor, claim.c_str()) == 0;
        if (ok && inTransaction)
            ok = mysql_query(donor, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") == 0 &&
                mysql_query(donor, "START TRANSACTION READ WRITE") == 0;
        donorPs = RawScalar(donor, "SELECT PS_CURRENT_THREAD_ID()");
        return ok && RawScalar(donor, "SELECT CONNECTION_ID()") == std::to_string(leaseThread);
    }

    bool Apply()
    {
        done = true;
        mark = HistoryMark(donorPs);
        int const leaseFd = lease->net.fd;
        saved = ::dup(leaseFd);
        applied = saved >= 0 && ::dup2(donor->net.fd, leaseFd) == leaseFd;
        return applied;
    }

    bool EndOriginal() { return saved >= 0 && ::close(std::exchange(saved, -1)) == 0; }
    void EndDonor() { if (donor) ::close(donor->net.fd); }
};

void ApplyArmedSwap(MySqlSession& root, ClearanceTransaction const& lease)
{
    if (commitSwap->armed && !commitSwap->done && RowsModified(root, lease, 1))
        commitSwap->Apply();
}

#if !PB59_ADMISSION
std::string LiveSessions(unsigned long connection)
{
    return Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID = " + std::to_string(connection));
}

// Requiring the fence without binding it refuses before BEGIN, through the public entry points and the transport.
void Fence232GatewayAbsentBind(Scenario const& s)
{
    Check("history_long_enabled", StatementHistory(true));
    {
        unsigned long thread = 0;
        auto connection = OperatorConnection(s, socketPath, thread);
        std::string const ps = PsThreadOf(thread), mark = HistoryMark(ps);
        MySqlRestartGrantMarkerSettings settings{Scope(), ClearanceTransaction{LeaseAllocator(), thread, 1},
            MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}, true};
        Source source{s, settings.lease};
        auto const status = RecordMySqlRestartGrantMarker(std::move(connection), std::move(settings), source,
            RestartGrantMarkerRequest{Scope(), Root, ApprovalA});
        Check("entry_point_marker_without_bind_refused", status == S::Unconfirmed, Name(status));
        Check("marker_review_never_served", !source.reviewServed);
        Check("marker_lease_closed", LeaseGone(thread));
        auto const ran = RanSince(ps, mark);
        Check("marker_lease_ran_no_statement", ran.total == 0, ran.text);
    }
    {
        unsigned long thread = 0;
        auto connection = ClearerConnection(s, socketPath, thread);
        std::string const ps = PsThreadOf(thread), mark = HistoryMark(ps);
        auto settings = ClearSettings(s, thread);
        settings.requirePhysicalFence = true;
        ClearSource source{s, settings.lease, ApprovalA};
        auto const status = ClearMySqlRestartGrant(std::move(connection), std::move(settings), source,
            RestartGrantClearanceRequest{Scope(), Root, ApprovalC});
        Check("entry_point_clearance_without_bind_refused", status != CS::ClearedDurably, Name(status));
        Check("clearance_review_never_served", !source.reviewServed);
        Check("clearance_lease_closed", LeaseGone(thread));
        auto const ran = RanSince(ps, mark);
        Check("clearance_lease_ran_no_statement", ran.total == 0, ran.text);
    }
    {
        FencedWorker worker(s, socketPath, true);
        auto const status = worker.Record(ApprovalB);
        Check("transport_requiring_fence_without_bind_refused", status == S::Unconfirmed, Name(status));
        Check("transport_lease_closed", LeaseGone(worker.thread));
    }
    Check("approvals_a_b_c_not_consumed", Consumed(ApprovalA) + Consumed(ApprovalB) + Consumed(ApprovalC) == "000");
    Check("history_long_restored", StatementHistory(false));
}

// A bind that was attempted and refused gates admission whether or not the settings require the fence.
void Fence232FailedBindGates(Scenario const& s)
{
    Check("observer_created_without_grants", CreateObserver(false));
    auto const primary = Primary();
    for (bool const require : {false, true})
    {
        std::string const label = require ? "required" : "not_required";
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s, socketPath, require);
        Check(label + "_bind_refused_without_threads_select", !worker.Bind(fence, primary));
        Check(label + "_second_bind_attempt_refused", !worker.Bind(fence, primary));
        auto const status = worker.Record(require ? ApprovalB : ApprovalA);
        Check(label + "_failed_bind_gates_record", status == S::Unconfirmed, Name(status));
        Check(label + "_lease_closed", LeaseGone(worker.thread));
    }
    Check("observer_granted_threads_select", Admin().Raw("GRANT SELECT ON performance_schema.threads TO " +
        ObserverId));
    {
        // A working observer, but the execution names another lease: the transport refuses before the fence binds.
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s, socketPath, true);
        auto other = worker.execution;
        other.transaction.connection += 1000;
        Check("bind_for_other_lease_refused", !worker.transport.BindPhysicalFence(fence, other, primary));
        auto const status = worker.Record(ApprovalC);
        Check("mismatched_execution_gates_record", status == S::Unconfirmed, Name(status));
        Check("mismatched_lease_closed", LeaseGone(worker.thread));
    }
    Check("approvals_not_consumed", Consumed(ApprovalA) + Consumed(ApprovalB) + Consumed(ApprovalC) == "000");
}

// With the fence required and bound, the marker records and the clearance releases, each on its own fenced lease.
void Fence232GatewayBoundRecordAndClear(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    {
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s, socketPath, true);
        Check("gateway_marker_bind", worker.Bind(fence, primary));
        auto const status = worker.Record(ApprovalA);
        Check("gateway_bound_marker_recorded", status == S::RecordedDurably, Name(status));
        Check("marker_lease_gone", LeaseGone(worker.thread));
        Check("marker_execution_confirmed_terminated", fence.ConfirmTerminated(worker.execution, primary));
    }
    unsigned long thread = 0;
    auto connection = ClearerConnection(s, socketPath, thread);
    auto settings = ClearSettings(s, thread);
    settings.requirePhysicalFence = true;
    ClearSource source{s, settings.lease, ApprovalA};
    RestartGrantDetail::MySqlRestartGrantClearanceTransport<ClearSource> transport(std::move(connection), settings,
        source);
    RP::ExecutionLease const execution{settings.lease, Fill(0x7B), FenceTimeline};
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    Check("gateway_clearance_bind", transport.BindPhysicalFence(fence, execution, primary));
    RestartGrantClearance clearance(transport);
    auto const status = clearance.Clear(RestartGrantClearanceRequest{Scope(), Root, ApprovalC});
    Check("gateway_bound_clearance_cleared", status == CS::ClearedDurably, Name(status));
    Check("clearance_lease_gone", LeaseGone(thread));
    Check("clearance_execution_confirmed_terminated", fence.ConfirmTerminated(execution, primary));
    Check("approvals_a_c_consumed", Consumed(ApprovalA) + Consumed(ApprovalC) == "11");
}

bool SwapSetup()
{
    return CreateObserver(true) && StatementHistory(true) &&
        Admin().Raw("GRANT SESSION_VARIABLES_ADMIN ON *.* TO " + OperatorGrantee);
}

bool SwapTeardown()
{
    return Admin().Raw("REVOKE SESSION_VARIABLES_ADMIN ON *.* FROM " + OperatorGrantee) && StatementHistory(false);
}

// The donor claims the lease's CONNECTION_ID() and is a different physical session; the lease's original session is
// still live, so the HARNESS source's PROCESSLIST attestation keeps passing.
void CheckDonor(std::string const& label, SessionSwap const& swap, unsigned long leaseThread, bool prepared)
{
    std::string const leasePs = PsThreadOf(leaseThread);
    Check(label + "_donor_claims_lease_connection_id", prepared, std::to_string(swap.donorThread) + " claims " +
        std::to_string(leaseThread));
    Check(label + "_donor_is_another_physical_session", swap.donorPs != leasePs && leasePs != "0",
        swap.donorPs + " vs " + leasePs);
}

void Fence232DriftBeforeBegin(Scenario const& s)
{
    Check("swap_setup", SwapSetup());
    auto const primary = Primary();
    {
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s, socketPath, true);
        Check("fenced_bind_before_begin", worker.Bind(fence, primary));
        SessionSwap swap(worker.raw);
        CheckDonor("fenced", swap, worker.thread, swap.Prepare(s, worker.thread, false));
        Check("fenced_swap_applied", swap.Apply());
        auto const status = worker.Record(ApprovalA);
        Check("fenced_drift_before_begin_refused", status == S::Unconfirmed, Name(status));
        auto const ran = RanSince(swap.donorPs, swap.mark);
        // Begin reads CONNECTION_ID() (spoofed, matches) and then PS_CURRENT_THREAD_ID() (differs), and stops.
        Check("fenced_refused_at_physical_check_before_start_transaction",
            ran.executes == 2 && ran.total == 3 * ran.executes && ran.begins == 0 && ran.commits == 0, ran.text);
        Check("fenced_approval_a_not_consumed", Consumed(ApprovalA) == "0");
        Check("fenced_original_session_still_live", LiveSessions(worker.thread) == "1");
        Check("fenced_original_session_ended", swap.EndOriginal() && ThreadGoneWithin(worker.thread, 5000));
        Check("fenced_donor_session_ended", ThreadGoneWithin(swap.donorThread, 5000));
        swap.EndDonor();
    }
    {
        // Control: the same swap on a lease without the fence. CONNECTION_ID() alone accepts the donor.
        FencedWorker worker(s);
        SessionSwap swap(worker.raw);
        CheckDonor("unfenced", swap, worker.thread, swap.Prepare(s, worker.thread, false));
        Check("unfenced_swap_applied", swap.Apply());
        auto const status = worker.Record(ApprovalB);
        Check("CHARACTERIZATION_unfenced_swapped_session_records", status == S::RecordedDurably, Name(status));
        auto const ran = RanSince(swap.donorPs, swap.mark);
        Check("unfenced_donor_began_and_committed", ran.begins >= 1 && ran.commits >= 1, ran.text);
        Check("unfenced_marker_written_by_donor_session", Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker "
            "WHERE review_digest = " + Hex(ApprovalB)) == "1");
        Check("unfenced_original_session_ran_nothing_and_ends", LiveSessions(worker.thread) == "1" &&
            swap.EndOriginal() && ThreadGoneWithin(worker.thread, 5000));
        Check("unfenced_donor_session_ended", ThreadGoneWithin(swap.donorThread, 5000));
        swap.EndDonor();
    }
    Check("swap_teardown", SwapTeardown());
}

void Fence232DriftBeforeCommit(Scenario const& s, bool fenced)
{
    Check("swap_setup", SwapSetup());
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    FencedWorker worker(s, socketPath, fenced);
    if (fenced)
        Check("fenced_bind_before_begin", worker.Bind(fence, primary));
    SessionSwap swap(worker.raw);
    CheckDonor("commit", swap, worker.thread, swap.Prepare(s, worker.thread, true));
    swap.armed = true;
    commitSwap = &swap;
    auto const status = worker.Record(ApprovalA);
    commitSwap = nullptr;
    Check("swap_applied_after_marker_insert_before_commit", swap.done && swap.applied);
    auto const ran = RanSince(swap.donorPs, swap.mark);
    // The lease's original session still holds the uncommitted marker.
    auto const held = Scalar("SELECT IFNULL(MAX(trx_rows_modified), -1) FROM information_schema.INNODB_TRX WHERE "
        "trx_mysql_thread_id = " + std::to_string(worker.thread));
    Check("original_session_holds_uncommitted_marker", held == "1", held);
    Check("approval_a_consumed", Consumed(ApprovalA) == "1");
    if (fenced)
    {
        Check("fenced_drift_before_commit_refused", status == S::Unconfirmed, Name(status));
        // CommitLocked's Verify, then Commit's CONNECTION_ID() (spoofed, matches) and PS_CURRENT_THREAD_ID() (differs).
        Check("fenced_refused_at_physical_check_without_commit",
            ran.executes == 3 && ran.total == 3 * ran.executes && ran.commits == 0, ran.text);
    }
    else
    {
        // #241 DEFECT (RecordedDurably, COMMIT on the donor) flipped by #243: the unfenced lease pinned its thread at
        // BEGIN, so Commit's PS_CURRENT_THREAD_ID() differs and nothing is committed.
        Check("FLIPPED_unfenced_swapped_commit_refused", status == S::Unconfirmed, Name(status));
        Check("FLIPPED_unfenced_refused_at_physical_check_without_commit",
            ran.executes == 3 && ran.total == 3 * ran.executes && ran.commits == 0, ran.text);
    }
    Check("original_session_ended", swap.EndOriginal() && ThreadGoneWithin(worker.thread, 5000));
    Check("donor_session_ended", ThreadGoneWithin(swap.donorThread, 5000));
    swap.EndDonor();
    Check("swap_teardown", SwapTeardown());
}

// ---- #243 pinned transport identity (CS01 #80 7457976636) -----------------------------------------------------

bool ApplyReviewSwap()
{
    return reviewSwap->armed && !reviewSwap->done && reviewSwap->Apply();
}

// The swap happens after START TRANSACTION, once the review has consumed the approval, before the marker INSERT.
void Fence243DriftBeforeInsert(Scenario const& s)
{
    Check("swap_setup", SwapSetup());    // also creates the fence observer
    auto const primary = Primary();
    for (bool const fenced : {false, true})
    {
        std::string const label = fenced ? "fenced" : "unfenced";
        ClearanceDigest const approval = fenced ? ApprovalB : ApprovalA;
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        FencedWorker worker(s, socketPath, fenced);
        if (fenced)
            Check(label + "_bind_before_begin", worker.Bind(fence, primary));
        SessionSwap swap(worker.raw);
        CheckDonor(label, swap, worker.thread, swap.Prepare(s, worker.thread, false));
        swap.armed = true;
        reviewSwap = &swap;
        auto const status = worker.Record(approval);
        reviewSwap = nullptr;
        Check(label + "_swap_applied_after_begin", swap.done && swap.applied);
        Check(label + "_drift_before_insert_refused", status == S::Unconfirmed, Name(status));
        auto const ran = RanSince(swap.donorPs, swap.mark);
        Emit(label + "_donor_statements", true, std::to_string(ran.executes) + " " + ran.text);
        Check(label + "_donor_began_nothing_committed_nothing", ran.begins == 0 && ran.commits == 0, ran.text);
        // The original session has written no row (-1: no InnoDB transaction row yet; INNODB_TRX lags up to 100 ms).
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        auto const held = Scalar("SELECT IFNULL(MAX(trx_rows_modified), -1) FROM information_schema.INNODB_TRX WHERE "
            "trx_mysql_thread_id = " + std::to_string(worker.thread));
        Check(label + "_original_session_wrote_nothing", held == "0" || held == "-1", held);
        Check(label + "_approval_consumed_by_review", Consumed(approval) == "1");
        Check(label + "_original_session_ended", swap.EndOriginal() && ThreadGoneWithin(worker.thread, 5000));
        Check(label + "_donor_session_ended", ThreadGoneWithin(swap.donorThread, 5000));
        swap.EndDonor();
    }
    Check("swap_teardown", SwapTeardown());
}

// The public entry points with a trusted pre-BEGIN binding (new in #243).
void Fence243EntryPointBinding(Scenario const& s)
{
    Check("observer_created_threads_select_only", CreateObserver(true));
    auto const primary = Primary();
    auto const markerSettings = [&](unsigned long thread) {
        return MySqlRestartGrantMarkerSettings{Scope(), ClearanceTransaction{LeaseAllocator(), thread, 1},
            MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}, true};
    };
    {
        // A binding whose execution names another lease: the entry point refuses before any statement.
        unsigned long thread = 0;
        auto connection = OperatorConnection(s, socketPath, thread);
        auto settings = markerSettings(thread);
        Source source{s, settings.lease};
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        RP::ExecutionLease other{settings.lease, FenceExecutor, FenceTimeline};
        other.transaction.connection += 1000;
        auto const status = RecordMySqlRestartGrantMarker(std::move(connection), settings, source,
            RestartGrantMarkerRequest{Scope(), Root, ApprovalB}, MySqlRestartFenceBinding{fence, other, primary});
        Check("entry_point_refused_binding_unconfirmed", status == S::Unconfirmed, Name(status));
        Check("entry_point_refused_binding_lease_closed", LeaseGone(thread));
        Check("entry_point_refused_binding_approval_b_unconsumed", Consumed(ApprovalB) == "0");
    }
    {
        unsigned long thread = 0;
        auto connection = OperatorConnection(s, socketPath, thread);
        auto settings = markerSettings(thread);
        Source source{s, settings.lease};
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        RP::ExecutionLease const execution{settings.lease, FenceExecutor, FenceTimeline};
        auto const status = RecordMySqlRestartGrantMarker(std::move(connection), settings, source,
            RestartGrantMarkerRequest{Scope(), Root, ApprovalA}, MySqlRestartFenceBinding{fence, execution, primary});
        Check("entry_point_bound_marker_recorded", status == S::RecordedDurably, Name(status));
        Check("entry_point_marker_lease_gone", LeaseGone(thread));
        Check("entry_point_marker_execution_terminated", fence.ConfirmTerminated(execution, primary));
    }
    {
        unsigned long thread = 0;
        auto connection = ClearerConnection(s, socketPath, thread);
        auto settings = ClearSettings(s, thread);
        settings.requirePhysicalFence = true;
        ClearSource source{s, settings.lease, ApprovalA};
        RP::MySqlRecoveryFence fence(RawConnection(true), primary);
        RP::ExecutionLease const execution{settings.lease, Fill(0x7B), FenceTimeline};
        auto const status = ClearMySqlRestartGrant(std::move(connection), settings, source,
            RestartGrantClearanceRequest{Scope(), Root, ApprovalC},
            MySqlRestartFenceBinding{fence, execution, primary});
        Check("entry_point_bound_clearance_cleared", status == CS::ClearedDurably, Name(status));
        Check("entry_point_clearance_lease_gone", LeaseGone(thread));
        Check("entry_point_clearance_execution_terminated", fence.ConfirmTerminated(execution, primary));
    }
    Check("approvals_a_c_consumed_b_not", Consumed(ApprovalA) + Consumed(ApprovalB) + Consumed(ApprovalC) == "101");
}
#endif

// ---- #240 status owner (CS01 #80 7457976636) ------------------------------------------------------------------
//
// REAL: MySQL 8.0.46 (the recorded marker, the fenced worker, the fence and status observer logins and their
// grants, KILL and REVOKE), the exact MySqlRecoveryStatusOwner, DurableRecoveryStatusSource, MySqlCustodyObserver and
// native restart snapshot, the SQLite approval ledger (DurableApprovalLedger on a file the runner initializes), and
// Ed25519 over OpenSSL for every signature.
// SIMULATED (HARNESS): the caller authorization (AuthorizeRecoveryStatus), the retained-evidence store
// (ReadRetainedRecoveryStatus), the topology fence (CurrentStatusFence) and the attested primary timeline, and the
// authority's signing keys (public deterministic fixture seeds). The grant audit (CheckReadOnlyGrantAndSchema) is a
// real query of the server's privilege tables, run by root.

std::string const StatusAccount = "pb59_status_observer", StatusId = "'pb59_status_observer'@'localhost'";
std::string const StatusAccountId = "pb59_status_observer@localhost", StatusRoleId = "`pb59_status_ro`@`%`";
std::string const StatusRole = "'pb59_status_ro'@'%'";
std::array<char const*, 10> const StatusTables{"pb59_custody_store", "pb59_custody_attempt", "pb59_custody_member",
    "pb59_custody_active_owner", "pb59_custody_active_item", "pb59_custody_grant_set", "pb59_custody_grant_candidate",
    "pb59_custody_grant_write_set", "pb59_custody_grant_write_member", "pb59_custody_restart_marker"};
std::string statusPassword;

std::string Quoted(std::string const& text)
{
    std::string out = "'";
    for (char c : text)
        out += c == '\'' ? std::string("''") : std::string(1, c);
    return out + "'";
}
RP::StartupFence const StatusFence{Scope(), FenceTimeline, 7};
ClearanceDigest const StatusApproval = Fill(0xE1);
RP::ReviewIssuer const StatusIssuer{Fill(0x71), 1};

// The read-only status login: SELECT on the 10 custody tables, only through its default role.
bool CreateStatusObserver()
{
    statusPassword = ProbePassword();
    bool ok = Admin().Raw("CREATE ROLE " + StatusRole) &&
        Admin().Raw("CREATE USER " + StatusId + " IDENTIFIED BY '" + statusPassword + "'");
    for (auto const* table : StatusTables)
        ok = ok && Admin().Raw("GRANT SELECT ON " + C + table + " TO " + StatusRole);
    return ok && Admin().Raw("GRANT " + StatusRole + " TO " + StatusId) &&
        Admin().Raw("SET DEFAULT ROLE " + StatusRole + " TO " + StatusId);
}

bool DropStatusObserver()
{
    return Admin().Raw("DROP USER IF EXISTS " + StatusId) && Admin().Raw("DROP ROLE IF EXISTS " + StatusRole);
}

std::string StatusSessions()
{
    return Scalar("SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE USER = '" + StatusAccount + "'");
}

std::string FenceObserverConnection()
{
    return Scalar("SELECT IFNULL(MAX(ID), 0) FROM information_schema.PROCESSLIST WHERE USER = '" + ObserverAccount +
        "'");
}

// The status observer's own login, default schema custody.
MySqlCustodyConnection::Connection StatusConnection(unsigned long& thread, bool roleNone = false)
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
    if (!mysql_real_connect(mysql, nullptr, StatusAccount.c_str(), statusPassword.c_str(), Custody.c_str(), 0,
            socketPath.c_str(), 0))
    {
        Check("status_connection", false, std::to_string(mysql_errno(mysql)));
        mysql_close(mysql);
        return MySqlCustodyConnection::Connection(nullptr);
    }
    bool const reconnect = false;
    mysql_options(mysql, MYSQL_OPT_RECONNECT, &reconnect);
    if (roleNone)
        Check("status_role_none", mysql_query(mysql, "SET ROLE NONE") == 0);
    thread = mysql_thread_id(mysql);
    return MySqlCustodyConnection::Connection(mysql);
}

// The authority's signed, retained evidence for one spent RecordRestartMarker approval (HARNESS signer keys).
// Public deterministic fixture seeds, one key per evidence role (HARNESS signer).
RP::Test::Ed25519Fixture const reviewer{18}, spender{19}, intenter{20}, witnesser{21}, markerSigner{22},
    legacySigner{23};

struct StatusEvidence
{
    RP::PinnedEvidenceKey reviewKey{};
    RP::AuthorityEvidenceKeys keys{};
    ClearanceDigest digest{};           // D: the review digest, also the native marker's approval
    RP::SpentApproval spend{};
    RP::SignedRestartStatusEvidence evidence{};

    explicit StatusEvidence(Scenario const& s)
    {
        auto pin = [](RP::Test::Ed25519Fixture const& key) { return key.Pinned(StatusIssuer).value(); };
        reviewKey = pin(reviewer);
        keys = {pin(spender), pin(intenter), pin(witnesser), pin(markerSigner), pin(legacySigner)};
        RP::ApprovalBinding binding{RP::RootIdentity{Scope(), Root}, RP::Purpose::RecordRestartMarker, OperatorId,
            StatusApproval, Fill(0x5A), std::nullopt};
        // The encoding leaves out the digest, so a placeholder yields D. The marker is then recorded under D.
        auto review = FixtureReview(s, RestartGrantMarkerRequest{Scope(), Root, binding.reviewDigest}, OperatorId);
        digest = RP::EvidenceDigest(RP::EncodeRestartReview(binding, review, StatusIssuer).value()).value();
        binding.reviewDigest = review.binding.digest = digest;
        auto const reviewBytes = RP::EncodeRestartReview(binding, review, StatusIssuer).value();
        std::vector<std::uint32_t> const sealed{Candidates.begin(), Candidates.end()};
        std::vector<std::uint32_t> selected;
        for (auto p : s.reviewed)
            selected.push_back(Candidates[p]);
        RP::Materialization const grant{binding.target, review.binding.original, review.sealAllocator, sealed,
            selected, review.selectionDigest, review.planSerial};
        RP::ClaimedIntent const intent{grant, Fill(0x91), Fill(0x92), FenceTimeline, 10, 11, 100};
        RP::CommitWitness const witness{grant, Fill(0x91), Fill(0x92), FenceTimeline, RP::CommitOutcome::Acknowledged,
            12};
        spend = {binding, {}, 20, 21, 50};
        evidence.proof = {spend, std::move(review), StatusIssuer, reviewer.Sign(reviewBytes), intent, witness,
            std::nullopt};
        evidence.signatures.claimedIntent = Signed(intenter, RP::EncodeClaimedIntent(intent, StatusIssuer).value());
        evidence.signatures.materializationWitness = Signed(witnesser,
            RP::EncodeCommitWitness(witness, StatusIssuer).value());
    }

    static RP::AuthorityEvidenceSignature Signed(RP::Test::Ed25519Fixture const& key, std::string const& bytes)
    {
        return {StatusIssuer, key.Sign(bytes), RP::EvidenceDigest(bytes).value()};
    }

    // The spend names the exact fenced execution.
    void Lease(RP::ExecutionLease const& execution)
    {
        spend.lease = evidence.proof.spent.lease = execution;
        Resign();
    }

    void Resign()
    {
        evidence.signatures.spentApproval = Signed(spender,
            RP::EncodeSpentApproval(evidence.proof.spent, StatusIssuer).value());
    }

    bool Insert() const
    {
        return Admin().Raw("INSERT INTO " + C + "pb59_test_restart_approval VALUES (" + Hex(digest) + ", 0)");
    }
};

#if PB59_ADMISSION
// #252: the principal and session the trusted provisioning binds a settlement grant to (HARNESS values).
RP::RecoveryStatusCaller const SettlementCaller{Fill(0x5C), Fill(0x5D)};
#endif

// HARNESS authority bound to the authenticated caller (simulated) with a real grant audit.
struct StatusAuthority
{
    std::optional<RP::SignedStatusEvidence> evidence;
    bool callerAuthorized = true, fenceHeld = true;
    bool revokeCallerAtRead = false, revokeCallerAtAudit = false, loseFenceAtAudit = false;
    bool revokeTableAfterAudit = false, tableRevoked = false;
    unsigned authorizations = 0, evidenceReads = 0, audits = 0;
    std::string auditDetail;

    // #244 retained mode (HARNESS record store and clock).
    std::optional<RP::SignedTerminalRecoveryEvidence> terminal, terminalLater;
    unsigned terminalReads = 0;
    std::uint64_t statusTime = 1000;
    RP::StartupFence fence = StatusFence;

    // Future-pin refusal controls: revoke after this authorization (the caller, or onRevoke's grant revocation).
    std::optional<unsigned> revokeAfterAuthorization;
    std::function<void()> onRevoke;

#if PB59_ADMISSION
    // #252 settlement caller: optionally another session after this many reads.
    std::optional<RP::RecoveryStatusCaller> settlementCaller = SettlementCaller;
    std::optional<unsigned> changeCallerAfter;
    unsigned settlementCallerReads = 0, deniedAuthorizations = 0;
    bool changedCallerServed = false;

    [[nodiscard]] std::optional<RP::RecoveryStatusCaller> CurrentSettlementCaller() noexcept
    {
        ++settlementCallerReads;
        if (changeCallerAfter && settlementCallerReads > *changeCallerAfter)
        {
            changedCallerServed = true;
            return RP::RecoveryStatusCaller{SettlementCaller.principal, Fill(0x5E)};
        }
        return settlementCaller;
    }
#endif

    [[nodiscard]] std::optional<RP::StartupFence> CurrentStatusFence() noexcept
    {
        return fenceHeld ? std::optional(fence) : std::nullopt;
    }

    [[nodiscard]] std::optional<RP::SignedTerminalRecoveryEvidence> ReadRetainedTerminalEvidence(
        RP::GatewayRequest const&, RP::StartupFence const&)
    {
        ++terminalReads;
        return terminalLater && terminalReads > 1 ? terminalLater : terminal;
    }

    [[nodiscard]] std::uint64_t StatusTime() noexcept { return statusTime; }

    [[nodiscard]] GrantIsolation CheckReadOnlyGrantAndSchema(RP::MySqlCustodyObserverSettings const& settings)
        noexcept
    {
        ++audits;
        if (revokeCallerAtAudit)
            callerAuthorized = false;
        if (loseFenceAtAudit)
            fenceHeld = false;
        try
        {
            // Exactly SELECT on the 10 custody tables through the role, nothing held directly, the role default.
            std::string const both = "(" + Quoted(StatusRole) + ", " + Quoted(StatusId) + ")";
            auditDetail = Scalar("SELECT CONCAT_WS('|', "
                "(SELECT COUNT(*) FROM information_schema.TABLE_PRIVILEGES WHERE GRANTEE = " + Quoted(StatusRole) +
                " AND TABLE_SCHEMA = '" + Custody + "' AND PRIVILEGE_TYPE = 'SELECT'), "
                "(SELECT COUNT(*) FROM information_schema.TABLE_PRIVILEGES WHERE GRANTEE IN " + both + "), "
                "(SELECT COUNT(*) FROM information_schema.SCHEMA_PRIVILEGES WHERE GRANTEE IN " + both + "), "
                "(SELECT COUNT(*) FROM information_schema.USER_PRIVILEGES WHERE GRANTEE IN " + both +
                " AND PRIVILEGE_TYPE <> 'USAGE'), "
                "(SELECT COUNT(*) FROM mysql.default_roles WHERE USER = '" + StatusAccount + "' AND HOST = "
                "'localhost' AND DEFAULT_ROLE_USER = 'pb59_status_ro'))");
            bool const exact = auditDetail == "10|10|0|0|1" && settings.schema == Custody &&
                settings.account == StatusAccountId && settings.role == StatusRoleId;
            if (exact && revokeTableAfterAudit)
                tableRevoked = Admin().Raw("REVOKE SELECT ON " + C + "pb59_custody_restart_marker FROM " + StatusRole);
            return exact ? GrantIsolation::Accepted : GrantIsolation::Refused;
        }
        catch (...)
        {
            return GrantIsolation::Unverified;
        }
    }

    [[nodiscard]] bool AuthorizeRecoveryStatus(RP::GatewayRequest const&, RP::StartupFence const&) noexcept
    {
        ++authorizations;
        bool const authorized = callerAuthorized;
#if PB59_ADMISSION
        deniedAuthorizations += !authorized;
#endif
        if (revokeAfterAuthorization && authorizations == *revokeAfterAuthorization)
        {
            // Future-pin refusal controls: the revocation lands just after this authorization.
            try
            {
                if (onRevoke)
                    onRevoke();
                else
                    callerAuthorized = false;
            }
            catch (...)
            {
                callerAuthorized = false;
            }
        }
        return authorized;
    }

    [[nodiscard]] std::optional<RP::SignedStatusEvidence> ReadRetainedRecoveryStatus(RP::GatewayRequest const&,
        RP::StartupFence const&)
    {
        ++evidenceReads;
        if (revokeCallerAtRead)
            callerAuthorized = false;
        return evidence;
    }
};

static_assert(RP::MySqlRecoveryStatusAccess<StatusAuthority>);
static_assert(RP::MySqlRetainedTerminalStatusAccess<StatusAuthority>);

using StatusResult = RP::ReconciliationResult;

char const* Name(StatusResult result)
{
    static char const* const names[] = {"ConflictingOrUnknown", "StillHeld", "MatchingDurableSuccess"};
    return names[static_cast<int>(result)];
}

RP::DurableApprovalLedger StatusLedger(std::uint8_t instance = 61)
{
    char const* path = std::getenv("PB59_STATUS_LEDGER");
    return RP::DurableApprovalLedger(path ? path : "", ClearanceDigest{instance});
}

struct Inspected
{
    StatusResult result, second;
    StatusAuthority authority;
    Ran ran;
    std::string sessionsAfter, errors;
};

struct StatusOptions
{
    bool roleNone = false;
    bool killStatusFirst = false;
    std::optional<std::uint64_t> connectionId;     // the settings' claim (default: the status connection's own)
    RP::DurableApprovalLedger const* ledger = nullptr;
    RP::PinnedEvidenceKey const* reviewKey = nullptr;
    RP::PinnedEvidenceKey const* terminalKey = nullptr;    // #244: retained mode with this pinned terminal signer
};

// One owner on a fresh status connection, one Inspect, then the single-use refusal.
Inspected InspectStatus(RP::MySqlRecoveryFence& fence, StatusAuthority authority, StatusEvidence const& signedBy,
    StatusOptions const& options = {})
{
    unsigned long thread = 0;
    auto connection = StatusConnection(thread, options.roleNone);
    std::string const psThread = PsThreadOf(thread);
    std::string const mark = HistoryMark(psThread);
    if (options.killStatusFirst)
    {
        Check("status_observer_killed", Admin().Raw("KILL CONNECTION " + std::to_string(thread)));
        LeaseGone(thread);
    }
    std::uint64_t const claimed = options.connectionId.value_or(thread);
    RP::MySqlCustodyObserverSettings settings{authority.fence, claimed, Custody, ServerUuid(), StatusAccountId,
        StatusRoleId};
    ClearanceTransaction const observer{LeaseAllocator(), claimed, 1};
    auto const ledger = StatusLedger();
    Inspected out{StatusResult::ConflictingOrUnknown, StatusResult::ConflictingOrUnknown, std::move(authority), {},
        {}, {}};
    auto const inspect = [&](auto& owner)
    {
        RP::GatewayRequest const request{RP::RootIdentity{Scope(), Root}, RP::Purpose::RecordRestartMarker,
            StatusApproval};
        out.result = owner.Inspect(request, options.ledger ? *options.ledger : ledger,
            RP::Purpose::RecordRestartMarker, options.reviewKey ? *options.reviewKey : signedBy.reviewKey,
            signedBy.keys);
        out.second = owner.Inspect(request, options.ledger ? *options.ledger : ledger,
            RP::Purpose::RecordRestartMarker, options.reviewKey ? *options.reviewKey : signedBy.reviewKey,
            signedBy.keys);
    };
    if (options.terminalKey)
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, *options.terminalKey, std::move(connection),
            std::move(settings), observer);
        inspect(owner);
    }
    else
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, fence, std::move(connection), std::move(settings),
            observer);
        inspect(owner);
    }
    LeaseGone(thread);
    out.sessionsAfter = StatusSessions();
    out.ran = RanSince(psThread, mark);
    out.errors = Scalar("SELECT IFNULL(GROUP_CONCAT(MYSQL_ERRNO ORDER BY EVENT_ID), '') FROM "
        "performance_schema.events_statements_history_long WHERE MYSQL_ERRNO <> 0 AND THREAD_ID = " + psThread +
        " AND EVENT_ID > " + mark);
    return out;
}

// Every Inspect ends with its status connection closed and the second call refused.
void CheckInspected(std::string const& label, Inspected const& got, StatusResult expected)
{
    Check(label + "_result", got.result == expected, Name(got.result));
    Check(label + "_single_use", got.second == StatusResult::ConflictingOrUnknown, Name(got.second));
    Check(label + "_status_connection_closed", got.sessionsAfter == "0", got.sessionsAfter);
    Emit(label + "_counts", true, "authorizations " + std::to_string(got.authority.authorizations) +
        " evidence " + std::to_string(got.authority.evidenceReads) + " audits " +
        std::to_string(got.authority.audits) + " terminal " + std::to_string(got.authority.terminalReads) +
        " audit " + got.authority.auditDetail);
    Emit(label + "_status_statements", true, std::to_string(got.ran.total) + " " + got.ran.text);
    Emit(label + "_status_server_errors", true, got.errors);
}

StatusAuthority Holding(StatusEvidence const& signedBy)
{
    StatusAuthority authority;
    authority.evidence = signedBy.evidence;
    return authority;
}

#if !PB59_ADMISSION
// Status setup common to the record cases: the fence observer, the status login, D and the fenced worker.
struct StatusRun
{
    Scenario const& s;
    RP::MySqlRecoveryPrimary const primary = Primary();
    StatusEvidence signedBy;
    bool const prepared;
    RP::MySqlRecoveryFence fence;
    FencedWorker worker;

    static bool Prepare(StatusEvidence const& signedBy)
    {
        bool const observer = CreateObserver(true), status = CreateStatusObserver(),
            history = StatementHistory(true), approval = signedBy.Insert();
        Check("observer_created_threads_select_only", observer);
        Check("status_observer_created", status);
        Check("statement_history_on", history);
        Check("review_digest_approval_inserted", approval);
        return observer && status && history && approval;
    }

    explicit StatusRun(Scenario const& scenario, std::string const& socket = socketPath)
        : s(scenario), signedBy(scenario), prepared(Prepare(signedBy)), fence(RawConnection(true), primary),
          worker(scenario, socket, true)
    {
        signedBy.Lease(worker.execution);
        Emit("status_grants", true, Lines(Admin(), "SHOW GRANTS FOR " + StatusId + " USING " + StatusRole));
        Check("fenced_worker_bound", worker.Bind(fence, primary));
    }

    S Record()
    {
        auto const status = worker.Record(signedBy.digest);
        Check("worker_thread_gone", LeaseGone(worker.thread));
        Check("execution_confirmed_terminated", fence.ConfirmTerminated(worker.execution, primary));
        return status;
    }

    void Spend()
    {
        auto const ledger = StatusLedger();
        auto const spent = ledger.TrySpend(signedBy.spend, StatusIssuer);
        Check("ledger_spend_committed", spent == RP::ApprovalSpend::Committed,
            std::to_string(static_cast<int>(spent)));
    }

    ~StatusRun()
    {
        Check("status_observer_dropped", DropStatusObserver());
        Check("statement_history_off", StatementHistory(false));
    }
};
#endif

std::string LedgerRead(StatusEvidence const& signedBy)
{
    return std::to_string(static_cast<int>(StatusLedger().Read(signedBy.spend, StatusIssuer)));
}

#if !PB59_ADMISSION
void Status240MatchingRecord(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    Check("marker_review_digest_is_d", Scalar("SELECT HEX(review_digest) FROM pb59_custody_restart_marker") ==
        Hex(run.signedBy.digest).substr(2), Hex(run.signedBy.digest));
    std::string const custody = CustodyFingerprint() + EvidenceFingerprint();
    auto const got = InspectStatus(run.fence, Holding(run.signedBy), run.signedBy);
    CheckInspected("exact", got, StatusResult::MatchingDurableSuccess);
    Check("exact_no_server_errors", got.errors.empty(), got.errors);
    Check("exact_one_evidence_read_one_audit", got.authority.evidenceReads == 1 && got.authority.audits == 1);
    Check("exact_snapshot_read_only", got.ran.text.find("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ") !=
        std::string::npos && got.ran.text.find("rollback") != std::string::npos && got.ran.commits == 0,
        got.ran.text);
    Check("custody_unchanged_by_status", CustodyFingerprint() + EvidenceFingerprint() == custody);
    // Status is observational: the receipt stays pending; nothing is reconciled into the ledger.
    Check("ledger_receipt_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
}

// The COMMIT's outcome is unknown to the client; termination is confirmed either way. Only the custody snapshot
// decides between a durable marker and a still-held root.
void Status240OutcomeVsTermination(Scenario const& s)
{
    StatusRun run(s, grantSocket);
    run.Spend();
    auto const status = run.Record();
    Check("record_outcome_unconfirmed", status == S::Unconfirmed, Name(status));
    bool const applied = std::string(s.recordMode) == "applied";
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker");
    Check("marker_rows_match_proxy_outcome", markers == (applied ? "1" : "0"), markers);
    auto const got = InspectStatus(run.fence, Holding(run.signedBy), run.signedBy);
    CheckInspected(applied ? "applied" : "not_applied", got,
        applied ? StatusResult::MatchingDurableSuccess : StatusResult::StillHeld);
}

void Status240Caller(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto& signedBy = run.signedBy;

    auto wrong = Holding(signedBy);
    wrong.callerAuthorized = false;
    auto got = InspectStatus(run.fence, wrong, signedBy);
    CheckInspected("wrong_caller", got, StatusResult::ConflictingOrUnknown);
    Check("wrong_caller_no_evidence_no_audit", got.authority.evidenceReads == 0 && got.authority.audits == 0);
    Check("wrong_caller_no_status_statement", got.ran.total == 0, got.ran.text);

    auto atRead = Holding(signedBy);
    atRead.revokeCallerAtRead = true;
    got = InspectStatus(run.fence, atRead, signedBy);
    CheckInspected("caller_revoked_at_evidence_read", got, StatusResult::ConflictingOrUnknown);
    Check("revoked_at_read_no_audit", got.authority.evidenceReads == 1 && got.authority.audits == 0);
    Check("revoked_at_read_no_status_statement", got.ran.total == 0, got.ran.text);

    auto atAudit = Holding(signedBy);
    atAudit.revokeCallerAtAudit = true;
    got = InspectStatus(run.fence, atAudit, signedBy);
    CheckInspected("caller_revoked_at_snapshot", got, StatusResult::ConflictingOrUnknown);
    Check("revoked_at_snapshot_one_audit", got.authority.audits == 1);

    auto fenceLost = Holding(signedBy);
    fenceLost.loseFenceAtAudit = true;
    got = InspectStatus(run.fence, fenceLost, signedBy);
    CheckInspected("topology_fence_lost_at_snapshot", got, StatusResult::ConflictingOrUnknown);

    // Real grants: the role loses SELECT on one table after the audit accepted it.
    auto revoked = Holding(signedBy);
    revoked.revokeTableAfterAudit = true;
    got = InspectStatus(run.fence, revoked, signedBy);
    CheckInspected("table_select_revoked_after_audit", got, StatusResult::ConflictingOrUnknown);
    Check("table_select_revoked", got.authority.tableRevoked);
    // The observer's engine check counts the custody tables the session can see. Without SELECT on one, it sees 9 and
    // stops right after START TRANSACTION, before any custody read (and so before any 1142).
    Check("table_revoke_stops_at_engine_check", got.ran.executes == 3 && got.ran.begins == 1 && got.errors.empty(),
        std::to_string(got.ran.executes) + " " + got.errors);
    {
        unsigned long probeThread = 0;
        auto probe = StatusConnection(probeThread);
        std::string const visible = RawScalar(probe.get(), "SELECT COUNT(*) FROM information_schema.tables WHERE "
            "TABLE_SCHEMA = DATABASE() AND CAST(TABLE_NAME AS BINARY) LIKE 'pb59\\_custody\\_%'");
        Check("status_login_sees_9_custody_tables", visible == "9", visible);
        unsigned const error = mysql_query(probe.get(), "SELECT COUNT(*) FROM pb59_custody_restart_marker") ?
            mysql_errno(probe.get()) : 0;
        Check("status_login_marker_read_denied", error == 1142, std::to_string(error));
    }
    // The audit now refuses the drifted grants before any snapshot.
    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("audit_refuses_missing_select", got, StatusResult::ConflictingOrUnknown);
    Check("audit_refused_detail", got.authority.auditDetail.starts_with("9|9|"), got.authority.auditDetail);
    Check("table_select_regranted", Admin().Raw("GRANT SELECT ON " + C + "pb59_custody_restart_marker TO " +
        StatusRole));

    StatusOptions roleNone;
    roleNone.roleNone = true;
    got = InspectStatus(run.fence, Holding(signedBy), signedBy, roleNone);
    CheckInspected("status_session_role_none", got, StatusResult::ConflictingOrUnknown);

    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("positive_control", got, StatusResult::MatchingDurableSuccess);
}

void Status240LedgerReceipt(Scenario const& s)
{
    StatusRun run(s);
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto& signedBy = run.signedBy;

    Check("ledger_receipt_absent", LedgerRead(signedBy) == "0", LedgerRead(signedBy));
    auto got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("receipt_absent", got, StatusResult::ConflictingOrUnknown);
    Check("receipt_absent_no_audit", got.authority.audits == 0);
    run.Spend();
    Check("ledger_receipt_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));

    // Signed evidence for a spend that differs from the receipt in one field (expiresAt), re-signed by the spender.
    {
        auto changed = signedBy;
        ++changed.evidence.proof.spent.expiresAt;
        changed.Resign();
        got = InspectStatus(run.fence, Holding(changed), changed);
        CheckInspected("receipt_mismatch_expiry", got, StatusResult::ConflictingOrUnknown);
        changed.spend = changed.evidence.proof.spent;
        Emit("ledger_read_of_changed_spend", true, LedgerRead(changed));
        Check("receipt_mismatch_no_audit", got.authority.audits == 0);
    }
    {
        auto tampered = signedBy;
        tampered.evidence.signatures.spentApproval.bytes[5] ^= 1;
        got = InspectStatus(run.fence, Holding(tampered), tampered);
        CheckInspected("spent_signature_tampered", got, StatusResult::ConflictingOrUnknown);
    }
    {
        RP::Test::Ed25519Fixture const other(24);
        auto const wrongKey = other.Pinned(StatusIssuer).value();
        StatusOptions options;
        options.reviewKey = &wrongKey;
        got = InspectStatus(run.fence, Holding(signedBy), signedBy, options);
        CheckInspected("review_key_not_pinned", got, StatusResult::ConflictingOrUnknown);
    }
    {
        auto const otherInstance = StatusLedger(62);
        StatusOptions options;
        options.ledger = &otherInstance;
        got = InspectStatus(run.fence, Holding(signedBy), signedBy, options);
        CheckInspected("ledger_other_instance", got, StatusResult::ConflictingOrUnknown);
    }
    {
        sqlite3* db = nullptr;
        bool const opened = sqlite3_open(std::getenv("PB59_STATUS_LEDGER"), &db) == SQLITE_OK;
        Check("ledger_trigger_added", opened && sqlite3_exec(db, "CREATE TRIGGER pb59_probe AFTER INSERT ON "
            "approval_spend BEGIN SELECT 1; END", nullptr, nullptr, nullptr) == SQLITE_OK);
        got = InspectStatus(run.fence, Holding(signedBy), signedBy);
        CheckInspected("ledger_with_trigger", got, StatusResult::ConflictingOrUnknown);
        Check("ledger_trigger_dropped", opened && sqlite3_exec(db, "DROP TRIGGER pb59_probe", nullptr, nullptr,
            nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("positive_control", got, StatusResult::MatchingDurableSuccess);
}

void Status240Observers(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto& signedBy = run.signedBy;

    StatusOptions killed;
    killed.killStatusFirst = true;
    auto got = InspectStatus(run.fence, Holding(signedBy), signedBy, killed);
    CheckInspected("status_observer_killed", got, StatusResult::ConflictingOrUnknown);

    std::string const fenceObserver = FenceObserverConnection();
    StatusOptions shared;
    shared.connectionId = std::strtoull(fenceObserver.c_str(), nullptr, 10);
    got = InspectStatus(run.fence, Holding(signedBy), signedBy, shared);
    CheckInspected("status_claims_fence_observer_id", got, StatusResult::ConflictingOrUnknown);
    Check("shared_observer_refused_before_snapshot", got.authority.audits == 0);

    StatusOptions worker;
    worker.connectionId = run.worker.thread;
    got = InspectStatus(run.fence, Holding(signedBy), signedBy, worker);
    CheckInspected("status_claims_worker_id", got, StatusResult::ConflictingOrUnknown);
    Check("worker_id_refused_before_audit", got.authority.audits == 0);

    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("positive_control", got, StatusResult::MatchingDurableSuccess);

    Check("fence_observer_killed", Admin().Raw("KILL CONNECTION " + fenceObserver));
    LeaseGone(std::strtoul(fenceObserver.c_str(), nullptr, 10));
    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("fence_observer_lost", got, StatusResult::ConflictingOrUnknown);
    Check("fence_observer_lost_no_audit", got.authority.audits == 0);
}

void Status240EvidenceAndTermination(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto& signedBy = run.signedBy;

    StatusAuthority missing;
    auto got = InspectStatus(run.fence, missing, signedBy);
    CheckInspected("evidence_missing", got, StatusResult::ConflictingOrUnknown);
    Check("evidence_missing_read_once", got.authority.evidenceReads == 1 && got.authority.audits == 0);
    {
        auto noIntent = Holding(signedBy);
        std::get<RP::SignedRestartStatusEvidence>(*noIntent.evidence).proof.intent.reset();
        got = InspectStatus(run.fence, noIntent, signedBy);
        CheckInspected("intent_missing", got, StatusResult::ConflictingOrUnknown);
        auto noWitness = Holding(signedBy);
        std::get<RP::SignedRestartStatusEvidence>(*noWitness.evidence).proof.witness.reset();
        got = InspectStatus(run.fence, noWitness, signedBy);
        CheckInspected("witness_missing", got, StatusResult::ConflictingOrUnknown);
    }

    Check("bound_worker_live", LeaseLive(*run.worker.source->root, run.worker.settings.lease, OperatorAccount));
    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("worker_live", got, StatusResult::ConflictingOrUnknown);
    Check("worker_live_no_audit", got.authority.audits == 0);

    {
        // A fence that never bound this execution.
        RP::MySqlRecoveryFence unbound(RawConnection(true), run.primary);
        got = InspectStatus(unbound, Holding(signedBy), signedBy);
        CheckInspected("fence_unbound", got, StatusResult::ConflictingOrUnknown);
    }

    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    got = InspectStatus(run.fence, Holding(signedBy), signedBy);
    CheckInspected("terminated_without_marker", got, StatusResult::StillHeld);
    Check("review_digest_approval_unused", Consumed(signedBy.digest) == "0", Consumed(signedBy.digest));
}
#endif

// ---- #244 retained terminal status (CS01 #80 7458968643) --------------------------------------------------------
//
// REAL: everything #240 used, plus MySqlRecoveryFence::ObserveTermination on the original observer (a positive
// absence check of the worker's thread) and the exact VerifyTerminalRecoveryWitness through the owner's retained mode.
// SIMULATED (HARNESS): the independent attester that binds and signs the witness (fixture key 25), the retained
// record store that returns it, and the status clock (StatusTime = 1000), on top of #240's simulated caller,
// evidence store and topology fence.

RP::Test::Ed25519Fixture const terminalSigner{25}, otherTerminalSigner{26};
RP::PinnedEvidenceKey const TerminalKey = terminalSigner.Pinned(StatusIssuer).value();

RP::SignedTerminalRecoveryEvidence SignWitness(RP::TerminalRecoveryWitness const& witness,
    RP::Test::Ed25519Fixture const& key = terminalSigner)
{
    auto const bytes = RP::EncodeTerminalRecoveryWitness(witness, StatusIssuer);
    if (!bytes)
        return {witness, {StatusIssuer, {}, {}}};
    return {witness, StatusEvidence::Signed(key, *bytes)};
}

// The attester's step: bind the original observer's real termination observation to the exact spend, then sign.
std::optional<RP::SignedTerminalRecoveryEvidence> Attest(RP::PhysicalRecoveryIdentity const& observed,
    StatusEvidence const& signedBy, std::uint64_t observedAt = 30)
{
    auto const witness = RP::BindTerminalRecoveryWitness(observed, signedBy.spend, StatusIssuer, observedAt);
    if (!witness)
        return std::nullopt;
    return SignWitness(*witness);
}

StatusAuthority Retained(StatusEvidence const& signedBy, std::optional<RP::SignedTerminalRecoveryEvidence> witness)
{
    auto authority = Holding(signedBy);
    authority.terminal = std::move(witness);
    return authority;
}

StatusOptions RetainedMode()
{
    StatusOptions options;
    options.terminalKey = &TerminalKey;
    return options;
}

std::string StatusCustody()
{
    return CustodyFingerprint() + "|" + EvidenceFingerprint();
}

bool KillFenceObserver()
{
    std::string const connection = FenceObserverConnection();
    bool const killed = connection != "0" && Admin().Raw("KILL CONNECTION " + connection);
    return killed && LeaseGone(std::strtoul(connection.c_str(), nullptr, 10));
}

#if !PB59_ADMISSION
void Status244AfterObserverLoss(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const custody = StatusCustody();
    std::string const fenceObserver = FenceObserverConnection();
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    Check("observed_identity_is_the_bound_execution", observed->Valid() && observed->execution ==
        run.worker.execution && observed->primary == run.primary &&
        std::to_string(observed->observerConnection) == fenceObserver,
        std::to_string(observed->workerThread) + " " + std::to_string(observed->observerConnection) + " " +
        std::to_string(observed->observerThread));
    auto const witness = Attest(*observed, run.signedBy);
    Check("witness_bound_and_signed", witness.has_value());

    Check("original_observer_killed", KillFenceObserver());
    Check("lost_observer_cannot_observe_again", !run.fence.ObserveTermination(run.worker.execution, run.primary));
    auto got = InspectStatus(run.fence, Holding(run.signedBy), run.signedBy);
    CheckInspected("live_mode_after_observer_loss", got, StatusResult::ConflictingOrUnknown);

    got = InspectStatus(run.fence, Retained(run.signedBy, witness), run.signedBy, RetainedMode());
    CheckInspected("retained_after_observer_loss", got, StatusResult::MatchingDurableSuccess);
    Check("retained_witness_read_before_and_after_snapshot", got.authority.terminalReads == 2 &&
        got.authority.audits == 1);
    Check("retained_snapshot_read_only", got.ran.commits == 0 && got.errors.empty() &&
        got.ran.text.find("rollback") != std::string::npos, got.ran.text);

    auto options = RetainedMode();
    options.connectionId = observed->observerConnection;
    got = InspectStatus(run.fence, Retained(run.signedBy, witness), run.signedBy, options);
    CheckInspected("status_claims_witness_observer_connection", got, StatusResult::ConflictingOrUnknown);
    Check("witness_observer_connection_refused_before_audit", got.authority.audits == 0);

    Check("no_custody_mutation", StatusCustody() == custody);
    Check("ledger_receipt_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
}

void Status244AbsentBeforeRetention(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("live_worker_yields_no_observation", !run.fence.ObserveTermination(run.worker.execution, run.primary));
    auto got = InspectStatus(run.fence, Retained(run.signedBy, std::nullopt), run.signedBy, RetainedMode());
    CheckInspected("no_witness_retained_live_worker", got, StatusResult::ConflictingOrUnknown);
    Check("no_witness_one_terminal_read_no_audit", got.authority.terminalReads == 1 && got.authority.audits == 0);

    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const custody = StatusCustody();
    got = InspectStatus(run.fence, Retained(run.signedBy, std::nullopt), run.signedBy, RetainedMode());
    CheckInspected("terminated_but_never_retained", got, StatusResult::ConflictingOrUnknown);

    // The original observer is lost before any witness was retained: nothing can produce one now.
    Check("original_observer_killed_before_retention", KillFenceObserver());
    Check("lost_observer_yields_no_observation", !run.fence.ObserveTermination(run.worker.execution,
        run.primary));
    got = InspectStatus(run.fence, Holding(run.signedBy), run.signedBy);
    CheckInspected("live_mode_after_loss_before_retention", got, StatusResult::ConflictingOrUnknown);
    got = InspectStatus(run.fence, Retained(run.signedBy, std::nullopt), run.signedBy, RetainedMode());
    CheckInspected("retained_mode_after_loss_before_retention", got, StatusResult::ConflictingOrUnknown);
    Check("no_custody_mutation", StatusCustody() == custody);
    Check("ledger_receipt_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
}

void Status244WitnessForgeries(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const custody = StatusCustody();
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    auto const exact = Attest(*observed, run.signedBy);
    Check("witness_bound_and_signed", exact.has_value());
    if (!exact)
        return;
    auto const& signedBy = run.signedBy;
    auto const refused = [&](std::string const& label, StatusAuthority authority,
        RP::PinnedEvidenceKey const* key = &TerminalKey)
    {
        StatusOptions options;
        options.terminalKey = key;
        auto const got = InspectStatus(run.fence, std::move(authority), signedBy, options);
        CheckInspected(label, got, StatusResult::ConflictingOrUnknown);
        Check(label + "_refused_before_audit", got.authority.audits == 0);
    };

    refused("wrong_signer", Retained(signedBy, SignWitness(exact->witness, otherTerminalSigner)));
    {
        auto otherVersion = TerminalKey;
        otherVersion.identity.keyVersion = 2;
        refused("pinned_key_other_version", Retained(signedBy, exact), &otherVersion);
    }
    {
        auto const reviewAsTerminal = signedBy.reviewKey;
        refused("review_key_pinned_as_terminal", Retained(signedBy, exact), &reviewAsTerminal);
    }
    {
        // Stale timeline: a witness from another timeline, correctly signed.
        auto stale = exact->witness;
        stale.physical.primary.timeline = stale.physical.execution.timeline = Fill(0x7F);
        refused("witness_stale_timeline", Retained(signedBy, SignWitness(stale)));
        // The topology moved on: the current fence names a new timeline, the evidence the old one.
        auto moved = Retained(signedBy, exact);
        moved.fence = RP::StartupFence{Scope(), Fill(0x7F), 8};
        refused("current_fence_on_new_timeline", std::move(moved));
    }
    {
        auto otherServer = exact->witness;
        otherServer.physical.primary.serverUuid = OtherUuid();
        refused("witness_other_primary", Retained(signedBy, SignWitness(otherServer)));
    }
    {
        auto future = exact->witness;
        future.observedAt = 2000;
        refused("witness_observed_in_future", Retained(signedBy, SignWitness(future)));
        auto early = exact->witness;
        early.observedAt = 10;
        refused("witness_observed_before_spend", Retained(signedBy, SignWitness(early)));
    }
    {
        auto tampered = *exact;
        tampered.signature.bytes[7] ^= 1;
        refused("witness_signature_tampered", Retained(signedBy, tampered));
        auto field = *exact;
        ++field.witness.physical.workerThread;
        refused("witness_field_changed_unsigned", Retained(signedBy, field));
        auto otherSpend = signedBy.spend;
        ++otherSpend.expiresAt;
        auto const forOther = RP::BindTerminalRecoveryWitness(*observed, otherSpend, StatusIssuer, 30);
        Check("witness_for_other_spend_bound", forOther.has_value());
        if (forOther)
            refused("witness_for_other_spend", Retained(signedBy, SignWitness(*forOther)));
    }
    {
        // A different, validly signed witness on the second read (before vs after the snapshot).
        auto later = Retained(signedBy, exact);
        later.terminalLater = Attest(*observed, signedBy, 31);
        auto const got = InspectStatus(run.fence, std::move(later), signedBy, RetainedMode());
        CheckInspected("witness_changed_during_snapshot", got, StatusResult::ConflictingOrUnknown);
        Check("changed_witness_after_full_snapshot", got.authority.terminalReads == 2 && got.authority.audits == 1);
    }
    auto const got = InspectStatus(run.fence, Retained(signedBy, exact), signedBy, RetainedMode());
    CheckInspected("positive_control", got, StatusResult::MatchingDurableSuccess);
    Check("no_custody_mutation", StatusCustody() == custody);
    Check("ledger_receipt_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
}

void Status244RevocationAndLedger(Scenario const& s)
{
    StatusRun run(s);
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const custody = StatusCustody();
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    auto const& signedBy = run.signedBy;
    auto const witness = Attest(*observed, signedBy);
    Check("original_observer_killed", KillFenceObserver());

    // Exact ledger match, retained mode.
    auto got = InspectStatus(run.fence, Retained(signedBy, witness), signedBy, RetainedMode());
    CheckInspected("retained_receipt_absent", got, StatusResult::ConflictingOrUnknown);
    Check("receipt_absent_no_terminal_read", got.authority.terminalReads == 0 && got.authority.audits == 0);
    run.Spend();
    {
        auto changed = signedBy;
        ++changed.evidence.proof.spent.expiresAt;
        changed.Resign();
        changed.spend = changed.evidence.proof.spent;
        auto const forChanged = RP::BindTerminalRecoveryWitness(*observed, changed.spend, StatusIssuer, 30);
        got = InspectStatus(run.fence, Retained(changed, forChanged ? std::optional(SignWitness(*forChanged)) :
            std::nullopt), changed, RetainedMode());
        CheckInspected("retained_receipt_mismatch", got, StatusResult::ConflictingOrUnknown);
        Check("receipt_mismatch_no_terminal_read", got.authority.terminalReads == 0);
    }
    {
        auto const otherInstance = StatusLedger(62);
        auto options = RetainedMode();
        options.ledger = &otherInstance;
        got = InspectStatus(run.fence, Retained(signedBy, witness), signedBy, options);
        CheckInspected("retained_ledger_other_instance", got, StatusResult::ConflictingOrUnknown);
    }

    // Revocation, retained mode.
    auto wrong = Retained(signedBy, witness);
    wrong.callerAuthorized = false;
    got = InspectStatus(run.fence, std::move(wrong), signedBy, RetainedMode());
    CheckInspected("retained_wrong_caller", got, StatusResult::ConflictingOrUnknown);
    Check("wrong_caller_nothing_read", got.authority.evidenceReads == 0 && got.authority.terminalReads == 0 &&
        got.ran.total == 0, got.ran.text);
    auto atRead = Retained(signedBy, witness);
    atRead.revokeCallerAtRead = true;
    got = InspectStatus(run.fence, std::move(atRead), signedBy, RetainedMode());
    CheckInspected("retained_revoked_at_evidence_read", got, StatusResult::ConflictingOrUnknown);
    Check("revoked_at_read_no_terminal_read", got.authority.terminalReads == 0 && got.ran.total == 0);
    auto atSnapshot = Retained(signedBy, witness);
    atSnapshot.revokeCallerAtAudit = true;
    got = InspectStatus(run.fence, std::move(atSnapshot), signedBy, RetainedMode());
    CheckInspected("retained_revoked_during_snapshot", got, StatusResult::ConflictingOrUnknown);
    Check("revoked_during_snapshot_witness_read_once", got.authority.terminalReads == 1 && got.authority.audits == 1);
    auto fenceLost = Retained(signedBy, witness);
    fenceLost.loseFenceAtAudit = true;
    got = InspectStatus(run.fence, std::move(fenceLost), signedBy, RetainedMode());
    CheckInspected("retained_topology_fence_lost_during_snapshot", got, StatusResult::ConflictingOrUnknown);

    got = InspectStatus(run.fence, Retained(signedBy, witness), signedBy, RetainedMode());
    CheckInspected("positive_control", got, StatusResult::MatchingDurableSuccess);
    Check("no_custody_mutation", StatusCustody() == custody);
    Check("ledger_receipt_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
}
#endif

// ---- #244 characterization child (CS01 #80 7515494858) ----------------------------------------------------------
//
// Test-only. Characterizes the exact #244 sources as they are; nothing here changes a pinned source. Labels:
//   ACCEPTED_*  behaviour the current design intends (fail-closed or exact).
//   DEFECT_E1_* settlement accepts any in-process status source (no settlement-specific authority, E1/E2).
//   DEFECT_E4_* a raw role path launders custody or the ledger into a settled or Ready state.
//   DEFECT_E5_* an executed approval has no durable ledger spend coupled to it, and startup still reaches Ready.
//   DEFECT_E6_* the retained terminal key is accepted with the same identity or public key as another role.
// A DEFECT check passes when the current code shows the defect; it is expected to flip on the new implementation.
// REAL: everything #240/#244 used, plus the exact InspectGatewayStartup over MySqlGatewayStartupSession (the real
// MySqlCustodyObserver on the status login) and LedgerBootAuthority over the real SQLite ledger, and
// DurableApprovalLedger::Reconcile.
// SIMULATED (HARNESS): the startup topology fence (CurrentStartupFence = the status fence), the status login standing
// in for the startup reader (its grant audit is #240's), direct SQLite tampering of the ledger file, the forged
// status source of settle244, and every #240/#244 simulation.

char const* Name(RP::ApprovalReconciliation result)
{
    static char const* const names[] = {"Committed", "AlreadyRecorded", "Refused", "Unconfirmed"};
    return names[static_cast<int>(result)];
}

// The startup fence holder and grant auditor for the startup reader (HARNESS fence, real #240 audit).
struct StartupFenceSource
{
    bool held = true;
    StatusAuthority audit;

    [[nodiscard]] std::optional<RP::StartupFence> CurrentStartupFence() noexcept
    {
        return held ? std::optional(StatusFence) : std::nullopt;
    }

    [[nodiscard]] GrantIsolation CheckReadOnlyGrantAndSchema(RP::MySqlCustodyObserverSettings const& settings)
        noexcept
    {
        return audit.CheckReadOnlyGrantAndSchema(settings);
    }
};

static_assert(RP::MySqlGatewayStartupAuthority<StartupFenceSource>);

// The exact startup gate: custody through the real startup session, then the real ledger's execution disposition.
BootStatus Startup(std::string const& label, bool held = true)
{
    unsigned long thread = 0;
    auto connection = StatusConnection(thread);
    StartupFenceSource source;
    source.held = held;
    auto const ledger = StatusLedger();
    BootStatus status = BootStatus::Unconfirmed;
    {
        RP::LedgerBootAuthority<StartupFenceSource> authority(source, ledger);
        RP::MySqlGatewayStartupSession<StartupFenceSource> session(std::move(connection),
            RP::MySqlGatewayStartupSettings{StatusFence, thread, Custody, ServerUuid(), StatusAccountId,
                StatusRoleId}, source);
        status = RP::InspectGatewayStartup(session, authority, Scope());
    }
    Check(label + "_startup_connection_closed", LeaseGone(thread) && StatusSessions() == "0", StatusSessions());
    auto const disposition = ledger.ReadExecutionDisposition();
    Emit(label + "_startup_detail", true, std::string(Name(status)) + " ledger " + (!disposition ? "unknown" :
        *disposition == RP::ExecutionDisposition::AllReconciled ? "AllReconciled" : "PendingOrUnknown") +
        " audits " + std::to_string(source.audit.audits) + " " + source.audit.auditDetail);
    return status;
}

void CheckStartup(std::string const& label, BootStatus expected, bool held = true)
{
    auto const got = Startup(label, held);
    Check(label, got == expected, Name(got));
}

// Direct SQLite access to the ledger file (HARNESS tamper and readback).
std::string LedgerSql(std::string const& sql)
{
    char const* path = std::getenv("PB59_STATUS_LEDGER");
    sqlite3* db = nullptr;
    std::string out = "error";
    if (path && sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
    {
        out.clear();
        auto row = [](void* text, int columns, char** values, char**) {
            auto& s = *static_cast<std::string*>(text);
            for (int i = 0; i < columns; ++i)
                s += (s.empty() ? "" : ",") + std::string(values[i] ? values[i] : "NULL");
            return 0;
        };
        if (sqlite3_exec(db, sql.c_str(), row, &out, nullptr) != SQLITE_OK)
            out = "error";
    }
    sqlite3_close(db);
    return out;
}

std::string LedgerRows()
{
    return LedgerSql("SELECT (SELECT COUNT(*) FROM approval_spend) || '|' || "
        "(SELECT IFNULL(GROUP_CONCAT(outcome), '-') FROM approval_resolution)");
}

std::string Spent(ClearanceDigest const& approval)
{
    return LedgerSql("SELECT COUNT(*) FROM approval_spend WHERE approval_id = X'" + Hex(approval).substr(2) + "'");
}

#if !PB59_ADMISSION
struct Settled
{
    RP::ApprovalReconciliation result = RP::ApprovalReconciliation::Unconfirmed;
    StatusResult inspectAfter = StatusResult::ConflictingOrUnknown;
    StatusAuthority authority;
    std::string sessionsBetween, sessionsAfter;
    unsigned settleReads = 0;           // authorizations + evidence + audits + terminal reads made by Reconcile alone
};

// Settlement composed directly from the owner's public status surface (E1): DurableRecoveryStatusSource around the
// owner, then DurableApprovalLedger::Reconcile, without MySqlRecoveryStatusOwner::Inspect. Afterwards the same owner
// is asked to Inspect once.
Settled SettleThroughOwner(RP::MySqlRecoveryFence& fence, StatusAuthority authority, StatusEvidence const& signedBy,
    RP::PinnedEvidenceKey const* terminalKey = nullptr)
{
    unsigned long thread = 0;
    auto connection = StatusConnection(thread);
    RP::StartupFence const statusFence = authority.fence;
    RP::MySqlCustodyObserverSettings settings{statusFence, thread, Custody, ServerUuid(), StatusAccountId,
        StatusRoleId};
    ClearanceTransaction const observer{LeaseAllocator(), thread, 1};
    auto const ledger = StatusLedger();
    Settled out;
    out.authority = std::move(authority);
    auto const settle = [&](auto& owner)
    {
        RP::DurableRecoveryStatusSource source(owner, ledger, statusFence, RP::Purpose::RecordRestartMarker,
            signedBy.reviewKey, signedBy.keys);
        RP::RecoveryStatusReader reader(source);
        out.result = ledger.Reconcile(signedBy.spend, StatusIssuer, reader);
        out.settleReads = out.authority.authorizations + out.authority.evidenceReads + out.authority.audits +
            out.authority.terminalReads;
        out.sessionsBetween = StatusSessions();
        RP::GatewayRequest const request{RP::RootIdentity{Scope(), Root}, RP::Purpose::RecordRestartMarker,
            StatusApproval};
        out.inspectAfter = owner.Inspect(request, ledger, RP::Purpose::RecordRestartMarker, signedBy.reviewKey,
            signedBy.keys);
    };
    if (terminalKey)
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, *terminalKey, std::move(connection), std::move(settings),
            observer);
        settle(owner);
    }
    else
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, fence, std::move(connection), std::move(settings),
            observer);
        settle(owner);
    }
    LeaseGone(thread);
    out.sessionsAfter = StatusSessions();
    return out;
}

void CheckSettled(std::string const& label, Settled const& got, RP::ApprovalReconciliation expected)
{
    Check(label + "_reconcile", got.result == expected, Name(got.result));
    Check(label + "_status_connection_closed", got.sessionsAfter == "0", got.sessionsAfter);
    Emit(label + "_detail", true, "settle_reads " + std::to_string(got.settleReads) + " inspect_after " +
        std::string(Name(got.inspectAfter)) + " sessions_between " +
        got.sessionsBetween + " authorizations " + std::to_string(got.authority.authorizations) + " evidence " +
        std::to_string(got.authority.evidenceReads) + " audits " + std::to_string(got.authority.audits) +
        " terminal " + std::to_string(got.authority.terminalReads));
}

// The exact fenced clearance (#243 entry point with binding) as pb59_restart_clearer, approval C, marker approval D.
CS FencedClear(Scenario const& s, ClearanceDigest const& markerApproval)
{
    unsigned long thread = 0;
    auto connection = ClearerConnection(s, socketPath, thread);
    auto settings = ClearSettings(s, thread);
    settings.requirePhysicalFence = true;
    ClearSource source{s, settings.lease, markerApproval};
    auto const primary = Primary();
    RP::MySqlRecoveryFence fence(RawConnection(true), primary);
    RP::ExecutionLease const execution{settings.lease, Fill(0x7B), FenceTimeline};
    auto const status = ClearMySqlRestartGrant(std::move(connection), settings, source,
        RestartGrantClearanceRequest{Scope(), Root, ApprovalC}, MySqlRestartFenceBinding{fence, execution, primary});
    Check("fenced_clearance_lease_gone", LeaseGone(thread));
    Check("fenced_clearance_execution_terminated", fence.ConfirmTerminated(execution, primary));
    return status;
}
#endif

// The clearance principal's own login clears and releases root 1 directly, with no request or approval (#213 path).
bool RawClearRoot()
{
    MySqlSession clr(socketPath, Custody, Expected(), ClearerAccount, clearerPassword);
    Check("clearer_connects", clr.Open());
    std::string const where = " WHERE installation_id = 7 AND realm_id = 1 AND generation = 1 AND ordinal = 1";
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
    bool const exact = committed && audit == "1" && items == "3" && owner == "1";
    Check("raw_clearer_cleared_root_without_request", exact, audit + "/" + items + "/" + owner);
    Check("raw_clear_root_released", RootStateOf(1) == "1|" + ClearerId + "|3" && HeldKeysOf(1) == "0|0",
        RootStateOf(1) + " " + HeldKeysOf(1));
    return exact;
}

// The operator principal's own login inserts the exact marker a Record of D would write, without Record (#213 path).
bool RawMarkerForD(ClearanceDigest const& digest)
{
    std::string const selection = Scalar("SELECT HEX(selection_digest) FROM pb59_custody_grant_write_set WHERE "
        "generation = 1 AND ordinal = 1");
    MySqlSession op(socketPath, Custody, Expected(), OperatorAccount, operatorPassword);
    Check("operator_connects", op.Open());
    unsigned const error = Try(op, "INSERT INTO pb59_custody_restart_marker (installation_id, realm_id, generation, "
        "ordinal, restore_epoch, seal_allocator, selection_digest, review_digest, operator_id) VALUES (7, 1, 1, 1, "
        "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", 0x" + selection + ", " + Hex(digest) + ", '" +
        OperatorId + "')");
    Check("DEFECT_E4_operator_raw_marker_for_d_inserted", error == 0, std::to_string(error));
    return error == 0;
}

#if !PB59_ADMISSION
// E3: the real ledger and startup gate, reconciled through the owner-backed composition, then the fenced clear.
void Startup244ReconciledThenCleared(Scenario const& s)
{
    StatusRun run(s);
    CheckStartup("ACCEPTED_empty_ledger_held_root_unresolved", BootStatus::Unresolved);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    CheckStartup("ACCEPTED_recorded_pending_unresolved", BootStatus::Unresolved);
    CheckStartup("ACCEPTED_startup_fence_absent_unconfirmed", BootStatus::Unconfirmed, false);

    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("DEFECT_E1_owner_backed_reconcile_without_inspect", settled,
        RP::ApprovalReconciliation::Committed);
    Check("ledger_exact_success", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy));
    Check("ACCEPTED_owner_refuses_inspect_after_settlement", settled.inspectAfter ==
        StatusResult::ConflictingOrUnknown, Name(settled.inspectAfter));
    CheckStartup("ACCEPTED_reconciled_but_root_held_unresolved", BootStatus::Unresolved);

    auto const cleared = FencedClear(s, run.signedBy.digest);
    Check("fenced_clearance_cleared", cleared == CS::ClearedDurably, Name(cleared));
    CheckStartup("ACCEPTED_reconciled_and_cleared_ready", BootStatus::Ready);
    Check("DEFECT_E5_executed_clear_approval_never_spent_in_ledger", Consumed(ApprovalC) == "1" &&
        Spent(ApprovalC) == "0" && LedgerRows() == "1|2", Consumed(ApprovalC) + " " + Spent(ApprovalC) + " " +
        LedgerRows());

    // HARNESS ledger tampering after Ready: each must keep startup from Ready.
    Check("ledger_trigger_added", LedgerSql("CREATE TRIGGER pb59_t AFTER INSERT ON approval_spend BEGIN SELECT 1; "
        "END") == "");
    CheckStartup("ACCEPTED_ledger_trigger_unconfirmed", BootStatus::Unconfirmed);
    Check("ledger_trigger_dropped", LedgerSql("DROP TRIGGER pb59_t") == "");
    Check("ledger_orphan_resolution_added", LedgerSql("INSERT INTO approval_resolution VALUES (randomblob(32), "
        "X'00', 2)") == "");
    CheckStartup("ACCEPTED_orphan_resolution_unresolved", BootStatus::Unresolved);
    Check("ledger_orphan_resolution_removed", LedgerSql("DELETE FROM approval_resolution WHERE evidence = X'00'") ==
        "");
    Check("ledger_unrelated_pending_spend_added", LedgerSql("INSERT INTO approval_spend VALUES (randomblob(32), "
        "X'00')") == "");
    CheckStartup("ACCEPTED_unrelated_pending_spend_unresolved", BootStatus::Unresolved);
    Check("ledger_unrelated_pending_spend_removed", LedgerSql("DELETE FROM approval_spend WHERE evidence = X'00'") ==
        "");
    {
        auto const other = RP::DurableApprovalLedger(std::getenv("PB59_STATUS_LEDGER"), ClearanceDigest{62});
        Check("ACCEPTED_other_instance_disposition_unknown", !other.ReadExecutionDisposition().has_value());
    }
    CheckStartup("ACCEPTED_restored_ledger_ready", BootStatus::Ready);
}

// E3: the fenced clear runs before any reconcile. Fail-closed, and nothing can settle the spend afterwards.
void Startup244ClearedBeforeReconcile(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto const cleared = FencedClear(s, run.signedBy.digest);
    Check("fenced_clearance_cleared", cleared == CS::ClearedDurably, Name(cleared));
    CheckStartup("ACCEPTED_custody_clear_ledger_pending_unresolved", BootStatus::Unresolved);
    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("ACCEPTED_reconcile_after_clear_refused", settled, RP::ApprovalReconciliation::Refused);
    Check("ledger_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    CheckStartup("GAP_spend_unsettleable_after_clear_unresolved", BootStatus::Unresolved);
}

// E5: neither execution spends anything in the ledger; startup reaches Ready on custody alone.
void Startup244UnspentExecutions(Scenario const& s)
{
    StatusRun run(s);
    auto const status = run.Record();
    Check("fenced_marker_recorded_without_ledger_spend", status == S::RecordedDurably, Name(status));
    auto const cleared = FencedClear(s, run.signedBy.digest);
    Check("fenced_clearance_cleared_without_ledger_spend", cleared == CS::ClearedDurably, Name(cleared));
    Check("approvals_d_and_c_consumed_in_custody", Consumed(run.signedBy.digest) + Consumed(ApprovalC) == "11");
    Check("ledger_empty", LedgerRows() == "0|-", LedgerRows());
    CheckStartup("DEFECT_E5_unspent_record_and_clear_reach_ready", BootStatus::Ready);
}

// E4 L2: the worker spends and terminates without recording; the operator's raw marker is settled as success, and
// the exact fenced clear then takes startup to Ready. D is never consumed.
void Launder244RawMarker(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    Check("no_marker_before_forgery", Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker") == "0");
    RawMarkerForD(run.signedBy.digest);
    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("DEFECT_E4_raw_marker_settled", settled, RP::ApprovalReconciliation::Committed);
    Check("DEFECT_E4_ledger_records_success_for_unrecorded_spend", LedgerRead(run.signedBy) == "5",
        LedgerRead(run.signedBy));
    Check("d_never_consumed", Consumed(run.signedBy.digest) == "0", Consumed(run.signedBy.digest));
    CheckStartup("ACCEPTED_root_held_unresolved", BootStatus::Unresolved);
    auto const cleared = FencedClear(s, run.signedBy.digest);
    Check("DEFECT_E4_fenced_clear_accepts_raw_marker", cleared == CS::ClearedDurably, Name(cleared));
    CheckStartup("DEFECT_E4_raw_marker_chain_reaches_ready", BootStatus::Ready);
}

// E4 L3: an honest StillHeld settlement, then the clearer's raw clear of the same root takes startup to Ready.
void Launder244RawClearAfterStillHeld(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("still_held_settled", settled, RP::ApprovalReconciliation::Committed);
    Check("ledger_exact_still_held", LedgerRead(run.signedBy) == "4", LedgerRead(run.signedBy));
    CheckStartup("ACCEPTED_still_held_root_unresolved", BootStatus::Unresolved);
    RawClearRoot();
    Check("no_approval_consumed", Consumed(run.signedBy.digest) + Consumed(ApprovalC) == "00");
    CheckStartup("DEFECT_E4_raw_clear_after_still_held_reaches_ready", BootStatus::Ready);
}

// E4 L1: the raw clear comes before any settlement. Status sees no held root; the spend can never settle.
void Launder244RawClearBeforeReconcile(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    RawClearRoot();
    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("ACCEPTED_raw_cleared_root_refused", settled, RP::ApprovalReconciliation::Refused);
    Check("ledger_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    CheckStartup("ACCEPTED_raw_clear_pending_spend_unresolved", BootStatus::Unresolved);
}

// E1: a status source that is not the owner. It authenticates the real signed evidence, then claims termination and
// returns a held, marker-free snapshot without touching MySQL.
struct ForgedStatusSource
{
    StatusEvidence const& signedBy;
    unsigned reads = 0;

    std::optional<RP::ReconciliationAttempt> ReadAuthenticatedAttempt(RP::GatewayRequest const& request)
    {
        ++reads;
        auto const& evidence = signedBy.evidence;
        return RP::AuthenticateRecoveryStatusAttempt(request, signedBy.reviewKey, signedBy.keys, evidence.proof,
            evidence.signatures);
    }

    bool ExecutionFencedAndTerminal(RP::ReconciliationAttempt const&) { return true; }

    std::optional<RP::CustodyStatusSnapshot> ReadPrimarySnapshot(RP::ReconciliationAttempt const& attempt)
    {
        return RP::CustodyStatusSnapshot{attempt.approved.target, attempt.execution.timeline, attempt.original,
            attempt.child, attempt.journal, std::nullopt, RP::CustodyAudit{RP::AuditState::Unresolved, {}, {}, {}},
            {attempt.original.owner}, attempt.original.items};
    }
};

static_assert(RP::GatewayStatusSource<ForgedStatusSource>);

void Settle244ForgedSource(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const sessions = StatusSessions();
    ForgedStatusSource forged{run.signedBy};
    RP::RecoveryStatusReader reader(forged);
    auto const result = StatusLedger().Reconcile(run.signedBy.spend, StatusIssuer, reader);
    Check("DEFECT_E1_forged_source_settles", result == RP::ApprovalReconciliation::Committed, Name(result));
    Check("DEFECT_E1_ledger_still_held_contradicts_recorded_marker", LedgerRead(run.signedBy) == "4" &&
        Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker") == "1", LedgerRead(run.signedBy));
    Check("forged_settlement_opened_no_status_session", sessions == "0" && StatusSessions() == "0" &&
        forged.reads == 1, StatusSessions());
    auto const settled = SettleThroughOwner(run.fence, Holding(run.signedBy), run.signedBy);
    CheckSettled("DEFECT_E1_false_outcome_final_true_status_ignored", settled,
        RP::ApprovalReconciliation::AlreadyRecorded);
    Check("already_recorded_settlement_reads_nothing", settled.settleReads == 0,
        std::to_string(settled.settleReads));
    Check("ACCEPTED_owner_inspect_still_sees_recorded_marker", settled.inspectAfter ==
        StatusResult::MatchingDurableSuccess, Name(settled.inspectAfter));
    CheckStartup("ACCEPTED_root_held_unresolved", BootStatus::Unresolved);
    auto const cleared = FencedClear(s, run.signedBy.digest);
    Check("fenced_clearance_cleared", cleared == CS::ClearedDurably, Name(cleared));
    CheckStartup("DEFECT_E1_forged_still_held_outcome_reaches_ready", BootStatus::Ready);
}

// E1 in retained mode: the owner-backed composition settles after the original observer is gone.
void Settle244RetainedOwnerBacked(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    auto const witness = Attest(*observed, run.signedBy);
    Check("original_observer_killed", KillFenceObserver());
    auto got = SettleThroughOwner(run.fence, Retained(run.signedBy, std::nullopt), run.signedBy, &TerminalKey);
    CheckSettled("ACCEPTED_no_witness_refused", got, RP::ApprovalReconciliation::Refused);
    auto wrong = Retained(run.signedBy, witness);
    wrong.callerAuthorized = false;
    got = SettleThroughOwner(run.fence, std::move(wrong), run.signedBy, &TerminalKey);
    CheckSettled("ACCEPTED_wrong_caller_refused", got, RP::ApprovalReconciliation::Refused);
    Check("ledger_pending_after_refusals", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    got = SettleThroughOwner(run.fence, Retained(run.signedBy, witness), run.signedBy, &TerminalKey);
    CheckSettled("DEFECT_E1_retained_owner_backed_reconcile_without_inspect", got,
        RP::ApprovalReconciliation::Committed);
    Check("retained_settled_witness_read_twice", got.settleReads > 0 && got.authority.terminalReads == 2 &&
        got.authority.audits == 1);
    Check("ledger_exact_success", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy));
    got = SettleThroughOwner(run.fence, Retained(run.signedBy, witness), run.signedBy, &TerminalKey);
    CheckSettled("ACCEPTED_repeat_already_recorded", got, RP::ApprovalReconciliation::AlreadyRecorded);
    Check("repeat_settlement_reads_nothing", got.settleReads == 0, std::to_string(got.settleReads));
}

// E6: today the owner accepts any pinned terminal key that verifies the witness. Each role's key (same issuer
// identity as the spend) stands in for the terminal signer.
void Role244TerminalKeyRoles(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const custody = StatusCustody();
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    auto const& signedBy = run.signedBy;
    auto const witness = RP::BindTerminalRecoveryWitness(*observed, signedBy.spend, StatusIssuer, 30);
    Check("witness_bound", witness.has_value());
    if (!witness)
        return;
    Check("original_observer_killed", KillFenceObserver());
    auto const accepted = [&](std::string const& label, RP::Test::Ed25519Fixture const& key,
        RP::ReviewIssuer const& issuer, StatusResult expected)
    {
        auto const pinned = key.Pinned(issuer).value();
        auto const bytes = RP::EncodeTerminalRecoveryWitness(*witness, issuer).value();
        RP::SignedTerminalRecoveryEvidence const evidence{*witness,
            {issuer, key.Sign(bytes), RP::EvidenceDigest(bytes).value()}};
        StatusOptions options;
        options.terminalKey = &pinned;
        auto const got = InspectStatus(run.fence, Retained(signedBy, evidence), signedBy, options);
        CheckInspected(label, got, expected);
    };
    accepted("DEFECT_E6_terminal_key_is_spend_key", spender, StatusIssuer, StatusResult::MatchingDurableSuccess);
    accepted("DEFECT_E6_terminal_key_is_review_key", reviewer, StatusIssuer, StatusResult::MatchingDurableSuccess);
    accepted("DEFECT_E6_terminal_key_is_intent_key", intenter, StatusIssuer, StatusResult::MatchingDurableSuccess);
    accepted("DEFECT_E6_terminal_key_is_witness_key", witnesser, StatusIssuer, StatusResult::MatchingDurableSuccess);
    accepted("DEFECT_E6_terminal_key_is_marker_key", markerSigner, StatusIssuer,
        StatusResult::MatchingDurableSuccess);
    accepted("ACCEPTED_independent_issuer_terminal_key", terminalSigner, RP::ReviewIssuer{Fill(0x72), 1},
        StatusResult::MatchingDurableSuccess);
    Check("DEFECT_E6_spend_and_terminal_share_issuer_identity", TerminalKey.identity.issuer == StatusIssuer.issuer &&
        TerminalKey.identity.keyVersion == StatusIssuer.keyVersion);
    {
        // Cross-record replay: the spender's real spend signature presented as the terminal witness signature.
        auto const spendKey = spender.Pinned(StatusIssuer).value();
        RP::SignedTerminalRecoveryEvidence const replay{*witness, signedBy.evidence.signatures.spentApproval};
        StatusOptions options;
        options.terminalKey = &spendKey;
        auto const got = InspectStatus(run.fence, Retained(signedBy, replay), signedBy, options);
        CheckInspected("ACCEPTED_spend_signature_replayed_as_witness_refused", got,
            StatusResult::ConflictingOrUnknown);
    }
    Check("no_custody_mutation", StatusCustody() == custody);
    Check("ledger_receipt_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
}
#endif

// ---- Future-pin refusal controls (CS01 #80 7516150605) ----------------------------------------------------------
//
// PREPARED, NOT RUN. These cases state the refusal the E1/E2, E5 and E6 implementation must give, on top of the frozen
// #250 characterization. They compile against #244 8c8cf0ef so they are ready for the exact new pin, where the
// characterization's DEFECT_* checks are expected to flip. On 8c8cf0ef the REFUSE_* checks fail by design (the
// defects are present), so nothing here is run until the exact new source exists.
//
// Labels: REFUSE_E1/E4/E5/E6_* is the refusal the new pin must give; POSITIVE_* is the sanctioned path that must
// still succeed, so a refusal is not a blanket failure; LAYER_* is emitted, recording which layer refused.
//
// ADAPT points: the only places the new pin's API enters. Each is a single function below.
//   SanctionedSettle  - the settlement entry point (today: the owner-backed composition, the only settlement surface).
//   ForgedSettle      - feeds a non-owner status source into that entry point
//                       (today: DurableApprovalLedger::Reconcile).
//   OwnerSurfaceSettle - the owner's public surface without Inspect (today: DurableRecoveryStatusSource + Reconcile).
//                        If the new pin removes that surface, replace the call with a static_assert that it is gone.
//   ExecutionSpend    - the spend that admission couples to an execution (today: TrySpend, uncoupled).
// Each case's end state (marker count, root held or cleared) depends on the refusing layer, so FencePhase only emits
// it for these cases (Scenario::refusalOpenEnd).

RP::ReviewIssuer const FutureTerminalIssuer{Fill(0x72), 1};
RP::PinnedEvidenceKey const FutureTerminalKey = terminalSigner.Pinned(FutureTerminalIssuer).value();

std::optional<RP::SignedTerminalRecoveryEvidence> AttestUnder(RP::PhysicalRecoveryIdentity const& observed,
    StatusEvidence const& signedBy, RP::Test::Ed25519Fixture const& key, RP::ReviewIssuer const& issuer)
{
    auto const witness = RP::BindTerminalRecoveryWitness(observed, signedBy.spend, StatusIssuer, 30);
    if (!witness)
        return std::nullopt;
    auto const bytes = RP::EncodeTerminalRecoveryWitness(*witness, issuer);
    if (!bytes)
        return std::nullopt;
    return RP::SignedTerminalRecoveryEvidence{*witness, {issuer, key.Sign(*bytes), RP::EvidenceDigest(*bytes).value()}};
}

#if !PB59_ADMISSION
struct SettleAttempt
{
    RP::ApprovalReconciliation result = RP::ApprovalReconciliation::Unconfirmed;
    StatusAuthority authority;
};

// ADAPT: the sanctioned settlement entry point of the new pin.
SettleAttempt SanctionedSettle(RP::MySqlRecoveryFence& fence, StatusAuthority authority, StatusEvidence const& signedBy,
    RP::PinnedEvidenceKey const* terminalKey = nullptr)
{
    auto settled = SettleThroughOwner(fence, std::move(authority), signedBy, terminalKey);
    return {settled.result, std::move(settled.authority)};
}

// ADAPT: the owner's public status surface composed without Inspect.
RP::ApprovalReconciliation OwnerSurfaceSettle(RP::MySqlRecoveryFence& fence, StatusAuthority authority,
    StatusEvidence const& signedBy, RP::PinnedEvidenceKey const* terminalKey = nullptr)
{
    return SettleThroughOwner(fence, std::move(authority), signedBy, terminalKey).result;
}

// A status source that is not the owner: real signed evidence, a claimed termination and a fabricated snapshot, with
// or without the exact marker. It never opens MySQL.
struct FalseStatusSource
{
    StatusEvidence const& signedBy;
    bool withMarker = false;
    unsigned reads = 0;

    std::optional<RP::ReconciliationAttempt> ReadAuthenticatedAttempt(RP::GatewayRequest const& request)
    {
        ++reads;
        auto const& evidence = signedBy.evidence;
        return RP::AuthenticateRecoveryStatusAttempt(request, signedBy.reviewKey, signedBy.keys, evidence.proof,
            evidence.signatures);
    }

    bool ExecutionFencedAndTerminal(RP::ReconciliationAttempt const&) { return true; }

    std::optional<RP::CustodyStatusSnapshot> ReadPrimarySnapshot(RP::ReconciliationAttempt const& attempt)
    {
        std::optional<RecordedRestartGrantMarker> marker;
        if (withMarker && attempt.journal)
            marker = RecordedRestartGrantMarker{attempt.approved.target.scope, attempt.approved.target.root,
                attempt.journal->sealAllocator, attempt.journal->journalDigest, attempt.approved.reviewDigest,
                attempt.approved.operatorId};
        return RP::CustodyStatusSnapshot{attempt.approved.target, attempt.execution.timeline, attempt.original,
            attempt.child, attempt.journal, std::move(marker),
            RP::CustodyAudit{RP::AuditState::Unresolved, {}, {}, {}}, {attempt.original.owner},
            attempt.original.items};
    }
};

static_assert(RP::GatewayStatusSource<FalseStatusSource>);

// ADAPT: feeds the non-owner source into the settlement entry point.
RP::ApprovalReconciliation ForgedSettle(FalseStatusSource& source)
{
    RP::RecoveryStatusReader reader(source);
    return StatusLedger().Reconcile(source.signedBy.spend, StatusIssuer, reader);
}

// ADAPT: the ledger spend that admission couples to the execution.
bool ExecutionSpend(StatusEvidence const& signedBy)
{
    return StatusLedger().TrySpend(signedBy.spend, StatusIssuer) == RP::ApprovalSpend::Committed;
}

bool Settles(RP::ApprovalReconciliation result)
{
    return result == RP::ApprovalReconciliation::Committed;
}

// E1: a non-owner source with a false StillHeld (the marker is durably recorded) must not settle.
void RefuseE1NonOwnerStillHeld(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    FalseStatusSource forged{run.signedBy, false};
    auto const result = ForgedSettle(forged);
    Emit("LAYER_non_owner_still_held", true, std::string(Name(result)) + " reads " + std::to_string(forged.reads));
    Check("REFUSE_E1_non_owner_still_held_not_settled", !Settles(result), Name(result));
    Check("REFUSE_E1_ledger_still_pending_after_non_owner", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    auto const sanctioned = SanctionedSettle(run.fence, Holding(run.signedBy), run.signedBy);
    Check("POSITIVE_sanctioned_settles_true_success", Settles(sanctioned.result) && LedgerRead(run.signedBy) == "5",
        std::string(Name(sanctioned.result)) + " " + LedgerRead(run.signedBy));
}

// E1: a non-owner source with a false MatchingDurableSuccess (nothing was recorded) must not settle.
void RefuseE1NonOwnerSuccess(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    FalseStatusSource forged{run.signedBy, true};
    auto const result = ForgedSettle(forged);
    Emit("LAYER_non_owner_success", true, std::string(Name(result)) + " reads " + std::to_string(forged.reads));
    Check("REFUSE_E1_non_owner_success_not_settled", !Settles(result), Name(result));
    Check("REFUSE_E1_ledger_not_success", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    auto const sanctioned = SanctionedSettle(run.fence, Holding(run.signedBy), run.signedBy);
    Check("POSITIVE_sanctioned_settles_true_still_held", Settles(sanctioned.result) &&
        LedgerRead(run.signedBy) == "4", std::string(Name(sanctioned.result)) + " " + LedgerRead(run.signedBy));
}

// E1: the owner's public surface without Inspect must not settle, live or retained, nor with an overlapping
// terminal key (#249 checks that only inside Inspect).
void RefuseE1OwnerSurface(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto result = OwnerSurfaceSettle(run.fence, Holding(run.signedBy), run.signedBy);
    Check("REFUSE_E1_owner_surface_live_not_settled", !Settles(result), Name(result));
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    auto const exact = AttestUnder(*observed, run.signedBy, terminalSigner, FutureTerminalIssuer);
    auto const spendKey = spender.Pinned(StatusIssuer).value();
    auto const overlapping = AttestUnder(*observed, run.signedBy, spender, StatusIssuer);
    Check("witnesses_signed", exact.has_value() && overlapping.has_value());
    Check("original_observer_killed", KillFenceObserver());
    result = OwnerSurfaceSettle(run.fence, Retained(run.signedBy, exact), run.signedBy, &FutureTerminalKey);
    Check("REFUSE_E1_owner_surface_retained_not_settled", !Settles(result), Name(result));
    result = OwnerSurfaceSettle(run.fence, Retained(run.signedBy, overlapping), run.signedBy, &spendKey);
    Check("REFUSE_E6_overlapping_terminal_key_via_owner_surface_not_settled", !Settles(result), Name(result));
    Check("REFUSE_E1_ledger_still_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    auto const sanctioned = SanctionedSettle(run.fence, Retained(run.signedBy, exact), run.signedBy,
        &FutureTerminalKey);
    Check("POSITIVE_sanctioned_retained_settles", Settles(sanctioned.result) && LedgerRead(run.signedBy) == "5",
        std::string(Name(sanctioned.result)) + " " + LedgerRead(run.signedBy));
}

// E1/E2: a revocation landing after the Nth authorization, for every N the settlement reaches, must never let that
// settlement commit. The first attempt in which the revocation never fires is unrevoked and must commit. The
// revocation is the caller's (callerAuthorized) or the status role's SELECT on the marker table.
void RefuseE1RevokedAcrossCommit(Scenario const& s, bool grant)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    std::string const marker = C + "pb59_custody_restart_marker";
    std::string trail;
    bool revokedSettled = false, positive = false;
    for (unsigned n = 1; n <= 64; ++n)
    {
        auto authority = Holding(run.signedBy);
        authority.revokeAfterAuthorization = n;
        if (grant)
            authority.onRevoke = [marker] {
                if (!Admin().Raw("REVOKE SELECT ON " + marker + " FROM " + StatusRole))
                    throw std::runtime_error("revoke");     // falls back to revoking the caller
            };
        auto const got = SanctionedSettle(run.fence, std::move(authority), run.signedBy);
        bool const fired = got.authority.authorizations >= n;
        if (grant)
            Check("marker_select_restored_" + std::to_string(n), Admin().Raw("GRANT SELECT ON " + marker + " TO " +
                StatusRole));
        trail += std::to_string(n) + ":" + Name(got.result) + (fired ? "" : "(unrevoked)") + " ";
        if (!fired)
        {
            positive = Settles(got.result) && LedgerRead(run.signedBy) == "5";
            break;
        }
        if (Settles(got.result))
        {
            revokedSettled = true;
            break;
        }
    }
    std::string const what = grant ? "grant" : "caller";
    Emit("LAYER_revocation_trail_" + what, true, trail);
    Check("REFUSE_E1_" + what + "_revoked_after_any_authorization_never_settles", !revokedSettled, trail);
    Check("POSITIVE_unrevoked_settlement_commits_" + what, positive, trail);
}

// E4: the operator's raw marker for an unrecorded spend must neither settle as success nor lead to Ready.
void RefuseE4RawMarker(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    std::string const selection = Scalar("SELECT HEX(selection_digest) FROM pb59_custody_grant_write_set WHERE "
        "generation = 1 AND ordinal = 1");
    unsigned error = 0;
    {
        MySqlSession op(socketPath, Custody, Expected(), OperatorAccount, operatorPassword);
        Check("operator_connects", op.Open());
        error = Try(op, "INSERT INTO pb59_custody_restart_marker (installation_id, realm_id, generation, ordinal, "
            "restore_epoch, seal_allocator, selection_digest, review_digest, operator_id) VALUES (7, 1, 1, 1, "
            "0x0102030405060708090A0B0C0D0E0F10, " + Hex(Allocator()) + ", 0x" + selection + ", " +
            Hex(run.signedBy.digest) + ", '" + OperatorId + "')");
    }
    auto const settled = SanctionedSettle(run.fence, Holding(run.signedBy), run.signedBy);
    auto const cleared = FencedClear(s, run.signedBy.digest);
    auto const boot = Startup("raw_marker_chain");
    Emit("LAYER_raw_marker", true, "insert " + std::to_string(error) + " settle " + Name(settled.result) +
        " ledger " + LedgerRead(run.signedBy) + " clear " + Name(cleared) + " startup " + Name(boot));
    Check("REFUSE_E4_raw_marker_not_settled_as_success", LedgerRead(run.signedBy) != "5", LedgerRead(run.signedBy));
    Check("REFUSE_E4_raw_marker_chain_not_ready", boot != BootStatus::Ready, Name(boot));
    Check("d_never_consumed", Consumed(run.signedBy.digest) == "0", Consumed(run.signedBy.digest));
}

// E4: after an honest StillHeld settlement, the clearer's raw clear must not lead to Ready.
void RefuseE4RawClear(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    Check("worker_closed_without_record", run.worker.Close());
    Check("execution_confirmed_terminated", run.fence.ConfirmTerminated(run.worker.execution, run.primary));
    auto const settled = SanctionedSettle(run.fence, Holding(run.signedBy), run.signedBy);
    Check("POSITIVE_sanctioned_settles_still_held", Settles(settled.result) && LedgerRead(run.signedBy) == "4",
        std::string(Name(settled.result)) + " " + LedgerRead(run.signedBy));
    std::string applied = "e";
    {
        MySqlSession clr(socketPath, Custody, Expected(), ClearerAccount, clearerPassword);
        Check("clearer_connects", clr.Open());
        std::string const where = " WHERE installation_id = 7 AND realm_id = 1 AND generation = 1 AND ordinal = 1";
        bool const done = clr.Raw("START TRANSACTION") &&
            clr.Raw("UPDATE pb59_custody_attempt SET cleared_at = NOW(6), resolved_by = '" + ClearerId +
                "', resolution_code = 3, evidence_digest = " + Hex(Fill(0x77)) + where) &&
            clr.Raw("DELETE FROM pb59_custody_active_item" + where) &&
            clr.Raw("DELETE FROM pb59_custody_active_owner" + where) && clr.Raw("COMMIT");
        applied = done ? "committed" : "e" + std::to_string(clr.Errors().empty() ? 0u : clr.Errors().back());
    }
    auto const boot = Startup("raw_clear");
    Emit("LAYER_raw_clear", true, "clear " + applied + " root " + RootStateOf(1) + " " + HeldKeysOf(1) +
        " startup " + Name(boot));
    Check("REFUSE_E4_raw_clear_not_ready", boot != BootStatus::Ready, Name(boot));
    Check("no_approval_consumed", Consumed(run.signedBy.digest) + Consumed(ApprovalC) == "00");
}

// E5: a record with no coupled ledger spend must not execute; with the spend, a new lease records.
void RefuseE5UnspentRecord(Scenario const& s)
{
    StatusRun run(s);
    auto const status = run.worker.Record(run.signedBy.digest);
    Check("worker_thread_gone", LeaseGone(run.worker.thread));
    Emit("LAYER_unspent_record", true, std::string(Name(status)) + " consumed " + Consumed(run.signedBy.digest));
    Check("REFUSE_E5_unspent_record_not_executed", status != S::RecordedDurably &&
        Consumed(run.signedBy.digest) == "0" && Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker") == "0",
        Name(status));
    FencedWorker second(s, socketPath, true);
    Check("second_worker_bound", second.Bind(run.fence, run.primary));
    run.signedBy.Lease(second.execution);
    Check("execution_spend_committed", ExecutionSpend(run.signedBy));
    auto const spent = second.Record(run.signedBy.digest);
    Check("second_worker_thread_gone", LeaseGone(second.thread));
    Check("POSITIVE_spent_record_executes", spent == S::RecordedDurably, Name(spent));
    CheckStartup("POSITIVE_recorded_root_held_unresolved", BootStatus::Unresolved);
}

// E5: a clearance whose approval C has no coupled ledger spend must not execute, and startup stays short of Ready.
// FIXTURE BLOCKER: the harness has no signed ClearRestart spend, so the positive clearance needs the new pin's
// fixture (see the doc).
void RefuseE5UnspentClear(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto const settled = SanctionedSettle(run.fence, Holding(run.signedBy), run.signedBy);
    Check("POSITIVE_sanctioned_settles", Settles(settled.result) && LedgerRead(run.signedBy) == "5",
        Name(settled.result));
    auto const cleared = FencedClear(s, run.signedBy.digest);
    auto const boot = Startup("unspent_clear");
    Emit("LAYER_unspent_clear", true, std::string(Name(cleared)) + " consumed " + Consumed(ApprovalC) + " startup " +
        Name(boot));
    Check("REFUSE_E5_unspent_clear_not_executed", cleared != CS::ClearedDurably && Consumed(ApprovalC) == "0",
        Name(cleared));
    Check("REFUSE_E5_unspent_clear_not_ready", boot != BootStatus::Ready, Name(boot));
    Emit("BLOCKED_positive_spent_clear_needs_clear_restart_spend_fixture", true, "");
}

// E6: every overlapping or invalid terminal key is refused before any evidence read or snapshot; a terminal key under
// an independent issuer with its own public key is the positive control.
void RefuseE6TerminalOverlap(Scenario const& s)
{
    StatusRun run(s);
    run.Spend();
    auto const status = run.Record();
    Check("fenced_marker_recorded", status == S::RecordedDurably, Name(status));
    auto const observed = run.fence.ObserveTermination(run.worker.execution, run.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    Check("original_observer_killed", KillFenceObserver());
    auto const& signedBy = run.signedBy;
    auto const refused = [&](std::string const& label, RP::Test::Ed25519Fixture const& key,
        RP::ReviewIssuer const& issuer)
    {
        auto pinned = key.Pinned(issuer);
        if (!pinned)
        {
            Emit(label + "_not_pinnable", true, "");
            return;
        }
        StatusOptions options;
        options.terminalKey = &*pinned;
        auto const got = InspectStatus(run.fence, Retained(signedBy, AttestUnder(*observed, signedBy, key, issuer)),
            signedBy, options);
        CheckInspected(label, got, StatusResult::ConflictingOrUnknown);
        Check(label + "_before_any_read", got.authority.authorizations == 0 && got.authority.evidenceReads == 0 &&
            got.authority.terminalReads == 0 && got.authority.audits == 0 && got.ran.total == 0, got.ran.text);
    };
    RP::ReviewIssuer const otherIssuer{Fill(0x73), 1};
    // Identity overlap: each role's key under the shared evidence issuer.
    refused("REFUSE_E6_spend_key", spender, StatusIssuer);
    refused("REFUSE_E6_review_key", reviewer, StatusIssuer);
    refused("REFUSE_E6_intent_key", intenter, StatusIssuer);
    refused("REFUSE_E6_materialization_key", witnesser, StatusIssuer);
    refused("REFUSE_E6_marker_key", markerSigner, StatusIssuer);
    refused("REFUSE_E6_legacy_child_key", legacySigner, StatusIssuer);
    // Issuer overlap with a distinct key (the frozen #248/#250 TerminalKey), and under another key version.
    refused("REFUSE_E6_distinct_key_shared_issuer", terminalSigner, StatusIssuer);
    refused("REFUSE_E6_distinct_key_shared_issuer_other_version", terminalSigner,
        RP::ReviewIssuer{StatusIssuer.issuer, 2});
    // Public-key overlap under an independent issuer.
    refused("REFUSE_E6_spend_public_key_other_issuer", spender, otherIssuer);
    refused("REFUSE_E6_review_public_key_other_issuer", reviewer, otherIssuer);
    // Invalid identity.
    refused("REFUSE_E6_zero_key_version", terminalSigner, RP::ReviewIssuer{Fill(0x72), 0});
    refused("REFUSE_E6_zero_issuer", terminalSigner, RP::ReviewIssuer{ClearanceDigest{}, 1});
    StatusOptions options;
    options.terminalKey = &FutureTerminalKey;
    auto const got = InspectStatus(run.fence, Retained(signedBy, AttestUnder(*observed, signedBy, terminalSigner,
        FutureTerminalIssuer)), signedBy, options);
    CheckInspected("POSITIVE_independent_terminal_signer", got, StatusResult::MatchingDurableSuccess);
    Check("ledger_receipt_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
}
#endif

#if !PB59_ADMISSION
void FencePhase(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    std::string const before = InventoryFingerprint();
    switch (s.fence)
    {
        case Fence::BindRecordTerminated: FenceBindRecordTerminated(s); break;
        case Fence::NoThreadsSelect: FenceNoThreadsSelect(s); break;
        case Fence::LookupRevokedAfterBind: FenceLookupRevokedAfterBind(s); break;
        case Fence::ObserverLost: FenceObserverLost(s); break;
        case Fence::WrongPrimary: FenceWrongPrimary(s); break;
        case Fence::IdentitySpoofed: FenceIdentitySpoofed(s); break;
        case Fence::SessionStates: FenceSessionStates(s); break;
        case Fence::UncertainCommit: FenceUncertainCommit(s); break;
        case Fence::ClientClosedServerRunning: FenceClientClosedServerRunning(s); break;
        case Fence::GatewayAbsentBind: Fence232GatewayAbsentBind(s); break;
        case Fence::FailedBindGates: Fence232FailedBindGates(s); break;
        case Fence::GatewayBoundRecordAndClear: Fence232GatewayBoundRecordAndClear(s); break;
        case Fence::DriftBeforeBegin: Fence232DriftBeforeBegin(s); break;
        case Fence::DriftBeforeCommit: Fence232DriftBeforeCommit(s, true); break;
        case Fence::DriftBeforeCommitUnfenced: Fence232DriftBeforeCommit(s, false); break;
        case Fence::DriftBeforeInsert: Fence243DriftBeforeInsert(s); break;
        case Fence::EntryPointBinding: Fence243EntryPointBinding(s); break;
        case Fence::StatusMatchingRecord: Status240MatchingRecord(s); break;
        case Fence::StatusOutcomeVsTermination: Status240OutcomeVsTermination(s); break;
        case Fence::StatusCaller: Status240Caller(s); break;
        case Fence::StatusLedgerReceipt: Status240LedgerReceipt(s); break;
        case Fence::StatusObservers: Status240Observers(s); break;
        case Fence::StatusEvidenceAndTermination: Status240EvidenceAndTermination(s); break;
        case Fence::RetainedAfterObserverLoss: Status244AfterObserverLoss(s); break;
        case Fence::RetainedAbsentBeforeRetention: Status244AbsentBeforeRetention(s); break;
        case Fence::RetainedWitnessForgeries: Status244WitnessForgeries(s); break;
        case Fence::RetainedRevocationAndLedger: Status244RevocationAndLedger(s); break;
        case Fence::StartupReconciledThenCleared: Startup244ReconciledThenCleared(s); break;
        case Fence::StartupClearedBeforeReconcile: Startup244ClearedBeforeReconcile(s); break;
        case Fence::StartupUnspentExecutions: Startup244UnspentExecutions(s); break;
        case Fence::LaunderRawMarker: Launder244RawMarker(s); break;
        case Fence::LaunderRawClearAfterStillHeld: Launder244RawClearAfterStillHeld(s); break;
        case Fence::LaunderRawClearBeforeReconcile: Launder244RawClearBeforeReconcile(s); break;
        case Fence::SettleForgedSource: Settle244ForgedSource(s); break;
        case Fence::SettleRetainedOwnerBacked: Settle244RetainedOwnerBacked(s); break;
        case Fence::RoleTerminalKeyRoles: Role244TerminalKeyRoles(s); break;
        case Fence::RefuseNonOwnerStillHeld: RefuseE1NonOwnerStillHeld(s); break;
        case Fence::RefuseNonOwnerSuccess: RefuseE1NonOwnerSuccess(s); break;
        case Fence::RefuseOwnerSurface: RefuseE1OwnerSurface(s); break;
        case Fence::RefuseRevokedCaller: RefuseE1RevokedAcrossCommit(s, false); break;
        case Fence::RefuseRevokedGrant: RefuseE1RevokedAcrossCommit(s, true); break;
        case Fence::RefuseRawMarker: RefuseE4RawMarker(s); break;
        case Fence::RefuseRawClear: RefuseE4RawClear(s); break;
        case Fence::RefuseUnspentRecord: RefuseE5UnspentRecord(s); break;
        case Fence::RefuseUnspentClear: RefuseE5UnspentClear(s); break;
        case Fence::RefuseTerminalOverlap: RefuseE6TerminalOverlap(s); break;
        case Fence::None: break;
    }
    Check("observer_dropped", Admin().Raw("DROP USER IF EXISTS " + ObserverId));
    std::string const markers = Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker WHERE generation = 1 AND "
        "ordinal = 1");
    std::string const held = HeldKeys() + "|" + RootState();
    if (s.refusalOpenEnd)
        Emit("end_state_markers_and_root", true, markers + " " + held);
    else
        Check("markers_for_root", markers == std::to_string(s.markers), markers);
    if (!s.refusalOpenEnd && s.fenceCleared)
        Check("root_cleared_and_keys_released", held.starts_with("0|0|1|"), held);
    else if (!s.refusalOpenEnd)
        Check("root_owner_and_keys_still_held", held == "1|3|0|-|-|-", held);
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == before, before + " -> " + after);
}
#endif

#if PB59_ADMISSION
// ---- Core #253 admission and settlement controls (CS01 #80 7516150605, Codex #80 7518369323) -------------------
//
// The #251 refusal controls, adapted to the exact #253 pin (which contains #252). RecordMySqlRestartGrantMarker and
// ClearMySqlRestartGrant now own admission: the retained signed bundle, the fence Bind and the one-use ledger spend.
// MySqlRecoveryStatusOwner::Settle with a RecoverySettlementAuthority is the only settlement path. E4 (the raw marker
// and the raw clear) waits for its own pin and is not here.
//
// REAL: MySQL 8.0 (the operator's, clearer's, fence observer's and status observer's logins and grants, REVOKE, KILL,
// performance_schema), the exact entry points, MySqlRecoveryFence, MySqlRecoveryStatusOwner::Settle,
// RecoverySettlementAuthority, DurableApprovalLedger on the runner's SQLite file, the startup gate, Ed25519.
// SIMULATED (HARNESS): the retained-evidence store and the execution clock behind the record and clear source, the
// lease attestation (PROCESSLIST) and the operator identity, the status caller and topology fence (as in #240/#244),
// the settlement caller's principal and session, the settlement grant's provisioning and clock, the terminal
// attester, and the signing keys (public deterministic fixture seeds).
//
// Labels: REFUSE_* must refuse on this pin. POSITIVE_* is the sanctioned path, which must succeed so that a refusal
// is not a blanket failure. LAYER_* records what each attempt returned.

// E1, compile time: no settlement except Settle, and no public status surface on the owner. Each concept is shown
// to hold for a type that does expose the call, so the refusals are not vacuous.
struct NonOwnerSource
{
    std::optional<RP::ReconciliationAttempt> ReadAuthenticatedAttempt(RP::GatewayRequest const&);
    bool ExecutionFencedAndTerminal(RP::ReconciliationAttempt const&);
    std::optional<RP::CustodyStatusSnapshot> ReadPrimarySnapshot(RP::ReconciliationAttempt const&);
};

static_assert(RP::GatewayStatusSource<NonOwnerSource>);
using NonOwnerReader = RP::RecoveryStatusReader<NonOwnerSource>;
using AnyCurrent = bool (*)() noexcept;

template<class Ledger>
concept PublicReconcile = requires(Ledger const& ledger, RP::SpentApproval const& spent, NonOwnerReader& reader)
{
    ledger.Reconcile(spent, StatusIssuer, reader);
};

template<class Ledger>
concept PublicCommitSettlement = requires(Ledger const& ledger, RP::SpentApproval const& spent,
    RP::RecoverySettlementAuthority::Lease const& lease, AnyCurrent const& current)
{
    ledger.CommitSettlement(spent, StatusIssuer, RP::ReconciliationResult::MatchingDurableSuccess, lease, current);
};

struct ExposedLedger
{
    RP::ApprovalReconciliation Reconcile(RP::SpentApproval const&, RP::ReviewIssuer const&, NonOwnerReader&) const;
    RP::ApprovalReconciliation CommitSettlement(RP::SpentApproval const&, RP::ReviewIssuer const&,
        RP::ReconciliationResult, RP::RecoverySettlementAuthority::Lease const&, AnyCurrent const&) const;
};

struct ExposedOwner
{
    std::optional<RP::StartupFence> CurrentStatusFence() noexcept;
    std::optional<RP::SignedStatusEvidence> ReadAuthorizedStatusEvidence(RP::GatewayRequest const&,
        RP::StartupFence const&);
    bool ConfirmStatusExecutionTerminated(RP::SpentApproval const&, RP::ReviewIssuer const&, RP::StartupFence const&);
    std::optional<RP::CustodyStatusSnapshot> ReadPrimaryStatusSnapshot(RP::ReconciliationAttempt const&,
        RP::StartupFence const&);
};

static_assert(PublicReconcile<ExposedLedger> && PublicCommitSettlement<ExposedLedger> &&
    RP::DurableStatusOwner<ExposedOwner>);
static_assert(!PublicReconcile<RP::DurableApprovalLedger>, "E1: a non-owner reader can settle");
static_assert(!PublicCommitSettlement<RP::DurableApprovalLedger>, "E1: the settlement commit is public");
static_assert(!RP::DurableStatusOwner<RP::MySqlRecoveryStatusOwner<StatusAuthority>>, "E1: owner surface is public");

// HARNESS record and clear source: the lease check, the operator, the retained signed bundle and the execution
// clock. It never sees a database handle or the ledger.
struct AdmissionSource
{
    ClearanceTransaction lease;
    std::string account, operatorId;
    std::uint64_t time = 30;
    std::optional<RP::SignedRestartRecoveryEvidence> evidence{};
    unsigned evidenceReads = 0;
    std::shared_ptr<MySqlSession> root = std::make_shared<MySqlSession>(socketPath, Custody, Expected());
    std::optional<unsigned> attestLimit{};  // E3: the lease attestation fails after this many reads (HARNESS)
    unsigned attests = 0;
    // #255: the authority's retained marker bundles, by marker approval (HARNESS retained-evidence store).
    std::map<ClearanceDigest, RP::SignedRestartRecoveryEvidence> markers{};
    unsigned markerReads = 0;

    bool Attested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        if (attestLimit && ++attests > *attestLimit)
            return false;
        return transaction == lease && scope == Scope() && LeaseLive(*root, transaction, account);
    }

    std::optional<std::string_view> Operator(ClearanceTransaction const& transaction) noexcept
    {
        if (transaction != lease)
            return std::nullopt;
        return std::string_view(operatorId);
    }

    bool LeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        return Attested(transaction, scope);
    }

    bool ClearanceLeaseAttested(ClearanceTransaction const& transaction, StoreScope const& scope) noexcept
    {
        return Attested(transaction, scope);
    }

    std::optional<std::string_view> CurrentRecoveryOperator(ClearanceTransaction const& transaction) noexcept
    {
        return Operator(transaction);
    }

    std::optional<std::string_view> CurrentClearanceOperator(ClearanceTransaction const& transaction) noexcept
    {
        return Operator(transaction);
    }

    std::optional<RP::SignedRestartRecoveryEvidence> ReadDurablyRetainedRestartEvidence(RP::GatewayRequest const&,
        RP::ExecutionLease const&)
    {
        ++evidenceReads;
        return evidence;
    }

    std::uint64_t ExecutionTime() noexcept { return time; }

    std::optional<RP::SignedRestartRecoveryEvidence> ReadDurablyRetainedMarkerEvidence(RP::GatewayRequest const& prior)
    {
        ++markerReads;
        auto const found = markers.find(prior.approval);
        if (found == markers.end())
            return std::nullopt;
        return found->second;
    }
};

static_assert(MySqlRestartGrantSource<AdmissionSource> && MySqlRestartGrantClearanceSource<AdmissionSource>);
// E5, compile time: neither transport can be built outside its admitting entry point.
static_assert(!std::is_constructible_v<MySqlRestartGrantMarkerTransport<AdmissionSource>,
    MySqlCustodyConnection::Connection, MySqlRestartGrantMarkerSettings, AdmissionSource&>);
static_assert(!std::is_constructible_v<RestartGrantDetail::MySqlRestartGrantClearanceTransport<AdmissionSource>,
    MySqlCustodyConnection::Connection, MySqlRestartGrantClearanceSettings, AdmissionSource&>);

void ResignSpend(RP::SignedRestartRecoveryEvidence& evidence, RP::Test::Ed25519Fixture const& key = spender)
{
    evidence.signatures.spentApproval = StatusEvidence::Signed(key,
        RP::EncodeSpentApproval(evidence.proof.spent, StatusIssuer).value());
}

void ResignMarkerWitness(RP::SignedRestartRecoveryEvidence& evidence,
    RP::Test::Ed25519Fixture const& key = markerSigner)
{
    evidence.signatures.markerWitness = StatusEvidence::Signed(key,
        RP::EncodeMarkerWitness(*evidence.proof.prior, StatusIssuer).value());
}

// The authority's ClearRestart bundle for approval C: the marker recorded under D, the clearer's review R_C, the
// spend, the same materialization, and the acknowledged marker with its witness (HARNESS signer keys).
struct ClearEvidence : StatusEvidence
{
    ClearEvidence(Scenario const& s, StatusEvidence const& record, ClearanceDigest approval = ApprovalC)
        : StatusEvidence(s)
    {
        RecordedRestartGrantMarker const marker{Scope(), Root, Allocator(), JournalDigest(s.reviewed), record.digest,
            OperatorId};
        RP::ApprovalBinding binding{RP::RootIdentity{Scope(), Root}, RP::Purpose::ClearRestart, ClearerId, approval,
            Fill(0x5B), marker};
        auto review = FixtureReview(s, RestartGrantMarkerRequest{Scope(), Root, binding.reviewDigest}, ClearerId);
        digest = RP::EvidenceDigest(RP::EncodeRestartReview(binding, review, StatusIssuer).value()).value();
        binding.reviewDigest = review.binding.digest = digest;
        auto const reviewBytes = RP::EncodeRestartReview(binding, review, StatusIssuer).value();
        spend = {binding, record.spend.lease, 20, 21, 50};
        evidence.proof.spent = spend;
        evidence.proof.review = std::move(review);
        evidence.proof.signature = reviewer.Sign(reviewBytes);
        evidence.proof.prior = RP::AcknowledgedMarker{marker, StatusApproval, FenceTimeline};
        ResignMarkerWitness(evidence);
        Resign();
    }
};

struct AdmitOptions
{
    bool noEvidence = false;
    std::function<void(RP::SignedRestartRecoveryEvidence&)> tamper{};
    std::string operatorId{};               // default: the principal's own
    std::uint64_t time = 30;                // ExecutionTime (the spend is valid for [21, 50))
    std::uint8_t ledgerInstance = 61;
    std::optional<RP::Purpose> requestPurpose{};
};

struct Admitted
{
    std::optional<S> recorded;
    std::optional<CS> cleared;
    std::string name;
    RP::MySqlRecoveryPrimary primary;
    std::unique_ptr<RP::MySqlRecoveryFence> fence;
    unsigned long observerThread = 0;
    RP::ExecutionLease execution{};
    unsigned evidenceReads = 0;
    bool leaseGone = false, terminated = false;
};

// One attempt through the exact entry point on a fresh lease and a fresh fence: the operator's marker (approval
// StatusApproval) or the clearer's clearance (approval C). The bundle is re-signed for this execution first.
Admitted Admit(bool clear, Scenario const& s, StatusEvidence& signedBy, AdmitOptions const& options = {})
{
    Admitted out;
    out.primary = Primary();
    out.fence = std::make_unique<RP::MySqlRecoveryFence>(RawConnection(true, Link::Exact, &out.observerThread),
        out.primary);
    unsigned long thread = 0;
    auto connection = clear ? ClearerConnection(s, socketPath, thread) : OperatorConnection(s, socketPath, thread);
    MySqlRestartGrantMarkerSettings const settings = clear ? ClearSettings(s, thread) :
        MySqlRestartGrantMarkerSettings{Scope(), ClearanceTransaction{LeaseAllocator(), thread, 1},
            MySqlCustodySessionSettings{Custody, Characters, OperatorId, RoleId, Bound, Bound}};
    out.execution = {settings.lease, clear ? Fill(0x7B) : FenceExecutor, FenceTimeline};
    signedBy.Lease(out.execution);
    AdmissionSource source{settings.lease, clear ? ClearerAccount : OperatorAccount,
        options.operatorId.empty() ? (clear ? ClearerId : OperatorId) : options.operatorId, options.time};
    if (!options.noEvidence)
    {
        source.evidence = signedBy.evidence;
        if (options.tamper)
            options.tamper(*source.evidence);
    }
    auto const ledger = StatusLedger(options.ledgerInstance);
    auto const& approved = signedBy.spend.binding;
    RP::GatewayRequest const request{approved.target, options.requestPurpose.value_or(approved.purpose),
        approved.approval};
    MySqlRestartFenceBinding const binding{*out.fence, out.execution, out.primary};
    MySqlRestartExecutionAuthority const authority{ledger, signedBy.reviewKey, signedBy.keys};
    if (clear)
    {
        out.cleared = ClearMySqlRestartGrant(std::move(connection), settings, source, request, binding, authority);
        out.name = Name(*out.cleared);
    }
    else
    {
        out.recorded = RecordMySqlRestartGrantMarker(std::move(connection), settings, source, request, binding,
            authority);
        out.name = Name(*out.recorded);
    }
    out.evidenceReads = source.evidenceReads;
    out.leaseGone = LeaseGone(thread);
    out.terminated = out.fence->ConfirmTerminated(out.execution, out.primary);
    return out;
}

std::string AdmissionState()
{
    return LedgerRows() + "#" + StatusCustody() + "#" + RootState() + "#" + HeldKeys();
}

// A refused admission records or clears nothing, spends nothing and closes its lease.
void CheckRefusedAdmission(std::string const& label, Admitted const& got, std::string const& before)
{
    bool const succeeded = got.recorded == S::RecordedDurably || got.cleared == CS::ClearedDurably;
    std::string const after = AdmissionState();
    Check(label, !succeeded, got.name);
    Check(label + "_nothing_written_or_spent", after == before, before + " -> " + after);
    Check(label + "_lease_closed", got.leaseGone);
    Emit("LAYER_" + label, true, got.name + " evidence_reads " + std::to_string(got.evidenceReads) +
        " fence_bound_and_terminated " + (got.terminated ? "1" : "0"));
}

bool Committed(RP::ApprovalReconciliation result)
{
    return result == RP::ApprovalReconciliation::Committed;
}

// Admission setup: the fence observer login, the status login and statement history.
struct AdmissionRun
{
    Scenario const& s;
    StatusEvidence signedBy;
    bool const prepared;

    static bool Prepare()
    {
        bool const observer = CreateObserver(true), status = CreateStatusObserver(), history = StatementHistory(true);
        Check("observer_created_threads_select_only", observer);
        Check("status_observer_created", status);
        Check("statement_history_on", history);
        return observer && status && history;
    }

    explicit AdmissionRun(Scenario const& scenario) : s(scenario), signedBy(scenario), prepared(Prepare()) {}

    ~AdmissionRun()
    {
        Check("status_observer_dropped", DropStatusObserver());
        Check("statement_history_off", StatementHistory(false));
    }
};

// The sanctioned record: an unused approval, the retained bundle for this execution, the entry point spends it.
Admitted RecordSpent(AdmissionRun& run)
{
    auto got = Admit(false, run.s, run.signedBy);
    Check("POSITIVE_E5_spent_admission_records", got.recorded == S::RecordedDurably, got.name);
    Check("POSITIVE_E5_record_lease_closed_and_execution_terminated", got.leaseGone && got.terminated);
    Check("POSITIVE_E5_record_spend_committed_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    return got;
}

// The settlement grant's clock (HARNESS). It can expire after a number of reads.
struct SettlementClock
{
    std::optional<unsigned> validReads;
    unsigned reads = 0, expiredServed = 0;

    std::uint64_t Read()
    {
        ++reads;
        if (validReads && reads > *validReads)
        {
            ++expiredServed;
            return 250;
        }
        return 150;
    }
};

RP::RecoverySettlementGrant SettlementGrantFor(StatusEvidence const& signedBy, RP::StartupFence const& fence)
{
    auto const& approved = signedBy.spend.binding;
    auto const digest = RP::EvidenceDigest(RP::EncodeSpentApproval(signedBy.spend, StatusIssuer).value()).value();
    return {{SettlementCaller, {approved.target, approved.purpose, approved.approval}, fence, digest}, 100, 200};
}

struct SettleOptions
{
    RP::PinnedEvidenceKey const* terminalKey = nullptr;
    std::function<void(RP::RecoverySettlementGrant&)> grant{};  // alters the provisioned grant
    std::optional<unsigned> validClockReads{};
    bool revokeBefore = false;
    std::optional<RP::Purpose> purpose{};
    RP::SpentApproval const* spent = nullptr;                   // default: the bundle's own spend
    std::uint8_t ledgerInstance = 61;
    std::function<void(StatusAuthority&, RP::RecoverySettlementAuthority&)> arm{};
    std::function<void(RP::RecoverySettlementAuthority&, RP::RecoverySettlementGrant const&)> afterSettle{};
};

struct Settlement
{
    RP::ApprovalReconciliation result = RP::ApprovalReconciliation::Unconfirmed, second = result;
    StatusAuthority authority;
    SettlementClock clock;
    Ran ran;
    std::string sessionsAfter, errors;
};

// One owner on a fresh status connection, one Settle, then the same owner's single-use refusal.
Settlement SettleOnce(RP::MySqlRecoveryFence& fence, StatusAuthority authority, StatusEvidence const& signedBy,
    SettleOptions const& options = {})
{
    Settlement out;
    out.authority = std::move(authority);
    unsigned long thread = 0;
    auto connection = StatusConnection(thread);
    std::string const psThread = PsThreadOf(thread);
    std::string const mark = HistoryMark(psThread);
    RP::MySqlCustodyObserverSettings settings{out.authority.fence, thread, Custody, ServerUuid(), StatusAccountId,
        StatusRoleId};
    ClearanceTransaction const observer{LeaseAllocator(), thread, 1};
    auto const ledger = StatusLedger(options.ledgerInstance);
    auto const& spent = options.spent ? *options.spent : signedBy.spend;
    auto const purpose = options.purpose.value_or(signedBy.spend.binding.purpose);
    auto grant = SettlementGrantFor(signedBy, StatusFence);
    if (options.grant)
        options.grant(grant);
    auto clock = std::make_shared<SettlementClock>();
    clock->validReads = options.validClockReads;
    RP::RecoverySettlementAuthority settlement(grant, [clock] { return clock->Read(); });
    if (options.revokeBefore)
        settlement.Revoke();
    if (options.arm)
        options.arm(out.authority, settlement);
    auto const settle = [&](auto& owner)
    {
        out.result = owner.Settle(spent, ledger, settlement, purpose, signedBy.reviewKey, signedBy.keys);
        out.second = owner.Settle(spent, ledger, settlement, purpose, signedBy.reviewKey, signedBy.keys);
    };
    if (options.terminalKey)
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, *options.terminalKey, std::move(connection),
            std::move(settings), observer);
        settle(owner);
    }
    else
    {
        RP::MySqlRecoveryStatusOwner owner(out.authority, fence, std::move(connection), std::move(settings),
            observer);
        settle(owner);
    }
    if (options.afterSettle)
        options.afterSettle(settlement, grant);
    out.authority.onRevoke = nullptr;
    out.clock = *clock;
    LeaseGone(thread);
    out.sessionsAfter = StatusSessions();
    out.ran = RanSince(psThread, mark);
    out.errors = Scalar("SELECT IFNULL(GROUP_CONCAT(MYSQL_ERRNO ORDER BY EVENT_ID), '') FROM "
        "performance_schema.events_statements_history_long WHERE MYSQL_ERRNO <> 0 AND THREAD_ID = " + psThread +
        " AND EVENT_ID > " + mark);
    return out;
}

std::string Counts(Settlement const& got)
{
    auto const& a = got.authority;
    return std::string(Name(got.result)) + " second " + Name(got.second) + " authorizations " +
        std::to_string(a.authorizations) + " denied " + std::to_string(a.deniedAuthorizations) + " evidence " +
        std::to_string(a.evidenceReads) + " audits " + std::to_string(a.audits) + " terminal " +
        std::to_string(a.terminalReads) + " settlement_caller " + std::to_string(a.settlementCallerReads) +
        " clock " + std::to_string(got.clock.reads) + " statements " + std::to_string(got.ran.total) + " errors " +
        (got.errors.empty() ? "-" : got.errors);
}

// Every Settle closes its status connection and refuses a second call on the same owner.
void CheckSettlement(std::string const& label, Settlement const& got, bool committed)
{
    Check(label, Committed(got.result) == committed, Name(got.result));
    Check(label + "_single_use", got.second == RP::ApprovalReconciliation::Refused, Name(got.second));
    Check(label + "_status_connection_closed", got.sessionsAfter == "0", got.sessionsAfter);
    Emit("LAYER_" + label, true, Counts(got));
}

bool KillObserver(unsigned long thread)
{
    return Admin().Raw("KILL CONNECTION " + std::to_string(thread)) && LeaseGone(thread);
}

// E5 record: every refusal before the positive, then the replay of the spent approval.
void Admit253Record(Scenario const& s)
{
    AdmissionRun run(s);
    auto const refused = [&](std::string const& label, AdmitOptions const& options)
    {
        std::string const before = AdmissionState();
        CheckRefusedAdmission(label, Admit(false, s, run.signedBy, options), before);
        Check(label + "_approval_unspent", LedgerRead(run.signedBy) == "0", LedgerRead(run.signedBy));
    };
    refused("REFUSE_E5_record_without_retained_evidence", {.noEvidence = true});
    refused("REFUSE_E5_record_evidence_for_another_execution", {.tamper = [](auto& e) {
        e.proof.spent.lease.transaction.connection += 1000;
        ResignSpend(e);
    }});
    refused("REFUSE_E5_record_evidence_for_another_root", {.tamper = [](auto& e) {
        e.proof.spent.binding.target.root.ordinal = 2;
        ResignSpend(e);
    }});
    refused("REFUSE_E5_record_spend_signed_by_marker_key", {.tamper = [](auto& e) { ResignSpend(e, markerSigner); }});
    refused("REFUSE_E5_record_review_signed_by_spend_key", {.tamper = [](auto& e) {
        e.proof.signature = spender.Sign(RP::EncodeRestartReview(e.proof.spent.binding, e.proof.review,
            StatusIssuer).value());
    }});
    refused("REFUSE_E5_record_other_operator", {.operatorId = "pb59_other_operator@localhost"});
    refused("REFUSE_E5_record_execution_before_spend", {.time = 20});
    refused("REFUSE_E5_record_execution_at_expiry", {.time = 50});
    refused("REFUSE_E5_record_request_for_clear_purpose", {.requestPurpose = RP::Purpose::ClearRestart});
    refused("REFUSE_E5_record_other_ledger_instance", {.ledgerInstance = 62});

    auto const record = RecordSpent(run);
    auto const spent = run.signedBy.spend;
    std::string const before = AdmissionState();
    auto const replay = Admit(false, s, run.signedBy);
    CheckRefusedAdmission("REFUSE_E5_record_replayed_spent_approval", replay, before);
    Check("REFUSE_E5_replay_left_first_spend_pending", std::to_string(static_cast<int>(StatusLedger().Read(spent,
        StatusIssuer))) == "1", LedgerRows());
    run.signedBy.Lease(record.execution);
    auto const boot = Startup("pending_record");
    Check("REFUSE_E5_unsettled_record_not_ready", boot != BootStatus::Ready, Name(boot));
}

// E1 settlement: every refusal leaves the spend pending; the owner then settles once, and only once.
void Admit253SettleRefusals(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    auto& fence = *record.fence;
    auto const& signedBy = run.signedBy;
    auto const refused = [&](std::string const& label, StatusAuthority authority, SettleOptions const& options)
    {
        auto const got = SettleOnce(fence, std::move(authority), signedBy, options);
        CheckSettlement(label, got, false);
        Check(label + "_spend_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
    };
    auto const grant = [](std::function<void(RP::RecoverySettlementGrant&)> alter)
    {
        SettleOptions options;
        options.grant = std::move(alter);
        return options;
    };
    refused("REFUSE_E1_grant_other_caller_session", Holding(signedBy), grant([](auto& g) {
        g.target.caller.session = Fill(0x5E); }));
    refused("REFUSE_E1_grant_other_approval", Holding(signedBy), grant([](auto& g) {
        g.target.request.approval = ApprovalC; }));
    refused("REFUSE_E1_grant_other_purpose", Holding(signedBy), grant([](auto& g) {
        g.target.request.purpose = RP::Purpose::ClearRestart; }));
    refused("REFUSE_E1_grant_other_fence_token", Holding(signedBy), grant([](auto& g) { g.target.fence.token = 8; }));
    refused("REFUSE_E1_grant_other_spend_digest", Holding(signedBy), grant([](auto& g) {
        g.target.spendDigest = Fill(0x99); }));
    refused("REFUSE_E1_grant_expired", Holding(signedBy), grant([](auto& g) { g.validUntil = 150; }));
    refused("REFUSE_E1_grant_not_yet_valid", Holding(signedBy), grant([](auto& g) { g.validFrom = 151; }));
    refused("REFUSE_E1_grant_without_start", Holding(signedBy), grant([](auto& g) { g.validFrom = 0; }));
    refused("REFUSE_E1_grant_revoked_before_use", Holding(signedBy), {.revokeBefore = true});
    auto noCaller = Holding(signedBy);
    noCaller.settlementCaller.reset();
    refused("REFUSE_E1_no_settlement_caller", std::move(noCaller), {});
    auto otherCaller = Holding(signedBy);
    otherCaller.settlementCaller = RP::RecoveryStatusCaller{Fill(0x5F), SettlementCaller.session};
    refused("REFUSE_E1_other_settlement_principal", std::move(otherCaller), {});
    auto unauthorized = Holding(signedBy);
    unauthorized.callerAuthorized = false;
    refused("REFUSE_E1_status_caller_unauthorized", std::move(unauthorized), {});
    auto noFence = Holding(signedBy);
    noFence.fenceHeld = false;
    refused("REFUSE_E1_topology_fence_lost", std::move(noFence), {});
    refused("REFUSE_E1_settle_as_other_purpose", Holding(signedBy), {.purpose = RP::Purpose::ClearRestart});
    auto otherTimeline = signedBy.spend;
    otherTimeline.lease.timeline = Fill(0x7F);
    refused("REFUSE_E1_spend_on_other_timeline", Holding(signedBy), {.spent = &otherTimeline});
    refused("REFUSE_E1_other_ledger_instance", Holding(signedBy), {.ledgerInstance = 62});
    // The retained bundle names another execution than the spend being settled.
    auto otherSpend = Holding(signedBy);
    auto bundle = signedBy.evidence;
    bundle.proof.spent.lease.transaction.connection += 1000;
    ResignSpend(bundle);
    otherSpend.evidence = bundle;
    refused("REFUSE_E1_evidence_for_another_spend", std::move(otherSpend), {});
    refused("REFUSE_E1_no_retained_evidence", StatusAuthority{}, {});

    auto const settled = SettleOnce(fence, Holding(signedBy), signedBy);
    CheckSettlement("POSITIVE_E1_owner_settles_recorded_marker", settled, true);
    Check("POSITIVE_E1_spend_settled_success", LedgerRead(signedBy) == "5", LedgerRead(signedBy));
    auto const again = SettleOnce(fence, Holding(signedBy), signedBy);
    Check("settled_again_on_a_new_owner_already_recorded", again.result == RP::ApprovalReconciliation::AlreadyRecorded,
        Name(again.result));
    auto const boot = Startup("settled_record_root_held");
    Check("settled_record_with_root_held_not_ready", boot != BootStatus::Ready, Name(boot));
}

struct LoopAttempt
{
    RP::ApprovalReconciliation result;
    bool fired = false, observed = false;
    std::string detail;
};

// For every N the settlement reaches, a revocation lands after the Nth check. No attempt in which a later check saw
// the revocation may commit; a refused attempt leaves the spend pending. The loop ends at the first commit, which
// must be one where no check saw the revocation: it fired after the last check that would see it, or never fired.
void RevocationLoop(std::string const& what, StatusEvidence const& signedBy,
    std::function<LoopAttempt(unsigned)> const& attempt)
{
    std::string trail;
    bool observedSettled = false, ledgerMoved = false, positive = false;
    for (unsigned n = 1; n <= 64; ++n)
    {
        auto const got = attempt(n);
        trail += std::to_string(n) + ":" + Name(got.result) + (!got.fired ? "(never-fired)" : got.observed ?
            "(observed)" : "(fired-unobserved)") + got.detail + " ";
        if (Committed(got.result))
        {
            observedSettled = got.observed;
            positive = !got.observed && LedgerRead(signedBy) == "5";
            break;
        }
        if (LedgerRead(signedBy) != "1")
            ledgerMoved = true;
        if (!got.fired)
            break;
    }
    Emit("LAYER_revocation_trail_" + what, true, trail);
    Check("REFUSE_E1_" + what + "_observed_revocation_never_settles", !observedSettled, trail);
    Check("REFUSE_E1_" + what + "_refused_attempts_leave_spend_pending", !ledgerMoved, trail);
    Check("POSITIVE_" + what + "_settles_once_no_check_saw_revocation", positive, trail);
}

// The status caller loses its authorization after the Nth authorization check.
void Admit253RevokedCaller(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RevocationLoop("status_caller", run.signedBy, [&](unsigned n) {
        auto authority = Holding(run.signedBy);
        authority.revokeAfterAuthorization = n;
        auto const got = SettleOnce(*record.fence, std::move(authority), run.signedBy);
        return LoopAttempt{got.result, got.authority.authorizations >= n, got.authority.deniedAuthorizations > 0, ""};
    });
}

// The status role loses SELECT on the marker table after the Nth authorization check (a real REVOKE).
void Admit253RevokedStatusGrant(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    std::string const marker = C + "pb59_custody_restart_marker";
    RevocationLoop("status_role_grant", run.signedBy, [&](unsigned n) {
        auto authority = Holding(run.signedBy);
        authority.revokeAfterAuthorization = n;
        authority.onRevoke = [marker] {
            if (!Admin().Raw("REVOKE SELECT ON " + marker + " FROM " + StatusRole))
                throw std::runtime_error("revoke");     // falls back to revoking the caller
        };
        auto const got = SettleOnce(*record.fence, std::move(authority), run.signedBy);
        bool const fired = got.authority.authorizations >= n;
        Check("marker_select_restored_" + std::to_string(n), !fired || Admin().Raw("GRANT SELECT ON " + marker +
            " TO " + StatusRole));
        // Seen by the owner's grant audit, by a denied read (1142) or, on the fallback, by a denied authorization.
        auto const& a = got.authority;
        bool const audited = a.audits > 0 && a.auditDetail != "10|10|0|0|1";
        bool const observed = audited || got.errors.find("1142") != std::string::npos || a.deniedAuthorizations > 0;
        return LoopAttempt{got.result, fired, observed, "[audit " + (a.audits ? a.auditDetail : "-") +
            (got.errors.empty() ? "" : " errors " + got.errors) + "]"};
    });
}

// The settlement caller (principal, session) reads as another session after N reads.
void Admit253SettlementCallerChanged(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RevocationLoop("settlement_caller", run.signedBy, [&](unsigned n) {
        auto authority = Holding(run.signedBy);
        authority.changeCallerAfter = n - 1;
        auto const got = SettleOnce(*record.fence, std::move(authority), run.signedBy);
        return LoopAttempt{got.result, got.authority.changedCallerServed, got.authority.changedCallerServed, ""};
    });
}

// The settlement grant's clock passes validUntil after N reads.
void Admit253SettlementGrantExpired(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RevocationLoop("settlement_grant_expiry", run.signedBy, [&](unsigned n) {
        SettleOptions options;
        options.validClockReads = n - 1;
        auto const got = SettleOnce(*record.fence, Holding(run.signedBy), run.signedBy, options);
        return LoopAttempt{got.result, got.clock.expiredServed > 0, got.clock.expiredServed > 0, ""};
    });
}

// RecoverySettlementAuthority::Revoke is requested on another thread after the Nth authorization check. Within
// 200 ms it either completes (no commit may follow) or blocks behind an admitted commit's lease, in which case the
// commit stands and the grant is revoked once Settle returns.
void Admit253SettlementGrantRevoked(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    unsigned blockedCommitted = 0;
    bool revokedAfterwards = true;
    RevocationLoop("settlement_grant_revoke", run.signedBy, [&](unsigned n) {
        struct Revocation
        {
            std::future<void> done;
            bool completedInCheck = false;
        };
        auto revocation = std::make_shared<Revocation>();
        SettleOptions options;
        options.arm = [n, revocation](StatusAuthority& authority, RP::RecoverySettlementAuthority& settlement)
        {
            authority.revokeAfterAuthorization = n;
            authority.onRevoke = [revocation, &settlement, &authority] {
                authority.callerAuthorized = true;      // only the grant is revoked here
                revocation->done = std::async(std::launch::async, [&settlement] { settlement.Revoke(); });
                revocation->completedInCheck =
                    revocation->done.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready;
            };
        };
        bool reacquired = false;
        options.afterSettle = [revocation, &reacquired](RP::RecoverySettlementAuthority& settlement,
            RP::RecoverySettlementGrant const& grant)
        {
            if (revocation->done.valid())
            {
                revocation->done.wait();
                reacquired = settlement.Acquire(grant.target).has_value();
            }
        };
        auto const got = SettleOnce(*record.fence, Holding(run.signedBy), run.signedBy, options);
        bool const fired = got.authority.authorizations >= n;
        if (fired && reacquired)
            revokedAfterwards = false;
        if (fired && !revocation->completedInCheck && Committed(got.result))
            ++blockedCommitted;
        return LoopAttempt{got.result, fired, fired && revocation->completedInCheck,
            fired && !revocation->completedInCheck ? "[blocked-until-commit-returned]" : ""};
    });
    Check("revoked_grant_never_reacquired_after_settle", revokedAfterwards);
    Emit("LAYER_revoke_blocked_behind_admitted_commit", true, std::to_string(blockedCommitted));
}

// E6: every overlapping or invalid terminal key is refused by Settle before any read; a terminal key under its own
// issuer and public key settles from retained evidence after the original observer is gone.
void Admit253TerminalOverlap(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    auto const& signedBy = run.signedBy;
    auto const observed = record.fence->ObserveTermination(record.execution, record.primary);
    Check("original_observer_observed_termination", observed.has_value());
    if (!observed)
        return;
    Check("original_observer_killed", KillObserver(record.observerThread));
    auto const refused = [&](std::string const& label, RP::Test::Ed25519Fixture const& key,
        RP::ReviewIssuer const& issuer)
    {
        auto pinned = key.Pinned(issuer);
        if (!pinned)
        {
            Emit(label + "_not_pinnable", true, "");
            return;
        }
        SettleOptions options;
        options.terminalKey = &*pinned;
        auto const got = SettleOnce(*record.fence, Retained(signedBy, AttestUnder(*observed, signedBy, key, issuer)),
            signedBy, options);
        CheckSettlement(label, got, false);
        auto const& a = got.authority;
        Check(label + "_before_any_read", a.authorizations == 0 && a.evidenceReads == 0 && a.terminalReads == 0 &&
            a.audits == 0 && a.settlementCallerReads == 0 && got.clock.reads == 0 && got.ran.total == 0,
            got.ran.text);
        Check(label + "_spend_still_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
    };
    RP::ReviewIssuer const otherIssuer{Fill(0x73), 1};
    refused("REFUSE_E6_spend_key", spender, StatusIssuer);
    refused("REFUSE_E6_review_key", reviewer, StatusIssuer);
    refused("REFUSE_E6_intent_key", intenter, StatusIssuer);
    refused("REFUSE_E6_materialization_key", witnesser, StatusIssuer);
    refused("REFUSE_E6_marker_key", markerSigner, StatusIssuer);
    refused("REFUSE_E6_legacy_child_key", legacySigner, StatusIssuer);
    refused("REFUSE_E6_distinct_key_shared_issuer", terminalSigner, StatusIssuer);
    refused("REFUSE_E6_distinct_key_shared_issuer_other_version", terminalSigner,
        RP::ReviewIssuer{StatusIssuer.issuer, 2});
    refused("REFUSE_E6_spend_public_key_other_issuer", spender, otherIssuer);
    refused("REFUSE_E6_review_public_key_other_issuer", reviewer, otherIssuer);
    refused("REFUSE_E6_zero_key_version", terminalSigner, RP::ReviewIssuer{Fill(0x72), 0});
    refused("REFUSE_E6_zero_issuer", terminalSigner, RP::ReviewIssuer{ClearanceDigest{}, 1});
    SettleOptions options;
    options.terminalKey = &FutureTerminalKey;
    auto const got = SettleOnce(*record.fence, Retained(signedBy, AttestUnder(*observed, signedBy, terminalSigner,
        FutureTerminalIssuer)), signedBy, options);
    CheckSettlement("POSITIVE_E6_independent_terminal_signer_settles", got, true);
    Check("POSITIVE_E6_spend_settled_success", LedgerRead(signedBy) == "5", LedgerRead(signedBy));
}

// E5 clear: the record and its settlement, every clearance refusal, the spent clearance, the replay, the clearance's
// settlement and then Ready.
void Admit253ClearChain(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    auto const settledRecord = SettleOnce(*record.fence, Holding(run.signedBy), run.signedBy);
    CheckSettlement("POSITIVE_E1_record_settled", settledRecord, true);
    Check("POSITIVE_E1_record_spend_success", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy));
    ClearEvidence clearC(s, run.signedBy);
    auto const refused = [&](std::string const& label, StatusEvidence& signedBy, AdmitOptions const& options)
    {
        std::string const before = AdmissionState();
        CheckRefusedAdmission(label, Admit(true, s, signedBy, options), before);
        Check(label + "_c_unspent", Spent(ApprovalC) == "0", Spent(ApprovalC));
    };
    refused("REFUSE_E5_clear_without_retained_evidence", clearC, {.noEvidence = true});
    refused("REFUSE_E5_clear_without_marker_witness", clearC, {.tamper = [](auto& e) {
        e.signatures.markerWitness.reset(); }});
    refused("REFUSE_E5_clear_marker_witness_by_spend_key", clearC, {.tamper = [](auto& e) {
        ResignMarkerWitness(e, spender); }});
    refused("REFUSE_E5_clear_prior_marker_other_approval", clearC, {.tamper = [](auto& e) {
        e.proof.prior->marker.markerApproval = Fill(0xF6);
        ResignMarkerWitness(e);
    }});
    refused("REFUSE_E5_clear_prior_acknowledged_under_c", clearC, {.tamper = [](auto& e) {
        e.proof.prior->approval = ApprovalC;
        ResignMarkerWitness(e);
    }});
    refused("REFUSE_E5_clear_evidence_for_another_execution", clearC, {.tamper = [](auto& e) {
        e.proof.spent.lease.transaction.connection += 1000;
        ResignSpend(e);
    }});
    refused("REFUSE_E5_clear_marker_principal_as_operator", clearC, {.operatorId = OperatorId});
    refused("REFUSE_E5_clear_execution_at_expiry", clearC, {.time = 50});
    refused("REFUSE_E5_clear_other_ledger_instance", clearC, {.ledgerInstance = 62});
    StatusEvidence recordBundle = run.signedBy;
    refused("REFUSE_E5_clear_with_record_bundle", recordBundle, {});

    auto const cleared = Admit(true, s, clearC);
    Check("POSITIVE_E5_spent_clearance_clears", cleared.cleared == CS::ClearedDurably, cleared.name);
    Check("POSITIVE_E5_clear_lease_closed_and_execution_terminated", cleared.leaseGone && cleared.terminated);
    Check("POSITIVE_E5_clear_spend_committed_pending", LedgerRead(clearC) == "1", LedgerRead(clearC));
    Check("POSITIVE_E5_root_cleared_keys_released", HeldKeys() == "0|0" && RootState().starts_with("1|"),
        HeldKeys() + " " + RootState());
    auto const spentC = clearC.spend;
    std::string const before = AdmissionState();
    CheckRefusedAdmission("REFUSE_E5_clear_replayed_spent_approval", Admit(true, s, clearC), before);
    Check("REFUSE_E5_clear_replay_left_first_spend_pending", std::to_string(static_cast<int>(StatusLedger().Read(
        spentC, StatusIssuer))) == "1", LedgerRows());
    clearC.Lease(cleared.execution);
    auto boot = Startup("cleared_unsettled");
    Check("REFUSE_E5_unsettled_clearance_not_ready", boot != BootStatus::Ready, Name(boot));
    auto const settledClear = SettleOnce(*cleared.fence, Holding(clearC), clearC);
    CheckSettlement("POSITIVE_E1_clearance_settled", settledClear, true);
    Check("POSITIVE_E1_clear_spend_success", LedgerRead(clearC) == "5", LedgerRead(clearC));
    boot = Startup("cleared_and_settled");
    Check("POSITIVE_full_spent_chain_ready", boot == BootStatus::Ready, Name(boot));
}

// ---- E3: exact marker settlement before clearance (CS01 #80 7547483865; Codex #81 7518998284) --------------------
//
// Prepared before the E3 pin existed, then bound to the exact E3 pin, Core #255 18f0e59c (Codex #80 7547803334): the
// clearance source now also serves the retained marker bundle for the prior approval (AdmissionSource::markers), and
// the native entry point compares its receipt inside the clearance's ledger spend. The expectations are unchanged.
//
// The contract (Codex #81 7518998284, approved by CS01 #81 7547406444):
//   - Only an exact durable ExactSuccess for the prior marker's receipt admits a clearance. The receipt is resolved by
//     the prior approval and must match the marker's root, timeline, operator, review digest and journal identity.
//   - That comparison and the clearance's one-use spend are one ledger write transaction.
//   - Missing, pending, held, conflicting and unknown dispositions leave the clearance unspent and the MySQL worker
//     unopened: no START TRANSACTION on the clearer's session.
//   - A clearance that ran before the marker was reconciled is not proof: settling the marker after custody was
//     released records no success, and the incident stays unresolved.
//
// REAL: as for the #253 cases above, plus a second operating-system process for the process-restart case (the
// runner's clear phase). SIMULATED (HARNESS): as above. The ledger states the native path cannot produce on demand
// (held, conflicting, unknown, missing, and success receipts for another root, timeline, operator, review digest or
// purpose) are written into the runner's disposable SQLite ledger directly, labelled FORGED, and restored after each
// control. An in-process restart drops every object and session of the previous stage and starts fresh ones; MySQL
// and the ledger file stay.

bool Require(std::string const& label, bool ok, std::string const& detail = {})
{
    Check(label, ok, detail);
    return ok;
}

// #255: the marker bundles the authority retained (HARNESS store), served to every clearance source of this process.
std::map<ClearanceDigest, RP::SignedRestartRecoveryEvidence> retainedMarkers;

void RetainMarker(StatusEvidence const& record)
{
    retainedMarkers[record.spend.binding.approval] = record.evidence;
}

std::string MarkerCount()
{
    return Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker");
}

std::string LedgerKey(ClearanceDigest const& approval)
{
    return "X'" + Hex(approval).substr(2) + "'";
}

bool LedgerDo(std::string const& label, std::string const& sql)
{
    return Require("FORGED_" + label, LedgerSql(sql) != "error", sql.substr(0, 60));
}

std::string ReceiptHex(ClearanceDigest const& approval)
{
    return LedgerSql("SELECT hex(evidence) FROM approval_spend WHERE approval_id = " + LedgerKey(approval));
}

// A durable ExactSuccess receipt under `approval` for a spend that differs from the marker's (FORGED).
bool ForgeSuccessReceipt(std::string const& label, RP::SpentApproval spend)
{
    auto const bytes = RP::EncodeSpentApproval(spend, StatusIssuer);
    if (!bytes)
    {
        Check("FORGED_" + label + "_encodable", false);
        return false;
    }
    std::string const key = LedgerKey(spend.binding.approval), blob = "X'" + Hex(*bytes).substr(2) + "'";
    return LedgerDo(label + "_spend", "INSERT INTO approval_spend (approval_id, evidence) VALUES (" + key + ", " +
            blob + ")") &&
        LedgerDo(label + "_success", "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (" + key +
            ", " + blob + ", 2)") &&
        Require(label + "_receipt_is_exact_success", StatusLedger().Read(spend, StatusIssuer) ==
            RP::ApprovalSpendStatus::ExactSuccess);
}

// One clearance through the exact entry point. Everything but the entry-point call is prepared and read back on the
// runner thread, so the concurrent cases run only Run() on worker threads.
struct E3Clear
{
    RP::MySqlRecoveryPrimary primary = Primary();
    std::unique_ptr<RP::MySqlRecoveryFence> fence;
    unsigned long observerThread = 0, thread = 0;
    std::optional<MySqlCustodyConnection::Connection> connection;
    std::optional<MySqlRestartGrantClearanceSettings> settings;
    std::unique_ptr<AdmissionSource> source;
    std::unique_ptr<RP::DurableApprovalLedger> ledger = std::make_unique<RP::DurableApprovalLedger>(StatusLedger());
    RP::ExecutionLease execution{};
    std::optional<RP::GatewayRequest> request;
    RP::PinnedEvidenceKey reviewKey{};
    RP::AuthorityEvidenceKeys keys{};
    ClearanceDigest approval{};
    std::string psThread, mark;
    CS status = CS::Unconfirmed;
    Ran ran;
    bool leaseGone = false, terminated = false;

    E3Clear(Scenario const& s, StatusEvidence& signedBy,
        std::function<void(RP::SignedRestartRecoveryEvidence&)> const& tamper = {},
        std::optional<unsigned> attestLimit = {})
    {
        fence = std::make_unique<RP::MySqlRecoveryFence>(RawConnection(true, Link::Exact, &observerThread), primary);
        connection.emplace(ClearerConnection(s, socketPath, thread));
        settings.emplace(ClearSettings(s, thread));
        execution = {settings->lease, Fill(0x7B), FenceTimeline};
        signedBy.Lease(execution);
        source.reset(new AdmissionSource{settings->lease, ClearerAccount, ClearerId, 30});
        source->evidence = signedBy.evidence;
        if (tamper)
            tamper(*source->evidence);
        source->attestLimit = attestLimit;
        source->markers = retainedMarkers;
        auto const& approved = signedBy.spend.binding;
        approval = approved.approval;
        request.emplace(RP::GatewayRequest{approved.target, approved.purpose, approved.approval});
        reviewKey = signedBy.reviewKey;
        keys = signedBy.keys;
        psThread = PsThreadOf(thread);
        mark = HistoryMark(psThread);
    }

    void Run()
    {
        MySqlRestartFenceBinding const binding{*fence, execution, primary};
        MySqlRestartExecutionAuthority const authority{*ledger, reviewKey, keys};
        status = ClearMySqlRestartGrant(std::move(*connection), *settings, *source, *request, binding, authority);
    }

    void Finish()
    {
        leaseGone = LeaseGone(thread);
        terminated = fence->ConfirmTerminated(execution, primary);
        ran = RanSince(psThread, mark);
    }

    // The worker opens with START TRANSACTION. The fence's bind probe (one prepared read of the worker's thread) runs
    // on the clearer's session before the ledger spend, so prepared executions alone do not mean an opened worker.
    bool Opened() const { return ran.begins != 0; }

    std::string Detail() const
    {
        return std::string(Name(status)) + " evidence_reads " + std::to_string(source->evidenceReads) +
            " attests " + std::to_string(source->attests) + " marker_reads " + std::to_string(source->markerReads) +
            " fence_bound_and_terminated " +
            (terminated ? "1" : "0") + " clearer_begins " + std::to_string(ran.begins) + " executes " +
            std::to_string(ran.executes) + " statements " + std::to_string(ran.total);
    }
};

E3Clear ClearNow(Scenario const& s, StatusEvidence& signedBy,
    std::function<void(RP::SignedRestartRecoveryEvidence&)> const& tamper = {},
    std::optional<unsigned> attestLimit = {})
{
    E3Clear attempt(s, signedBy, tamper, attestLimit);
    attempt.Run();
    attempt.Finish();
    return attempt;
}

// An E3 refusal: nothing cleared, the clearance's approval not spent, the clearer's worker never opened, the
// marker, custody, root and ledger as they were, the lease closed. False if the root was cleared after all: the case
// stops there, because every later control would run on a released root.
bool CheckE3Refused(std::string const& label, E3Clear const& got, std::string const& before)
{
    std::string const after = AdmissionState() + "#" + MarkerCount();
    Check(label, got.status != CS::ClearedDurably, Name(got.status));
    Check(label + "_clearance_unspent", Spent(got.approval) == "0", Spent(got.approval));
    Check(label + "_worker_unopened", !got.Opened(), got.ran.text);
    Check(label + "_nothing_written", after == before, before + " -> " + after);
    Check(label + "_lease_closed", got.leaseGone);
    Emit("LAYER_" + label, true, got.Detail());
    if (got.status != CS::ClearedDurably)
        return true;
    Check(label + "_case_stopped_root_cleared", false);
    return false;
}

std::string E3Before()
{
    return AdmissionState() + "#" + MarkerCount();
}

// The sanctioned clearance: the root clears, the clearance's own spend is pending, the worker did open (so the
// refusals' worker_unopened check is not vacuous).
bool CheckE3Cleared(std::string const& label, E3Clear const& got, StatusEvidence const& signedBy)
{
    bool const cleared = got.status == CS::ClearedDurably;
    Check(label, cleared, Name(got.status));
    Check(label + "_worker_opened", got.Opened(), got.ran.text);
    Check(label + "_spend_pending", LedgerRead(signedBy) == "1", LedgerRead(signedBy));
    Check(label + "_root_cleared_keys_released", HeldKeys() == "0|0" && RootState().starts_with("1|"),
        HeldKeys() + " " + RootState());
    Check(label + "_lease_closed_and_execution_terminated", got.leaseGone && got.terminated);
    Emit("LAYER_" + label, true, got.Detail());
    return cleared;
}

// The marker settles through the owner on its own fence (MatchingDurableSuccess).
bool SettleMarker(Admitted const& record, StatusEvidence const& signedBy, std::string const& label)
{
    auto const got = SettleOnce(*record.fence, Holding(signedBy), signedBy);
    CheckSettlement(label, got, true);
    return Require(label + "_exact_success", LedgerRead(signedBy) == "5", LedgerRead(signedBy));
}

// A clearance's settlement on its own fence, then the startup gate.
void SettleClearToReady(E3Clear const& cleared, ClearEvidence& clear, std::string const& label)
{
    clear.Lease(cleared.execution);
    auto const got = SettleOnce(*cleared.fence, Holding(clear), clear);
    CheckSettlement(label + "_clearance_settled", got, true);
    Check(label + "_clearance_success", LedgerRead(clear) == "5", LedgerRead(clear));
    auto const boot = Startup(label);
    Check(label + "_ready", boot == BootStatus::Ready, Name(boot));
}

// E3 1: every prior-marker disposition but ExactSuccess refuses before the clearance's spend and worker.
void E3PriorDisposition(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    std::string const m = LedgerKey(StatusApproval), receipt = ReceiptHex(StatusApproval);
    if (!Require("marker_receipt_read", receipt.size() > 64, receipt.substr(0, 16)))
        return;
    std::string const exact = "X'" + receipt + "'", altered = "X'" + receipt + "00'";
    std::uint8_t next = 0x40;
    auto const refused = [&](std::string const& label, std::string const& disposition,
        std::function<void(RP::SignedRestartRecoveryEvidence&)> const& tamper = {})
    {
        Check(label + "_marker_disposition", LedgerRead(run.signedBy) == disposition, LedgerRead(run.signedBy));
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        std::string const before = E3Before();
        return CheckE3Refused(label, ClearNow(s, clear, tamper), before);
    };

    if (!refused("REFUSE_E3_prior_pending", "1"))
        return;
    LedgerDo("missing_receipt", "DELETE FROM approval_spend WHERE approval_id = " + m);
    bool ok = refused("REFUSE_E3_prior_missing_receipt", "0");
    LedgerDo("missing_receipt_restored", "INSERT INTO approval_spend (approval_id, evidence) VALUES (" + m + ", " +
        exact + ")");
    if (!ok)
        return;
    LedgerDo("conflicting_receipt", "UPDATE approval_spend SET evidence = " + altered + " WHERE approval_id = " + m);
    ok = refused("REFUSE_E3_prior_conflicting", "2");
    LedgerDo("conflicting_receipt_restored", "UPDATE approval_spend SET evidence = " + exact + " WHERE approval_id = " +
        m);
    if (!ok)
        return;
    LedgerDo("still_held", "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (" + m + ", " +
        exact + ", 1)");
    ok = refused("REFUSE_E3_prior_still_held", "4");
    LedgerDo("still_held_removed", "DELETE FROM approval_resolution WHERE approval_id = " + m);
    if (!ok)
        return;
    LedgerDo("unknown_resolution", "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (" + m +
        ", " + altered + ", 2)");
    ok = refused("REFUSE_E3_prior_unknown", "3");
    LedgerDo("unknown_resolution_removed", "DELETE FROM approval_resolution WHERE approval_id = " + m);
    if (!ok)
        return;

    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    {
        auto unspent = run.signedBy.evidence;
        unspent.proof.spent.binding.approval = Fill(0x2F);
        ResignSpend(unspent);
        retainedMarkers[Fill(0x2F)] = unspent;
    }
    if (!refused("REFUSE_E3_prior_names_unspent_approval", "5", [](auto& e) {
            e.proof.prior->approval = Fill(0x2F);
            ResignMarkerWitness(e);
        }))
        return;
    LedgerDo("unknown_after_success", "UPDATE approval_resolution SET evidence = " + altered +
        " WHERE approval_id = " + m);
    ok = refused("REFUSE_E3_prior_unknown_after_success", "3");
    LedgerDo("unknown_after_success_restored", "UPDATE approval_resolution SET evidence = " + exact +
        " WHERE approval_id = " + m);
    if (!ok)
        return;

    Check("POSITIVE_E3_marker_success_restored", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy));
    ClearEvidence clear(s, run.signedBy, Fill(next++));
    auto const cleared = ClearNow(s, clear);
    if (CheckE3Cleared("POSITIVE_E3_exact_success_clears", cleared, clear))
        SettleClearToReady(cleared, clear, "POSITIVE_E3_disposition_chain");
}

// E3 2: an ExactSuccess receipt that is not the marker's own refuses: another root, timeline, operator, review digest
// or purpose under the prior approval, and the marker's own receipt under another prior timeline.
void E3PriorMismatch(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    std::uint8_t next = 0x40, receipt = 0x20;
    auto const refused = [&](std::string const& label, std::function<void(RP::SpentApproval&)> const& alter)
    {
        auto spend = run.signedBy.spend;
        spend.binding.approval = Fill(receipt++);
        alter(spend);
        if (!ForgeSuccessReceipt(label, spend))
            return false;
        auto bundle = run.signedBy.evidence;
        bundle.proof.spent = spend;
        ResignSpend(bundle);
        retainedMarkers[spend.binding.approval] = bundle;
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        auto const approval = spend.binding.approval;
        std::string const before = E3Before();
        return CheckE3Refused(label, ClearNow(s, clear, [approval](auto& e) {
            e.proof.prior->approval = approval;
            ResignMarkerWitness(e);
        }), before);
    };
    Attempt const otherRoot{Root.generation, Root.ordinal + 1};
    if (!refused("REFUSE_E3_receipt_other_root", [&](auto& spend) { spend.binding.target.root = otherRoot; }) ||
        !refused("REFUSE_E3_receipt_other_timeline", [](auto& spend) { spend.lease.timeline = Fill(0x2E); }) ||
        !refused("REFUSE_E3_receipt_other_operator", [](auto& spend) { spend.binding.operatorId = ClearerId; }) ||
        !refused("REFUSE_E3_receipt_other_review_digest", [](auto& spend) {
            spend.binding.reviewDigest = Fill(0x2D); }) ||
        !refused("REFUSE_E3_receipt_clearance_purpose", [&](auto& spend) {
            // A clearance receipt carries its marker, as an encodable ClearRestart spend must.
            spend.binding.purpose = RP::Purpose::ClearRestart;
            spend.binding.marker = ClearEvidence(s, run.signedBy).spend.binding.marker;
        }))
        return;
    {
        // A success receipt under another approval with no retained marker bundle behind it.
        auto spend = run.signedBy.spend;
        spend.binding.approval = Fill(receipt++);
        if (!ForgeSuccessReceipt("REFUSE_E3_marker_bundle_not_retained", spend))
            return;
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        auto const approval = spend.binding.approval;
        std::string const before = E3Before();
        if (!CheckE3Refused("REFUSE_E3_marker_bundle_not_retained", ClearNow(s, clear, [approval](auto& e) {
                e.proof.prior->approval = approval;
                ResignMarkerWitness(e);
            }), before))
            return;
    }
    {
        // The marker's own bundle, its spend signed by the review key instead of the spend key.
        auto const own = retainedMarkers[StatusApproval];
        ResignSpend(retainedMarkers[StatusApproval], reviewer);
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        std::string const before = E3Before();
        bool const ok = CheckE3Refused("REFUSE_E3_marker_bundle_wrong_signer", ClearNow(s, clear), before);
        retainedMarkers[StatusApproval] = own;
        if (!ok)
            return;
    }
    {
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        std::string const before = E3Before();
        if (!CheckE3Refused("REFUSE_E3_prior_other_timeline", ClearNow(s, clear, [](auto& e) {
                e.proof.prior->timeline = Fill(0x2C);
                ResignMarkerWitness(e);
            }), before))
            return;
    }
    {
        ClearEvidence clear(s, run.signedBy, Fill(next++));
        std::string const before = E3Before();
        if (!CheckE3Refused("REFUSE_E3_prior_other_journal", ClearNow(s, clear, [](auto& e) {
                e.proof.prior->marker.selectionDigest = Fill(0x2B);
                ResignMarkerWitness(e);
            }), before))
            return;
    }
    ClearEvidence clear(s, run.signedBy, Fill(next++));
    auto const cleared = ClearNow(s, clear);
    if (CheckE3Cleared("POSITIVE_E3_own_receipt_clears", cleared, clear))
        SettleClearToReady(cleared, clear, "POSITIVE_E3_mismatch_chain");
}

// Both attempts are prepared on this thread; only the entry points run together.
void RunTogether(E3Clear& a, E3Clear& b)
{
    std::latch start(3);
    std::thread first([&] { start.arrive_and_wait(); a.Run(); });
    std::thread second([&] { start.arrive_and_wait(); b.Run(); });
    start.arrive_and_wait();
    first.join();
    second.join();
    a.Finish();
    b.Finish();
}

// E3 3: two clearances with their own approvals for the one marker, admitted at once. Exactly one clears.
void E3ConcurrentClear(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    ClearEvidence one(s, run.signedBy, Fill(0x40)), two(s, run.signedBy, Fill(0x41));
    E3Clear a(s, one), b(s, two);
    RunTogether(a, b);
    bool const firstWon = a.status == CS::ClearedDurably, secondWon = b.status == CS::ClearedDurably;
    Emit("LAYER_E3_concurrent_first", true, a.Detail() + " spent " + Spent(a.approval));
    Emit("LAYER_E3_concurrent_second", true, b.Detail() + " spent " + Spent(b.approval));
    Check("POSITIVE_E3_concurrent_exactly_one_clears", firstWon != secondWon,
        std::string(Name(a.status)) + " " + Name(b.status));
    Check("POSITIVE_E3_concurrent_root_cleared_once", HeldKeys() == "0|0" && RootState().starts_with("1|"),
        HeldKeys() + " " + RootState());
    Check("REFUSE_E3_concurrent_marker_receipt_unchanged", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy));
    if (firstWon == secondWon)
        return;
    auto& winner = firstWon ? a : b;
    auto& loser = firstWon ? b : a;
    auto& winnerBundle = firstWon ? one : two;
    auto& loserBundle = firstWon ? two : one;
    Check("REFUSE_E3_concurrent_loser_not_cleared", loser.status != CS::ClearedDurably, Name(loser.status));
    winnerBundle.Lease(winner.execution);
    auto const settled = SettleOnce(*winner.fence, Holding(winnerBundle), winnerBundle);
    CheckSettlement("POSITIVE_E3_concurrent_winner_settled", settled, true);
    // The loser's spend, if it got one, is a durable receipt with no execution behind it that cleared anything.
    if (Spent(loser.approval) == "1")
    {
        loserBundle.Lease(loser.execution);
        auto const loserSettled = SettleOnce(*loser.fence, Holding(loserBundle), loserBundle);
        Emit("LAYER_E3_concurrent_loser_spent_settlement", true, Counts(loserSettled) + " ledger " +
            LedgerRead(loserBundle));
    }
    auto const boot = Startup("E3_concurrent_end");
    Emit("LAYER_E3_concurrent_startup", true, Name(boot));
}

// E3 4: the same clearance approval admitted twice at once. Its one-use spend admits at most one.
void E3ConcurrentSameApproval(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    ClearEvidence clear(s, run.signedBy, Fill(0x40));
    E3Clear a(s, clear);
    auto const firstExecution = a.execution;
    E3Clear b(s, clear);
    RunTogether(a, b);
    bool const firstWon = a.status == CS::ClearedDurably, secondWon = b.status == CS::ClearedDurably;
    Emit("LAYER_E3_same_approval_first", true, a.Detail());
    Emit("LAYER_E3_same_approval_second", true, b.Detail());
    Check("POSITIVE_E3_same_approval_exactly_one_clears", firstWon != secondWon,
        std::string(Name(a.status)) + " " + Name(b.status));
    Check("REFUSE_E3_same_approval_one_spend", LedgerRows().starts_with("2|"), LedgerRows());
    if (firstWon == secondWon)
        return;
    auto& winner = firstWon ? a : b;
    clear.Lease(firstWon ? firstExecution : b.execution);
    Check("POSITIVE_E3_same_approval_spend_is_winners", LedgerRead(clear) == "1", LedgerRead(clear));
    auto const settled = SettleOnce(*winner.fence, Holding(clear), clear);
    CheckSettlement("POSITIVE_E3_same_approval_settled", settled, true);
    auto const boot = Startup("E3_same_approval_end");
    Check("POSITIVE_E3_same_approval_ready", boot == BootStatus::Ready, Name(boot));
}

// E3 5: while another writer holds the ledger, the comparison and the spend cannot run, so nothing is admitted.
void E3LedgerLocked(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    sqlite3* holder = nullptr;
    bool const locked = sqlite3_open_v2(std::getenv("PB59_STATUS_LEDGER"), &holder, SQLITE_OPEN_READWRITE,
        nullptr) == SQLITE_OK && sqlite3_exec(holder, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
    Check("HARNESS_ledger_write_lock_held", locked);
    ClearEvidence blocked(s, run.signedBy, Fill(0x40));
    std::string const before = E3Before();
    auto const got = ClearNow(s, blocked);
    Check("HARNESS_ledger_write_lock_released", sqlite3_exec(holder, "ROLLBACK", nullptr, nullptr, nullptr) ==
        SQLITE_OK);
    sqlite3_close(holder);
    if (!CheckE3Refused("REFUSE_E3_ledger_locked", got, before))
        return;
    ClearEvidence clear(s, run.signedBy, Fill(0x41));
    auto const cleared = ClearNow(s, clear);
    if (CheckE3Cleared("POSITIVE_E3_clears_after_lock_released", cleared, clear))
        SettleClearToReady(cleared, clear, "POSITIVE_E3_locked_chain");
}

// E3 6, record phase: the marker records and its process exits with the receipt pending and nothing retained.
std::string RecordConnectionFile()
{
    char const* ledger = std::getenv("PB59_STATUS_LEDGER");
    return std::string(ledger ? ledger : "") + ".e3-record-connection";
}

void E3RestartAfterMarkerRecord(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    std::ofstream(RecordConnectionFile()) << record.execution.transaction.connection << '\n';
    Emit("LAYER_E3_marker_process_exits", true, LedgerRows() + " markers " + MarkerCount());
}

// E3 6, clear phase (a new process): pending receipt, no held-state observation retained by the old process.
void E3RestartAfterMarkerClear(Scenario const& s)
{
    AdmissionRun run(s);
    // The marker's spend names the old process's execution; only its connection id differs between runs.
    std::uint64_t connection = 0;
    std::ifstream(RecordConnectionFile()) >> connection;
    run.signedBy.Lease({ClearanceTransaction{LeaseAllocator(), connection, 1}, FenceExecutor, FenceTimeline});
    RetainMarker(run.signedBy);
    Check("E3_restarted_marker_present", MarkerCount() == "1", MarkerCount());
    Check("E3_restarted_receipt_pending", LedgerRows() == "1|-" && LedgerRead(run.signedBy) == "1",
        LedgerRows() + " " + LedgerRead(run.signedBy));
    auto boot = Startup("E3_restarted");
    Check("REFUSE_E3_restarted_pending_not_ready", boot != BootStatus::Ready, Name(boot));
    ClearEvidence clear(s, run.signedBy, Fill(0x40));
    std::string const before = E3Before();
    if (!CheckE3Refused("REFUSE_E3_restarted_pending_marker", ClearNow(s, clear), before))
        return;
    // The status owner cannot settle without the original execution's termination observation.
    unsigned long unusedObserver = 0;
    RP::MySqlRecoveryFence unbound(RawConnection(true, Link::Exact, &unusedObserver), Primary());
    SettleOptions options;
    options.terminalKey = &FutureTerminalKey;
    auto const got = SettleOnce(unbound, Retained(run.signedBy, std::nullopt), run.signedBy, options);
    CheckSettlement("REFUSE_E3_restarted_no_observation_settles", got, false);
    Check("REFUSE_E3_restarted_receipt_still_pending", LedgerRows() == "1|-", LedgerRows());
    boot = Startup("E3_restarted_unresolved");
    Check("REFUSE_E3_restarted_incident_unresolved", boot != BootStatus::Ready, Name(boot));
}

// A retained termination observation for an execution, taken before its in-process objects are dropped.
std::optional<RP::SignedTerminalRecoveryEvidence> RetainTermination(RP::MySqlRecoveryFence& fence,
    RP::ExecutionLease const& execution, RP::MySqlRecoveryPrimary const& primary, StatusEvidence const& signedBy,
    unsigned long observerThread, std::string const& label)
{
    auto const observed = fence.ObserveTermination(execution, primary);
    Check(label + "_termination_observed", observed.has_value());
    Check(label + "_observer_dropped_with_restart", KillObserver(observerThread));
    if (!observed)
        return std::nullopt;
    return AttestUnder(*observed, signedBy, terminalSigner, FutureTerminalIssuer);
}

// Retained-mode settlement on a fresh owner after a restart: no object from before the restart is used.
Settlement SettleAfterRestart(StatusEvidence const& signedBy,
    std::optional<RP::SignedTerminalRecoveryEvidence> const& retained)
{
    unsigned long unusedObserver = 0;
    RP::MySqlRecoveryFence unbound(RawConnection(true, Link::Exact, &unusedObserver), Primary());
    SettleOptions options;
    options.terminalKey = &FutureTerminalKey;
    return SettleOnce(unbound, Retained(signedBy, retained), signedBy, options);
}

// E3 7: a restart after each stage (marker, marker settlement, clearance, clearance settlement); each stage resumes
// on fresh objects, and the startup gate stays closed until the last settlement.
void E3RestartChain(Scenario const& s)
{
    AdmissionRun run(s);
    std::optional<RP::SignedTerminalRecoveryEvidence> markerTerminal;
    {
        auto record = RecordSpent(run);
        RetainMarker(run.signedBy);
        markerTerminal = RetainTermination(*record.fence, record.execution, record.primary, run.signedBy,
            record.observerThread, "E3_marker");
    }
    auto boot = Startup("E3_after_marker");
    Check("REFUSE_E3_after_marker_not_ready", boot != BootStatus::Ready, Name(boot));
    {
        ClearEvidence clear(s, run.signedBy, Fill(0x40));
        std::string const before = E3Before();
        if (!CheckE3Refused("REFUSE_E3_after_marker_restart_pending", ClearNow(s, clear), before))
            return;
    }
    auto const markerSettled = SettleAfterRestart(run.signedBy, markerTerminal);
    CheckSettlement("POSITIVE_E3_marker_settled_after_restart", markerSettled, true);
    if (!Require("POSITIVE_E3_marker_success_after_restart", LedgerRead(run.signedBy) == "5", LedgerRead(run.signedBy)))
        return;
    boot = Startup("E3_after_marker_settlement");
    Check("REFUSE_E3_custody_held_not_ready", boot != BootStatus::Ready, Name(boot));
    ClearEvidence clear(s, run.signedBy, Fill(0x41));
    std::optional<RP::SignedTerminalRecoveryEvidence> clearTerminal;
    RP::ExecutionLease clearExecution{};
    {
        auto cleared = ClearNow(s, clear);
        if (!CheckE3Cleared("POSITIVE_E3_clears_after_restart", cleared, clear))
            return;
        clearExecution = cleared.execution;
        clearTerminal = RetainTermination(*cleared.fence, cleared.execution, cleared.primary, clear,
            cleared.observerThread, "E3_clearance");
    }
    boot = Startup("E3_after_clearance");
    Check("REFUSE_E3_unsettled_clearance_not_ready", boot != BootStatus::Ready, Name(boot));
    {
        std::string const before = E3Before();
        auto const replay = ClearNow(s, clear);
        Check("REFUSE_E3_replayed_clearance_after_restart", replay.status != CS::ClearedDurably, Name(replay.status));
        Check("REFUSE_E3_replayed_clearance_nothing_written", E3Before() == before, before + " -> " + E3Before());
        Emit("LAYER_REFUSE_E3_replayed_clearance_after_restart", true, replay.Detail());
    }
    clear.Lease(clearExecution);
    auto const clearSettled = SettleAfterRestart(clear, clearTerminal);
    CheckSettlement("POSITIVE_E3_clearance_settled_after_restart", clearSettled, true);
    Check("POSITIVE_E3_clearance_success_after_restart", LedgerRead(clear) == "5", LedgerRead(clear));
    boot = Startup("E3_after_clearance_settlement");
    Check("POSITIVE_E3_restart_chain_ready", boot == BootStatus::Ready, Name(boot));
}

// E3 8: the clearance's spend commits in the ledger and its MySQL transaction then fails (the lease attestation is
// withdrawn after N reads, HARNESS). Swept until the root clears.
void E3UncertainClearSpend(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_E3_marker_settled"))
        return;
    bool uncertain = false;
    // Every limit up to 8, then a coarser sweep: the clearance reads the attestation once per transaction step.
    std::vector<unsigned> limits{1, 2, 3, 4, 5, 6, 7, 8};
    for (unsigned limit = 12; limit <= 512; limit += limit / 2)
        limits.push_back(limit);
    for (std::size_t index = 0; index < limits.size(); ++index)
    {
        unsigned const limit = limits[index];
        ClearEvidence clear(s, run.signedBy, Fill(static_cast<std::uint8_t>(0x30 + index)));
        auto attempt = ClearNow(s, clear, {}, limit);
        std::string const spent = Spent(attempt.approval), tag = "E3_attest_limit_" + std::to_string(limit);
        Emit("LAYER_" + tag, true, attempt.Detail() + " spent " + spent);
        if (attempt.status == CS::ClearedDurably)
        {
            Check("E3_uncertain_spend_observed_before_clear", uncertain);
            if (CheckE3Cleared("POSITIVE_E3_clears_after_uncertain_spends", attempt, clear))
                SettleClearToReady(attempt, clear, "POSITIVE_E3_uncertain_chain");
            return;
        }
        if (spent != "1")
            continue;
        if (RootState().starts_with("1|"))
        {
            // The MySQL commit landed and the entry point could not confirm it: settle it as the success it is.
            Emit("LAYER_" + tag + "_committed_unconfirmed", true, HeldKeys() + " " + RootState());
            Check("E3_uncertain_spend_observed_before_clear", uncertain);
            clear.Lease(attempt.execution);
            auto const settled = SettleOnce(*attempt.fence, Holding(clear), clear);
            CheckSettlement("POSITIVE_" + tag + "_unconfirmed_commit_settled", settled, true);
            Check("POSITIVE_" + tag + "_unconfirmed_commit_success", LedgerRead(clear) == "5", LedgerRead(clear));
            auto const boot = Startup(tag + "_end");
            Check("POSITIVE_E3_uncertain_chain_ready", boot == BootStatus::Ready, Name(boot));
            return;
        }
        uncertain = true;
        Check("REFUSE_" + tag + "_custody_still_held", HeldKeys() != "0|0" && RootState().starts_with("0|") &&
            MarkerCount() == "1", HeldKeys() + " " + RootState() + " markers " + MarkerCount());
        auto const boot = Startup(tag);
        Check("REFUSE_" + tag + "_pending_spend_not_ready", boot != BootStatus::Ready, Name(boot));
        {
            std::string const before = E3Before();
            auto const replay = ClearNow(s, clear);
            Check("REFUSE_" + tag + "_replay", replay.status != CS::ClearedDurably, Name(replay.status));
            Check("REFUSE_" + tag + "_replay_nothing_written", E3Before() == before, before + " -> " + E3Before());
        }
        clear.Lease(attempt.execution);
        auto const settled = SettleOnce(*attempt.fence, Holding(clear), clear);
        CheckSettlement("POSITIVE_" + tag + "_settled", settled, true);
        Check("POSITIVE_" + tag + "_still_held", LedgerRead(clear) == "4", LedgerRead(clear));
    }
    Check("E3_uncertain_sweep_cleared", false);
}

// E3 9: a clearance that ran before the marker was reconciled. The history is produced by a FORGED success for the
// marker that admits the clearance and is then removed; the marker's own settlement runs only after custody was
// released, and must not be inferred from that later snapshot.
void E3HistoricalClearBeforeReconcile(Scenario const& s)
{
    AdmissionRun run(s);
    auto record = RecordSpent(run);
    RetainMarker(run.signedBy);
    std::string const m = LedgerKey(StatusApproval), exact = "X'" + ReceiptHex(StatusApproval) + "'";
    if (!LedgerDo("historical_success", "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (" +
            m + ", " + exact + ", 2)"))
        return;
    ClearEvidence clear(s, run.signedBy, Fill(0x40));
    auto const cleared = ClearNow(s, clear);
    if (!CheckE3Cleared("HARNESS_E3_historical_clearance", cleared, clear))
        return;
    clear.Lease(cleared.execution);
    auto const clearSettled = SettleOnce(*cleared.fence, Holding(clear), clear);
    CheckSettlement("HARNESS_E3_historical_clearance_settled", clearSettled, true);
    LedgerDo("historical_success_removed", "DELETE FROM approval_resolution WHERE approval_id = " + m);
    Check("E3_historical_marker_pending", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    std::string const markers = MarkerCount();
    auto boot = Startup("E3_historical");
    Check("REFUSE_E3_historical_not_ready", boot != BootStatus::Ready, Name(boot));

    auto const late = SettleOnce(*record.fence, Holding(run.signedBy), run.signedBy);
    CheckSettlement("REFUSE_E3_historical_settlement_after_release", late, false);
    Check("REFUSE_E3_historical_success_not_inferred", LedgerRead(run.signedBy) == "1", LedgerRead(run.signedBy));
    auto const lateTerminal = RetainTermination(*record.fence, record.execution, record.primary, run.signedBy,
        record.observerThread, "E3_historical");
    auto const retained = SettleAfterRestart(run.signedBy, lateTerminal);
    CheckSettlement("REFUSE_E3_historical_retained_snapshot_after_release", retained, false);
    Check("REFUSE_E3_historical_success_not_inferred_retained", LedgerRead(run.signedBy) == "1",
        LedgerRead(run.signedBy));
    Check("E3_historical_evidence_preserved", MarkerCount() == markers, markers + " -> " + MarkerCount());
    boot = Startup("E3_historical_unresolved");
    Check("REFUSE_E3_historical_incident_unresolved", boot != BootStatus::Ready, Name(boot));
}

// ---- F1: one live clearance per prior marker receipt (CS01 #80 7548432783; Codex assignment #81 7548424632) -----
//
// PREPARED FOR THE FUTURE F1 PIN; NOT RUN. CS01: wait for the exact F1 source pin before any database run. On #255
// the REFUSE_F1_* labels describe finding F1 of #256 rather than pass. Adapt only the entry-point calls if the F1
// surface changes; do not change the expectations.
//
// The contract (CS01 #81 7548424632):
//   - While an earlier clearance for the same canonical prior marker receipt is pending or unknown, or has succeeded,
//     a competing clearance spend is refused inside the ledger transaction: unspent, the MySQL worker unopened.
//   - Only an exact, authenticated, terminal StillHeld settlement of the earlier clearance lets a fresh, independently
//     authorized approval be admitted. A settled approval stays one-use, and no superseded disposition is inferred.
//
// REAL: as for E3, plus separate operating-system processes: the runner's clear phase, and two contender processes
// this binary spawns and releases together (phase "f1-contender"). SIMULATED (HARNESS): as for E3; a retained
// termination observation carried to a later process in a file beside the ledger (ids only, no secret); the observer
// login's random password passed to the contenders in their environment only.

// A clearance approval numbered beyond Fill's single byte.
ClearanceDigest Numbered(std::uint8_t base, unsigned n)
{
    auto digest = Fill(base);
    digest[0] = static_cast<std::uint8_t>(n & 0xFF);
    digest[1] = static_cast<std::uint8_t>(n >> 8);
    return digest;
}

RP::ExecutionLease ClearExecution(std::uint64_t connection)
{
    return {ClearanceTransaction{ClearLeaseAllocator(), connection, 1}, Fill(0x7B), FenceTimeline};
}

RP::ExecutionLease RecordExecution(std::uint64_t connection)
{
    return {ClearanceTransaction{LeaseAllocator(), connection, 1}, FenceExecutor, FenceTimeline};
}

// The ledger spends the clearance and the entry point returns before the worker opens: the spend's acknowledgement
// is lost (HARNESS: the lease attestation is withdrawn after N reads, the smallest N that leaves the spend).
std::optional<E3Clear> LostAckSpend(Scenario const& s, ClearEvidence& clear, std::string const& label)
{
    for (unsigned limit = 1; limit <= 8; ++limit)
    {
        auto attempt = ClearNow(s, clear, {}, limit);
        Emit("LAYER_" + label + "_limit_" + std::to_string(limit), true, attempt.Detail() + " spent " +
            Spent(attempt.approval));
        if (attempt.status == CS::ClearedDurably)
        {
            Check(label + "_cleared_instead", false);
            return std::nullopt;
        }
        if (Spent(attempt.approval) == "1")
        {
            Check(label + "_spent_unacknowledged", attempt.status != CS::ClearedDurably && !attempt.Opened() &&
                HeldKeys() != "0|0", attempt.Detail());
            clear.Lease(attempt.execution);
            Check(label + "_pending", LedgerRead(clear) == "1", LedgerRead(clear));
            return attempt;
        }
    }
    Check(label + "_spend_not_reached", false);
    return std::nullopt;
}

// The earlier clearance's exact StillHeld settlement on its own fence.
bool SettleStillHeld(E3Clear const& attempt, ClearEvidence& clear, std::string const& label)
{
    clear.Lease(attempt.execution);
    auto const got = SettleOnce(*attempt.fence, Holding(clear), clear);
    CheckSettlement(label, got, true);
    return Require(label + "_exact_still_held", LedgerRead(clear) == "4", LedgerRead(clear));
}

std::string F1File(char const* suffix)
{
    char const* ledger = std::getenv("PB59_STATUS_LEDGER");
    return std::string(ledger ? ledger : "") + suffix;
}

// F1 1, record phase: the marker settles, then clearance C1's spend commits with its acknowledgement lost. The
// process keeps C1's termination observation (ids only) for the next process and exits.
void F1CrossProcessRecord(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_F1_marker_settled"))
        return;
    ClearEvidence first(s, run.signedBy, Fill(0x50));
    auto attempt = LostAckSpend(s, first, "F1_first");
    if (!attempt)
        return;
    auto const observed = attempt->fence->ObserveTermination(attempt->execution, attempt->primary);
    Check("F1_first_termination_observed", observed.has_value());
    if (!observed)
        return;
    std::ofstream(F1File(".f1-ids")) << record.execution.transaction.connection << ' ' <<
        attempt->execution.transaction.connection << ' ' << observed->workerThread << ' ' <<
        observed->observerConnection << ' ' << observed->observerThread << '\n';
    Emit("LAYER_F1_first_process_exits", true, LedgerRows() + " " + HeldKeys() + "|" + RootState());
}

// F1 1, clear phase (a new process): a sibling is refused while C1 is pending; C1 settles StillHeld from its retained
// observation; the sibling's own, still unspent approval then clears.
void F1CrossProcessClear(Scenario const& s)
{
    AdmissionRun run(s);
    std::uint64_t recordConnection = 0, firstConnection = 0, worker = 0, observerConnection = 0, observerThread = 0;
    std::ifstream(F1File(".f1-ids")) >> recordConnection >> firstConnection >> worker >> observerConnection >>
        observerThread;
    run.signedBy.Lease(RecordExecution(recordConnection));
    RetainMarker(run.signedBy);
    ClearEvidence first(s, run.signedBy, Fill(0x50));
    first.Lease(ClearExecution(firstConnection));
    Check("F1_restarted_marker_success_first_pending", LedgerRead(run.signedBy) == "5" && LedgerRead(first) == "1",
        LedgerRead(run.signedBy) + " " + LedgerRead(first));
    auto boot = Startup("F1_restarted");
    Check("REFUSE_F1_restarted_pending_clearance_not_ready", boot != BootStatus::Ready, Name(boot));
    ClearEvidence sibling(s, run.signedBy, Fill(0x51));
    {
        std::string const before = E3Before();
        if (!CheckE3Refused("REFUSE_F1_sibling_while_first_pending_other_process", ClearNow(s, sibling), before))
            return;
    }
    {
        std::string const before = E3Before();
        auto const replay = ClearNow(s, first);
        Check("REFUSE_F1_pending_first_replayed", replay.status != CS::ClearedDurably && E3Before() == before,
            replay.Detail());
    }
    first.Lease(ClearExecution(firstConnection));
    RP::PhysicalRecoveryIdentity const identity{ClearExecution(firstConnection), Primary(), worker,
        observerConnection, observerThread};
    auto const settled = SettleAfterRestart(first, AttestUnder(identity, first, terminalSigner,
        FutureTerminalIssuer));
    CheckSettlement("POSITIVE_F1_first_settled_still_held_after_restart", settled, true);
    if (!Require("POSITIVE_F1_first_exact_still_held", LedgerRead(first) == "4", LedgerRead(first)))
        return;
    {
        std::string const before = E3Before();
        auto const replay = ClearNow(s, first);
        Check("REFUSE_F1_still_held_approval_stays_one_use", replay.status != CS::ClearedDurably &&
            E3Before() == before, replay.Detail());
    }
    auto const cleared = ClearNow(s, sibling);
    if (CheckE3Cleared("POSITIVE_F1_fresh_approval_after_exact_still_held", cleared, sibling))
        SettleClearToReady(cleared, sibling, "POSITIVE_F1_cross_process_chain");
}

// One contender process: this binary in phase f1-contender, released with its rival through its stdin.
struct Contender
{
    pid_t pid = -1;
    int release = -1;
    FILE* output = nullptr;
    unsigned approval = 0;
    int status = -1, begins = -1, observed = 0;
    std::uint64_t connection = 0, worker = 0, observerConnection = 0, observerThread = 0;
};

extern "C" char** environ;

bool SpawnContender(Contender& c, unsigned approval, std::uint64_t recordConnection)
{
    int in[2], out[2];
    if (pipe(in) || pipe(out))
        return false;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    posix_spawn_file_actions_addclose(&actions, in[1]);
    posix_spawn_file_actions_addclose(&actions, out[0]);
    std::string const spec = std::to_string(approval) + " " + std::to_string(recordConnection);
    setenv("PB59_F1_CONTENDER", spec.c_str(), 1);
    setenv("PB59_F1_OBSERVER_PASSWORD", observerPassword.c_str(), 1);
    std::string self = "/proc/self/exe", phase = "f1-contender";
    std::vector<char*> args{self.data(), socketPath.data(), grantSocket.data(), serverVersion.data(),
        caseName.data(), phase.data(), nullptr};
    int const spawned = posix_spawn(&c.pid, "/proc/self/exe", &actions, nullptr, args.data(), environ);
    unsetenv("PB59_F1_CONTENDER");
    unsetenv("PB59_F1_OBSERVER_PASSWORD");
    posix_spawn_file_actions_destroy(&actions);
    close(in[0]);
    close(out[1]);
    c.release = in[1];
    c.output = fdopen(out[0], "r");
    c.approval = approval;
    return spawned == 0 && c.output;
}

// Forward the contender's own check lines; stop at the marker line.
bool ReadContender(Contender& c, std::string const& until)
{
    char* line = nullptr;
    std::size_t size = 0;
    bool found = false;
    while (!found && getline(&line, &size, c.output) > 0)
    {
        std::string text(line);
        if (text.starts_with("F1READY"))
            found = until == "F1READY";
        else if (text.starts_with("F1RESULT"))
        {
            std::istringstream(text.substr(9)) >> c.status >> c.connection >> c.begins >> c.observed >> c.worker >>
                c.observerConnection >> c.observerThread;
            found = until == "F1RESULT";
        }
        else
            std::cout << text << std::flush;
    }
    free(line);
    return found;
}

// The contender process: prepares its clearance, waits for the release byte, runs only the entry point, reports.
int F1Contender(Scenario const& s)
{
    char const* spec = std::getenv("PB59_F1_CONTENDER");
    char const* observer = std::getenv("PB59_F1_OBSERVER_PASSWORD");
    if (!spec || !observer)
        return 65;
    observerPassword = observer;
    unsigned approval = 0;
    std::uint64_t recordConnection = 0;
    std::istringstream(spec) >> approval >> recordConnection;
    StatusEvidence record(s);
    record.Lease(RecordExecution(recordConnection));
    RetainMarker(record);
    ClearEvidence clear(s, record, Fill(static_cast<std::uint8_t>(approval)));
    E3Clear attempt(s, clear);
    std::cout << "F1READY" << std::endl;
    char go = 0;
    if (read(0, &go, 1) != 1)
        return 66;
    attempt.Run();
    attempt.Finish();
    auto const observed = attempt.fence->ObserveTermination(attempt.execution, attempt.primary);
    std::cout << "F1RESULT " << static_cast<int>(attempt.status) << ' ' << attempt.execution.transaction.connection <<
        ' ' << attempt.ran.begins << ' ' << (observed ? 1 : 0) << ' ' << (observed ? observed->workerThread : 0) <<
        ' ' << (observed ? observed->observerConnection : 0) << ' ' << (observed ? observed->observerThread : 0) <<
        std::endl;
    return allOk ? 0 : 1;
}

// F1 2: two clearances with their own approvals, in two processes released together. One spend, one clear.
void F1ConcurrentProcesses(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_F1_marker_settled"))
        return;
    std::array<Contender, 2> contenders;
    bool ready = true;
    for (std::size_t i = 0; i < contenders.size(); ++i)
        ready = SpawnContender(contenders[i], 0x52 + i, record.execution.transaction.connection) &&
            ReadContender(contenders[i], "F1READY") && ready;
    Check("HARNESS_F1_contenders_ready", ready);
    // Released together; a contender that is not ready gets end of file instead and exits without clearing.
    std::signal(SIGPIPE, SIG_IGN);
    char const go = 'x';
    for (auto& c : contenders)
    {
        if (ready && c.release >= 0 && write(c.release, &go, 1) != 1)
            ready = false;
    }
    for (auto& c : contenders)
    {
        if (c.release >= 0)
            close(c.release);
        Check("HARNESS_F1_contender_" + std::to_string(c.approval) + "_reported", ReadContender(c, "F1RESULT"));
        int code = -1;
        if (c.pid > 0)
            waitpid(c.pid, &code, 0);
        if (c.output)
            fclose(c.output);
        Check("HARNESS_F1_contender_" + std::to_string(c.approval) + "_exit_0", WIFEXITED(code) &&
            WEXITSTATUS(code) == 0, std::to_string(code));
    }
    if (!ready)
        return;
    int const cleared = static_cast<int>(CS::ClearedDurably);
    std::string const spentA = Spent(Fill(0x52)), spentB = Spent(Fill(0x53));
    for (auto const& c : contenders)
        Emit("LAYER_F1_contender_" + std::to_string(c.approval), true, std::to_string(c.status) + " begins " +
            std::to_string(c.begins) + " spent " + Spent(Fill(static_cast<std::uint8_t>(c.approval))));
    bool const firstWon = contenders[0].status == cleared, secondWon = contenders[1].status == cleared;
    Check("POSITIVE_F1_processes_exactly_one_clears", firstWon != secondWon,
        std::to_string(contenders[0].status) + " " + std::to_string(contenders[1].status));
    Check("REFUSE_F1_processes_one_clearance_spend", (spentA == "1") != (spentB == "1"), spentA + " " + spentB);
    Check("POSITIVE_F1_processes_root_cleared_once", HeldKeys() == "0|0" && RootState().starts_with("1|"),
        HeldKeys() + " " + RootState());
    if (firstWon == secondWon)
        return;
    auto const& winner = firstWon ? contenders[0] : contenders[1];
    auto const& loser = firstWon ? contenders[1] : contenders[0];
    Check("REFUSE_F1_processes_loser_worker_unopened", loser.begins == 0, std::to_string(loser.begins));
    Check("POSITIVE_F1_processes_winner_observed", winner.observed == 1);
    ClearEvidence bundle(s, run.signedBy, Fill(static_cast<std::uint8_t>(winner.approval)));
    bundle.Lease(ClearExecution(winner.connection));
    RP::PhysicalRecoveryIdentity const identity{ClearExecution(winner.connection), Primary(), winner.worker,
        winner.observerConnection, winner.observerThread};
    auto const settled = SettleAfterRestart(bundle, AttestUnder(identity, bundle, terminalSigner,
        FutureTerminalIssuer));
    CheckSettlement("POSITIVE_F1_processes_winner_settled", settled, true);
    Check("POSITIVE_F1_processes_winner_success", LedgerRead(bundle) == "5", LedgerRead(bundle));
    auto const boot = Startup("F1_processes_end");
    Check("POSITIVE_F1_processes_ready", boot == BootStatus::Ready, Name(boot));
}

// F1 3: pending, unknown and unrelated still-held states refuse the sibling; the earlier clearance's exact StillHeld
// admits a fresh approval only; a cleared sibling, settled or not, refuses every later one.
void F1StillHeldRetry(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_F1_marker_settled"))
        return;
    ClearEvidence first(s, run.signedBy, Fill(0x50));
    auto attempt = LostAckSpend(s, first, "F1_first");
    if (!attempt)
        return;
    std::string const marker = LedgerKey(StatusApproval);
    Check("POSITIVE_F1_clearance_spend_links_marker", LedgerSql("SELECT hex(marker_approval_id) || '|' || "
        "(marker_evidence = (SELECT evidence FROM approval_spend WHERE approval_id = " + marker + ")) FROM "
        "approval_spend WHERE approval_id = " + LedgerKey(first.spend.binding.approval)) ==
        Hex(StatusApproval).substr(2) + "|1", LedgerSql("SELECT hex(marker_approval_id) FROM approval_spend WHERE "
        "approval_id = " + LedgerKey(first.spend.binding.approval)));
    std::uint8_t next = 0x51;
    auto const refused = [&](std::string const& label,
        std::function<void(RP::SignedRestartRecoveryEvidence&)> const& tamper = {})
    {
        ClearEvidence sibling(s, run.signedBy, Fill(next++));
        std::string const before = E3Before();
        return CheckE3Refused(label, ClearNow(s, sibling, tamper), before);
    };
    if (!refused("REFUSE_F1_sibling_while_first_pending"))
        return;
    std::string const key = LedgerKey(first.spend.binding.approval), receipt = ReceiptHex(first.spend.binding.approval);
    LedgerDo("first_unknown", "INSERT INTO approval_resolution (approval_id, evidence, outcome) VALUES (" + key +
        ", X'" + receipt + "00', 1)");
    bool ok = Require("F1_first_unknown", LedgerRead(first) == "3" && LedgerRead(run.signedBy) == "5",
                  LedgerRead(first) + " " + LedgerRead(run.signedBy)) &&
        refused("REFUSE_F1_sibling_while_first_unknown");
    LedgerDo("first_unknown_removed", "DELETE FROM approval_resolution WHERE approval_id = " + key);
    if (!ok)
        return;
    {
        // A StillHeld receipt for another clearance of the same marker (linked to the marker as F1's format 3
        // links a real clearance spend), never related to C1. The marker still reads exactly, so the ledger attests.
        ClearEvidence other(s, run.signedBy, Fill(0x5F));
        other.Lease(ClearExecution(attempt->execution.transaction.connection + 1000));
        auto const bytes = RP::EncodeSpentApproval(other.spend, StatusIssuer);
        std::string const otherKey = LedgerKey(Fill(0x5F)), blob = bytes ? "X'" + Hex(*bytes).substr(2) + "'" : "";
        ok = !blob.empty() && LedgerDo("unrelated_still_held_spend", "INSERT INTO approval_spend (approval_id, "
                "evidence, marker_approval_id, marker_evidence) VALUES (" + otherKey + ", " + blob + ", " + marker +
                ", (SELECT evidence FROM approval_spend WHERE approval_id = " + marker + "))") &&
            LedgerDo("unrelated_still_held", "INSERT INTO approval_resolution (approval_id, evidence, outcome) "
                "VALUES (" + otherKey + ", " + blob + ", 1)") &&
            Require("FORGED_unrelated_still_held_ledger_attests", LedgerRead(run.signedBy) == "5" &&
                LedgerRead(other) == "4", LedgerRead(run.signedBy) + " " + LedgerRead(other)) &&
            refused("REFUSE_F1_sibling_when_only_unrelated_clearance_still_held");
        if (!ok)
            return;
    }
    Check("F1_first_still_pending", LedgerRead(first) == "1", LedgerRead(first));
    if (!SettleStillHeld(*attempt, first, "POSITIVE_F1_first_settled"))
        return;
    {
        std::string const before = E3Before();
        auto const replay = ClearNow(s, first);
        Check("REFUSE_F1_still_held_approval_stays_one_use", replay.status != CS::ClearedDurably &&
            E3Before() == before, replay.Detail());
    }
    if (!refused("REFUSE_F1_fresh_approval_mismatched_prior_timeline", [](auto& e) {
            e.proof.prior->timeline = Fill(0x2C);
            ResignMarkerWitness(e);
        }))
        return;
    ClearEvidence fresh(s, run.signedBy, Fill(next++));
    auto const cleared = ClearNow(s, fresh);
    if (!CheckE3Cleared("POSITIVE_F1_fresh_approval_after_exact_still_held", cleared, fresh))
        return;
    if (!refused("REFUSE_F1_sibling_while_successful_clearance_unsettled"))
        return;
    fresh.Lease(cleared.execution);
    auto const settled = SettleOnce(*cleared.fence, Holding(fresh), fresh);
    CheckSettlement("POSITIVE_F1_fresh_settled", settled, true);
    Check("POSITIVE_F1_fresh_success", LedgerRead(fresh) == "5", LedgerRead(fresh));
    if (!refused("REFUSE_F1_sibling_after_successful_clearance"))
        return;
    auto const boot = Startup("F1_retry_end");
    Check("POSITIVE_F1_retry_chain_ready", boot == BootStatus::Ready, Name(boot));
}

// F1 4: the clearance's MySQL commit lands and its acknowledgement is lost. Swept one read at a time from inside the
// worker's transaction (e255b: limits 4-202 fail there) by withdrawing the lease attestation after N reads; each
// attempt that spends without clearing settles StillHeld before the next one (the F1 retry rule).
void F1LostAckAfterCommit(Scenario const& s)
{
    AdmissionRun run(s);
    auto const record = RecordSpent(run);
    RetainMarker(run.signedBy);
    if (!SettleMarker(record, run.signedBy, "POSITIVE_F1_marker_settled"))
        return;
    unsigned sibling = 0;
    auto const refusedSibling = [&](std::string const& label)
    {
        ClearEvidence other(s, run.signedBy, Numbered(0x5E, sibling++));
        std::string const before = E3Before();
        return CheckE3Refused(label, ClearNow(s, other), before);
    };
    unsigned stillHeld = 0;
    for (unsigned limit = 200; limit <= 600; ++limit)
    {
        ClearEvidence clear(s, run.signedBy, Numbered(0x5D, limit));
        auto attempt = ClearNow(s, clear, {}, limit);
        bool const spent = Spent(attempt.approval) == "1", released = RootState().starts_with("1|");
        if (!spent)
            continue;
        if (!released)
        {
            ++stillHeld;
            if (!SettleStillHeld(attempt, clear, "POSITIVE_F1_limit_" + std::to_string(limit) + "_settled"))
                return;
            continue;
        }
        Emit("LAYER_F1_first_commit", true, "limit " + std::to_string(limit) + " " + attempt.Detail() +
            " still_held_before " + std::to_string(stillHeld));
        bool const acknowledged = attempt.status == CS::ClearedDurably;
        // e255b never produced a commit that lands unacknowledged; when the sweep cannot either, the case still
        // proves the successful-sibling refusals and reports the window as not located (not a pass of that state).
        Emit("LAYER_F1_lost_ack_after_commit_window", true, acknowledged ? "not located: the first commit was "
            "acknowledged" : "located");
        if (!refusedSibling(acknowledged ? "REFUSE_F1_sibling_while_cleared_unsettled" :
                "REFUSE_F1_sibling_while_commit_unacknowledged"))
            return;
        auto const boot = Startup("F1_unacknowledged");
        Check("REFUSE_F1_unacknowledged_commit_not_ready", boot != BootStatus::Ready, Name(boot));
        clear.Lease(attempt.execution);
        auto const settled = SettleOnce(*attempt.fence, Holding(clear), clear);
        CheckSettlement("POSITIVE_F1_committed_clearance_settled", settled, true);
        Check("POSITIVE_F1_committed_clearance_success", LedgerRead(clear) == "5", LedgerRead(clear));
        if (!refusedSibling("REFUSE_F1_sibling_after_settled_success"))
            return;
        auto const end = Startup("F1_lost_ack_end");
        Check("POSITIVE_F1_lost_ack_chain_ready", end == BootStatus::Ready, Name(end));
        return;
    }
    Check("F1_lost_ack_sweep_committed", false);
}

void FencePhase(Scenario const& s)
{
    {
        MySqlSession boot(socketPath, Custody, Expected());
        Check("boot_unresolved_after_restart", InspectBeforeUpdates(boot, Scope()) == BootStatus::Unresolved);
    }
    std::string const before = InventoryFingerprint();
    switch (s.fence)
    {
        case Fence::AdmitRecord: Admit253Record(s); break;
        case Fence::AdmitSettleRefusals: Admit253SettleRefusals(s); break;
        case Fence::AdmitRevokedCaller: Admit253RevokedCaller(s); break;
        case Fence::AdmitRevokedStatusGrant: Admit253RevokedStatusGrant(s); break;
        case Fence::AdmitSettlementCallerChanged: Admit253SettlementCallerChanged(s); break;
        case Fence::AdmitSettlementGrantExpired: Admit253SettlementGrantExpired(s); break;
        case Fence::AdmitSettlementGrantRevoked: Admit253SettlementGrantRevoked(s); break;
        case Fence::AdmitTerminalOverlap: Admit253TerminalOverlap(s); break;
        case Fence::AdmitClearChain: Admit253ClearChain(s); break;
        case Fence::E3PriorDisposition: E3PriorDisposition(s); break;
        case Fence::E3PriorMismatch: E3PriorMismatch(s); break;
        case Fence::E3ConcurrentClear: E3ConcurrentClear(s); break;
        case Fence::E3ConcurrentSameApproval: E3ConcurrentSameApproval(s); break;
        case Fence::E3LedgerLocked: E3LedgerLocked(s); break;
        case Fence::E3RestartAfterMarker: E3RestartAfterMarkerRecord(s); break;
        case Fence::E3RestartChain: E3RestartChain(s); break;
        case Fence::E3UncertainClearSpend: E3UncertainClearSpend(s); break;
        case Fence::E3HistoricalClearBeforeReconcile: E3HistoricalClearBeforeReconcile(s); break;
        case Fence::F1CrossProcess: F1CrossProcessRecord(s); break;
        case Fence::F1ConcurrentProcesses: F1ConcurrentProcesses(s); break;
        case Fence::F1StillHeldRetry: F1StillHeldRetry(s); break;
        case Fence::F1LostAckAfterCommit: F1LostAckAfterCommit(s); break;
        default: Check("case_needs_the_8c8cf0ef_api", false); break;
    }
    Check("observer_dropped", Admin().Raw("DROP USER IF EXISTS " + ObserverId));
    Emit("end_state_markers_and_root", true, Scalar("SELECT COUNT(*) FROM pb59_custody_restart_marker") + " " +
        HeldKeys() + "|" + RootState() + " ledger " + LedgerRows());
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == before, before + " -> " + after);
}

void Record(Scenario const& s)
{
    FencePhase(s);
}

void ClearPhase(Scenario const& s)
{
    if (s.fence != Fence::E3RestartAfterMarker && s.fence != Fence::F1CrossProcess)
    {
        Check("case_needs_the_8c8cf0ef_api", false);
        return;
    }
    std::string const before = InventoryFingerprint();
    if (s.fence == Fence::F1CrossProcess)
        F1CrossProcessClear(s);
    else
        E3RestartAfterMarkerClear(s);
    Check("observer_dropped", Admin().Raw("DROP USER IF EXISTS " + ObserverId));
    Emit("end_state_markers_and_root", true, MarkerCount() + " " + HeldKeys() + "|" + RootState() + " ledger " +
        LedgerRows());
    std::string const after = InventoryFingerprint();
    Check("inventory_unchanged", after == before, before + " -> " + after);
}
#endif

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
            if (!PB59_ADMISSION || name.starts_with("admit253_") || name.starts_with("e3_") ||
                name.starts_with("f1_"))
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
    if (found == Cases.end() ||
        (PB59_ADMISSION && !caseName.starts_with("admit253_") && !caseName.starts_with("e3_") &&
            !caseName.starts_with("f1_")) ||
        (phase != "setup" && phase != "record" && phase != "clear" && (!PB59_ADMISSION || phase != "f1-contender")))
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
#if PB59_ADMISSION
    else if (phase == "f1-contender")
        return F1Contender(found->second);
#endif
    else
        ClearPhase(found->second);
    return allOk ? 0 : 1;
}
