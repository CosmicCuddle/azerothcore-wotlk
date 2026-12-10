// Standalone native-header characterization using scripted C API responses.
// No real database, SQL execution or protected-operation authorization.
#include "PB59MySqlCustodyConnection.h"
#include <cstdlib>
#include <iostream>
#include <string>
#include <source_location>

namespace
{
using Owner = PB59::Custody::MySqlCustodyConnection;
enum class Kind { Connection, Thread, Event, Ordinary, Call };
enum class Scenario { Good, NoCapture, ChangedEvent, AuthorityRefuses, AuthorityDrift,
    BadScalar, CloseFails, LostThread, MissingEvent, NormalReadFails };
Scenario scenario;
MYSQL db{};
MYSQL_STMT* live = nullptr;
MYSQL_RES metadata{};
MYSQL_FIELD field{};
MYSQL_BIND* binding = nullptr;
Kind kind;
std::uint64_t event = 42, thread = 7;
unsigned fetched, advances, authorityCalls, eventReads, commits, closes, statementCloses;
bool pending = false, badOrdinary = false, commitError = false, commitLeavesTransaction = false;
std::uint64_t callValue = 55;
unsigned postCommitFault = 0, postCommitReads = 0;
unsigned checks = 0;
unsigned callPrepares = 0, callExecutes = 0, executorFault = 0;
std::string lastCall;
std::array<std::uint8_t, 32> lastPermit{};
void check(bool ok, std::source_location where = std::source_location::current())
{
    if (!ok) { std::cerr << "Failed case " << static_cast<unsigned>(scenario) << " line " << where.line() << '\n'; std::abort(); }
    ++checks;
}
void reset(Scenario s)
{
    if (live) std::abort();
    scenario = s; db = {}; db.server_status = SERVER_STATUS_AUTOCOMMIT;
    event = 42; thread = 7; binding = nullptr;
    fetched = advances = authorityCalls = eventReads = commits = closes = statementCloses = 0;
    pending = badOrdinary = commitError = commitLeavesTransaction = false; callValue = 55;
    postCommitFault = postCommitReads = 0;
    callPrepares = callExecutes = executorFault = 0; lastCall.clear(); lastPermit.fill(0);
}
void accessBinding()
{
    if (binding)
    {
        auto* value = static_cast<volatile std::uint64_t*>(binding->buffer);
        *value = *value;
        using Flag = std::remove_pointer_t<decltype(binding->is_null)>;
        volatile Flag* null = binding->is_null;
        volatile Flag* error = binding->error;
        *null = *null;
        *error = *error;
    }
}
}

extern "C" {
unsigned long mysql_thread_id(MYSQL*) { return 10; }
unsigned int mysql_errno(MYSQL*) { return 0; }
unsigned int mysql_stmt_errno(MYSQL_STMT*) { return 0; }
unsigned int mysql_warning_count(MYSQL*) { return 0; }
decltype(mysql_more_results(nullptr)) mysql_more_results(MYSQL*) { return pending; }
void mysql_close(MYSQL*) { if (live) std::abort(); ++closes; }
int mysql_get_option(MYSQL*, enum mysql_option, void* p) { *static_cast<decltype(mysql_more_results(nullptr))*>(p) = false; return 0; }
int mysql_query(MYSQL* c, const char* q)
{
    if (std::string_view(q) == "START TRANSACTION READ WRITE") c->server_status |= SERVER_STATUS_IN_TRANS;
    return 0;
}
decltype(mysql_commit(nullptr)) mysql_commit(MYSQL* c)
{
    ++commits;
    if (!commitLeavesTransaction) c->server_status &= ~SERVER_STATUS_IN_TRANS;
    if (postCommitFault == 1) ++thread;
    return commitError;
}
MYSQL_STMT* mysql_stmt_init(MYSQL*)
{
    if (live) std::abort();
    fetched = advances = 0; binding = nullptr;
    live = new MYSQL_STMT{}; return live;
}
int mysql_stmt_prepare(MYSQL_STMT*, const char* q, unsigned long n)
{
    std::string_view sql(q, n);
    if (sql == "SELECT CONNECTION_ID()") kind = Kind::Connection;
    else if (sql == "SELECT PS_CURRENT_THREAD_ID()")
    {
        kind = Kind::Thread;
        if (commits)
        {
            ++postCommitReads;
            if (postCommitFault == 2) return 1;
        }
    }
    else if (sql.starts_with("SELECT tx.EVENT_ID")) kind = Kind::Event;
    else if (sql == "CALL pb59_lock_restart_marker(?)" || sql == "CALL pb59_record_restart_marker(?)")
    {
        kind = Kind::Call; ++callPrepares; lastCall = sql;
        return executorFault == 1;
    }
    else kind = Kind::Ordinary;
    return 0;
}
unsigned long mysql_stmt_param_count(MYSQL_STMT*) { return kind == Kind::Event ? 1 : kind == Kind::Call ? (executorFault == 2 ? 2 : 1) : 0; }
decltype(mysql_stmt_bind_param(nullptr, nullptr)) mysql_stmt_bind_param(MYSQL_STMT*, MYSQL_BIND* p)
{
    if (kind == Kind::Call)
    {
        if (p->buffer_type != MYSQL_TYPE_BLOB || p->buffer_length != 32 ||
            static_cast<std::uint8_t const*>(p->buffer)[0] != 9) std::abort();
        std::copy_n(static_cast<std::uint8_t const*>(p->buffer), lastPermit.size(), lastPermit.begin());
        return executorFault == 3;
    }
    if (kind != Kind::Event || *static_cast<std::uint64_t*>(p->buffer) != 7) std::abort();
    return 0;
}
int mysql_stmt_execute(MYSQL_STMT*)
{
    if (kind == Kind::Event) ++eventReads;
    if (kind == Kind::Thread && commits && postCommitFault == 3)
        db.server_status |= SERVER_STATUS_IN_TRANS;
    if (kind == Kind::Call)
    {
        ++callExecutes; pending = true;
        field.type = MYSQL_TYPE_LONGLONG; field.flags = UNSIGNED_FLAG;
        return executorFault == 4;
    }
    return 0;
}
unsigned int mysql_stmt_field_count(MYSQL_STMT*) { return advances ? 0 : 1; }
int mysql_stmt_store_result(MYSQL_STMT*) { return 0; }
unsigned long long mysql_stmt_num_rows(MYSQL_STMT*) { return kind == Kind::Event && scenario == Scenario::MissingEvent && eventReads > 1 ? 0 : 1; }
unsigned long long mysql_stmt_affected_rows(MYSQL_STMT*) { return 1; }
MYSQL_RES* mysql_stmt_result_metadata(MYSQL_STMT*) { return &metadata; }
unsigned int mysql_num_fields(MYSQL_RES*) { return 1; }
MYSQL_FIELD* mysql_fetch_fields(MYSQL_RES*) { return &field; }
void mysql_free_result(MYSQL_RES*) {}
decltype(mysql_stmt_bind_result(nullptr, nullptr)) mysql_stmt_bind_result(MYSQL_STMT*, MYSQL_BIND* p) { binding = p; return 0; }
int mysql_stmt_fetch(MYSQL_STMT*)
{
    if (++fetched == 2) return MYSQL_NO_DATA;
    *static_cast<std::uint64_t*>(binding->buffer) = kind == Kind::Connection ? 10 : kind == Kind::Thread ? thread : kind == Kind::Event ? event : kind == Kind::Call ? callValue : 55;
    *binding->is_null = kind == Kind::Ordinary && badOrdinary;
    return 0;
}
decltype(mysql_stmt_free_result(nullptr)) mysql_stmt_free_result(MYSQL_STMT*) { return 0; }
int mysql_stmt_next_result(MYSQL_STMT*) { if (++advances == 1) return 0; pending = false; return -1; }
decltype(mysql_stmt_close(nullptr)) mysql_stmt_close(MYSQL_STMT* s)
{
    if (s != live) std::abort();
    accessBinding(); binding = nullptr; ++statementCloses;
    delete live; live = nullptr; pending = false;
    return kind == Kind::Call && scenario == Scenario::CloseFails;
}
}

// Test-only definition of the existing friend. No production friend changes.
namespace PB59::Custody::RecoveryProof
{
class MySqlRecoveryFence
{
public:
    static bool Capture(Owner& owner, std::uint64_t generation = 55) { return owner.CaptureProtectedCallIdentity(generation); }
    static auto Handoff(Owner& owner, bool final = false)
    {
        return owner.ObserveMarkerHandoff(final ? Owner::ProtectedCallKind::Mutation : Owner::ProtectedCallKind::Lock);
    }
    static bool Acknowledge(Owner& owner, unsigned fault = 0)
    {
        auto observation = Handoff(owner, true);
        if (!observation)
            return false;
        Owner::MarkerFinalAuthorizationReceipt receipt{*observation, {}};
        receipt.permit[0] = 9;
        receipt.permit.back() = 1;
        switch (fault)
        {
            case 1: return owner.AcceptMarkerFinalAuthorization(std::nullopt);
            case 2: ++receipt.handoff.event; break;
            case 3: ++receipt.handoff.generation; break;
            case 4: receipt.handoff.reservation.reset(); break;
            case 5: receipt.permit = *observation->reservation; break;
            case 6: receipt.permit.fill(0); break;
            case 7: ++receipt.handoff.connection; break;
            case 8: ++receipt.handoff.thread; break;
            case 9: ++event; break;
            case 10: receipt.permit.back() = 2; break;
            default: break;
        }
        return owner.AcceptMarkerFinalAuthorization(receipt);
    }
    static auto ExecuteMarker(Owner& owner, bool mutation = false, bool permitPresent = true, bool authorized = true,
        bool reuse = false, bool alterDuringCheck = false, bool acknowledge = true)
    {
        std::array<std::uint8_t, 32> permit{};
        if (permitPresent) { permit[0] = 9; permit.back() = mutation && !reuse ? 1 : 0; }
        if (mutation && acknowledge && !Acknowledge(owner))
            return std::optional<std::uint64_t>{};
        return owner.ExecuteProtectedMarkerCall(mutation ? Owner::ProtectedCallKind::Mutation : Owner::ProtectedCallKind::Lock,
            permit, [&]() noexcept { if (alterDuringCheck) permit.back() = 7; return authorized; });
    }
    static bool Preflight(Owner& owner, bool mutation = false, bool authorized = true, bool drift = false)
    {
        return owner.BeginProtectedCall(mutation ? Owner::ProtectedCallKind::Mutation : Owner::ProtectedCallKind::Lock,
            [&]() noexcept { if (drift) ++event; return authorized; });
    }
    static auto Complete(Owner& owner, bool mutation = false, bool preflight = true)
    {
        if (preflight && !Preflight(owner, mutation))
            return std::optional<std::uint64_t>{};
        Owner::Statement stmt(mysql_stmt_init(&db));
        kind = Kind::Call; pending = true;
        field.type = scenario == Scenario::BadScalar ? MYSQL_TYPE_STRING : MYSQL_TYPE_LONGLONG;
        field.flags = UNSIGNED_FLAG;
        return owner.CompleteProtectedCall(std::move(stmt), mutation ? Owner::ProtectedCallKind::Mutation : Owner::ProtectedCallKind::Lock, []() noexcept {
            ++authorityCalls;
            if (scenario == Scenario::AuthorityDrift) ++event;
            return scenario != Scenario::AuthorityRefuses;
        });
    }
    static bool Commit(Owner& owner, bool authorized = true, bool drift = false)
    {
        return owner.CommitProtectedMutation([&]() noexcept {
            ++authorityCalls;
            if (drift) ++event;
            return authorized;
        });
    }
};
}

int main()
{
    using Access = PB59::Custody::RecoveryProof::MySqlRecoveryFence;
    for (unsigned i = 0; i < static_cast<unsigned>(Scenario::NormalReadFails); ++i)
    {
        reset(static_cast<Scenario>(i));
        Owner owner{Owner::Connection(&db)};
        check(owner.BeginRestartRecovery(10));
        if (scenario != Scenario::NoCapture) check(Access::Capture(owner));
        if (scenario == Scenario::ChangedEvent) ++event;
        if (scenario == Scenario::LostThread) ++thread;
        auto result = Access::Complete(owner);
        check(!live && !pending);
        check(commits == 0);
        if (scenario == Scenario::Good)
        {
            check(result == 55 && owner.Current());
            check(authorityCalls == 1 && eventReads == 5 && closes == 0);
            check(!owner.Commit() && commits == 0);
            check(!owner.Current());
        }
        else
        {
            check(!result && !owner.Current() && !owner.Borrow());
            check(closes == 1);
            check(authorityCalls == (scenario == Scenario::AuthorityRefuses || scenario == Scenario::AuthorityDrift ? 1u : 0u));
            check(!owner.Commit() && commits == 0);
        }
        check(closes == 1);
    }
    reset(Scenario::NormalReadFails);
    Owner owner{Owner::Connection(&db)};
    check(owner.Begin(10));
    badOrdinary = true;
    check(!owner.ReadBound("SELECT 55", {}));
    check(!owner.Current() && !live);
    owner.Close();
    check(closes == 1);
    reset(Scenario::Good);
    Owner ordinary{Owner::Connection(&db)};
    check(ordinary.Begin(10));
    check(ordinary.Commit());
    check(commits == 1 && closes == 1 && !ordinary.Current());
    // Separate lock acknowledgement and final mutation completion; no real SQL.
    for (unsigned stage = 0; stage < 13; ++stage)
    {
        reset(Scenario::Good);
        Owner protectedOwner{Owner::Connection(&db)};
        check(protectedOwner.BeginRestartRecovery(10));
        check(Access::Capture(protectedOwner));
        if (stage == 0) // capture alone
        {
            check(!Access::Commit(protectedOwner) && commits == 0);
            check(!protectedOwner.Current() && closes == 1);
            continue;
        }
        if (stage == 1) // mutation before lock
        {
            callValue = 1;
            check(!Access::Complete(protectedOwner, true) && authorityCalls == 0);
            check(!Access::Commit(protectedOwner) && commits == 0 && closes == 1);
            continue;
        }
        if (stage == 2) callValue = 0; // invalid lock response
        auto lock = Access::Complete(protectedOwner);
        if (stage == 2)
        {
            check(!lock && authorityCalls == 0 && eventReads == 3);
            check(!Access::Commit(protectedOwner) && commits == 0 && closes == 1);
            continue;
        }
        check(lock == 55);
        if (stage == 3) // lock alone cannot commit
        {
            check(!Access::Commit(protectedOwner) && commits == 0 && closes == 1);
            continue;
        }
        if (stage == 4) // ordinary mutation blocked during protected path
        {
            auto prior = statementCloses;
            check(!protectedOwner.ExecuteMutation("unused fixture", {}));
            check(statementCloses == prior && !protectedOwner.Current() && closes == 1);
            check(!Access::Commit(protectedOwner) && commits == 0);
            continue;
        }
        if (stage == 5) // repeated lock rejected
        {
            auto prior = authorityCalls;
            check(!Access::Complete(protectedOwner) && authorityCalls == prior);
            check(!Access::Commit(protectedOwner) && commits == 0 && closes == 1);
            continue;
        }
        callValue = stage == 6 ? 2 : 1;
        auto prior = authorityCalls;
        auto mutation = Access::Complete(protectedOwner, true);
        if (stage == 6)
        {
            check(!mutation && authorityCalls == prior);
            check(!Access::Commit(protectedOwner) && commits == 0 && closes == 1);
            continue;
        }
        check(mutation == 1);
        if (stage == 7) ++event;
        if (stage == 10) commitError = true;
        if (stage == 11) commitLeavesTransaction = true;
        if (stage == 12) // ordinary commit remains blocked even after final response
        {
            check(!protectedOwner.Commit() && commits == 0 && closes == 1);
            continue;
        }
        auto committed = Access::Commit(protectedOwner, stage != 8, stage == 9);
        check(!committed); // all remaining stages refuse
        check(commits == (stage == 10 || stage == 11 ? 1u : 0u));
        check(!protectedOwner.Current() && closes == 1);
        auto attempted = commits;
        check(!Access::Commit(protectedOwner) && commits == attempted && closes == 1);
    }
    reset(Scenario::Good);
    Owner successful{Owner::Connection(&db)};
    check(successful.BeginRestartRecovery(10));
    check(Access::Capture(successful));
    check(Access::Complete(successful) == 55);
    callValue = 1;
    check(Access::Complete(successful, true) == 1);
    check(Access::Commit(successful) && commits == 1 && closes == 1);
    check(!Access::Commit(successful) && commits == 1 && closes == 1);
    // A refused preflight must not create or execute a statement for a CALL.
    for (unsigned fault = 0; fault < 8; ++fault)
    {
        reset(Scenario::Good);
        Owner guarded{Owner::Connection(&db)};
        check(guarded.BeginRestartRecovery(10));
        if (fault != 0) check(Access::Capture(guarded));
        if (fault == 1) ++event;
        if (fault == 2) ++thread;
        if (fault == 5) check(Access::Preflight(guarded));
        if (fault == 6) check(Access::Complete(guarded) == 55);
        if (fault == 7) // a response without preflight is never accepted
        {
            check(!Access::Complete(guarded, false, false));
        }
        else
        {
            check(!Access::Preflight(guarded, fault == 6 ? false : fault == 4,
                fault != 3, false));
        }
        check(!guarded.Current() && !live && closes == 1 && commits == 0);
        check(!Access::Commit(guarded) && commits == 0);
    }
    {
        reset(Scenario::Good);
        Owner guarded{Owner::Connection(&db)};
        check(guarded.BeginRestartRecovery(10) && Access::Capture(guarded));
        check(!Access::Preflight(guarded, false, true, true));
        check(!guarded.Current() && closes == 1 && commits == 0 && !live);
    }
    for (unsigned fault = 0; fault < 10; ++fault)
    {
        reset(Scenario::Good);
        Owner executor{Owner::Connection(&db)};
        check(executor.BeginRestartRecovery(10));
        if (fault == 9)
        {
            check(!Access::Capture(executor, 0));
            check(closes == 1 && !executor.Current() && callPrepares == 0);
            continue;
        }
        check(Access::Capture(executor));
        executorFault = fault;
        if (fault == 8) callValue = 56;
        auto lock = Access::ExecuteMarker(executor, fault == 7, fault != 5, fault != 6);
        if (fault == 0)
        {
            check(lock == 55 && lastCall == "CALL pb59_lock_restart_marker(?)");
            callValue = 1;
            check(Access::ExecuteMarker(executor, true) == 1);
            check(lastCall == "CALL pb59_record_restart_marker(?)");
            check(callPrepares == 2 && callExecutes == 2);
            check(Access::Commit(executor) && commits == 1 && closes == 1);
        }
        else
        {
            check(!lock && !executor.Current() && !live && closes == 1 && commits == 0);
            check(callPrepares == (fault <= 4 || fault == 8 ? 1u : 0u));
            check(callExecutes == (fault == 4 || fault == 8 ? 1u : 0u));
            check(!Access::Commit(executor) && commits == 0);
        }
    }
    for (unsigned mode = 0; mode < 4; ++mode)
    {
        reset(Scenario::Good);
        Owner owner{Owner::Connection(&db)};
        check(owner.BeginRestartRecovery(10) && Access::Capture(owner));
        if (mode == 2) // No fixed lock execution, even if lower-level phase advanced.
            check(Access::Complete(owner) == 55);
        else
        {
            check(Access::ExecuteMarker(owner, false, true, true, false, mode == 3) == 55);
            check(lastPermit.front() == 9 && lastPermit.back() == 0);
        }
        auto priorPrepares = callPrepares, priorExecutes = callExecutes;
        callValue = 1;
        auto result = Access::ExecuteMarker(owner, true, mode != 1, true, mode == 0, mode == 3);
        if (mode == 3)
        {
            check(result == 1 && lastPermit.front() == 9 && lastPermit.back() == 1);
            check(callPrepares == priorPrepares + 1 && callExecutes == priorExecutes + 1);
            check(Access::Commit(owner) && commits == 1 && closes == 1);
        }
        else
        {
            check(!result && !owner.Current() && closes == 1 && commits == 0);
            check(callPrepares == priorPrepares && callExecutes == priorExecutes);
            check(!Access::Commit(owner) && commits == 0);
        }
    }
    for (unsigned fault = 0; fault < 6; ++fault)
    {
        reset(Scenario::Good);
        Owner owner{Owner::Connection(&db)};
        check(owner.BeginRestartRecovery(10) && Access::Capture(owner));
        check(Access::ExecuteMarker(owner) == 55);
        callValue = 1;
        check(Access::ExecuteMarker(owner, true) == 1);
        postCommitFault = fault;
        commitError = fault == 4;
        commitLeavesTransaction = fault == 5;
        check(Access::Commit(owner) == (fault == 0));
        check(postCommitReads == (fault < 4 ? 1u : 0u));
        check(commits == 1 && closes == 1 && !owner.Current() && !live);
        check(!Access::Commit(owner) && commits == 1 && closes == 1);
    }
    for (unsigned stage = 0; stage < 11; ++stage)
    {
        reset(Scenario::Good);
        Owner owner{Owner::Connection(&db)};
        check(owner.BeginRestartRecovery(10));
        if (stage != 0) check(Access::Capture(owner));
        if (stage == 1)
        {
            auto initial = Access::Handoff(owner);
            check(initial && initial->connection == 10 && initial->thread == 7 && initial->event == 42 &&
                initial->generation == 55 && !initial->reservation);
            check(Access::ExecuteMarker(owner) == 55);
            auto final = Access::Handoff(owner, true);
            check(final && final->connection == initial->connection && final->thread == initial->thread &&
                final->event == initial->event && final->generation == initial->generation);
            check(final->reservation && *final->reservation == lastPermit && !initial->reservation);
            check(callExecutes == 1 && commits == 0 && owner.Current());
            callValue = 1;
            check(Access::ExecuteMarker(owner, true) == 1);
            check(Access::Commit(owner) && commits == 1 && closes == 1);
            continue;
        }
        if (stage == 2) check(Access::Preflight(owner));
        if (stage == 3) ++event;
        if (stage == 4) ++thread;
        if (stage == 5) scenario = Scenario::MissingEvent;
        if (stage == 6) check(Access::Complete(owner) == 55); // No fixed lock token.
        if (stage == 7 || stage == 8 || stage == 10) check(Access::ExecuteMarker(owner) == 55);
        if (stage == 8) { callValue = 1; check(Access::ExecuteMarker(owner, true) == 1); }
        if (stage == 10) owner.Close();
        auto const prior = callExecutes;
        check(!Access::Handoff(owner, stage == 6 || stage == 8 || stage == 9 || stage == 10));
        check(!owner.Current() && closes == 1 && callExecutes == prior && commits == 0 && !live);
        check(!Access::Handoff(owner) && closes == 1);
        check(!Access::Commit(owner) && commits == 0);
    }
    // A synthetic acknowledgement is not an actual issuer. Verify only the
    // native sequencing and exact receipt binding, before any final CALL.
    for (unsigned fault = 0; fault < 13; ++fault)
    {
        reset(Scenario::Good);
        Owner owner{Owner::Connection(&db)};
        check(owner.BeginRestartRecovery(10) && Access::Capture(owner));
        check(Access::ExecuteMarker(owner) == 55);
        auto const prepares = callPrepares, executes = callExecutes;
        callValue = 1;
        if (fault == 11)
            check(!Access::ExecuteMarker(owner, true, true, true, false, false, false));
        else if (fault == 12)
        {
            check(Access::Acknowledge(owner));
            check(!Access::Acknowledge(owner));
        }
        else if (fault == 0)
        {
            check(Access::Acknowledge(owner));
            check(Access::ExecuteMarker(owner, true, true, true, false, false, false) == 1);
            check(Access::Commit(owner) && commits == 1 && closes == 1);
            continue;
        }
        else if (fault == 10)
        {
            check(Access::Acknowledge(owner, fault));
            check(!Access::ExecuteMarker(owner, true, true, true, false, false, false));
        }
        else
            check(!Access::Acknowledge(owner, fault));
        check(callPrepares == prepares && callExecutes == executes && commits == 0);
        check(!owner.Current() && closes == 1 && !live);
        check(!Access::Acknowledge(owner));
        check(!Access::Commit(owner) && commits == 0 && closes == 1);
    }
    std::cout << checks << " native owner assertions passed (78 scripted scenarios)\n";
}
