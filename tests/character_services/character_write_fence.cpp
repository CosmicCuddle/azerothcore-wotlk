// CSA-CLA-001 standalone tests for the per-character write fence.
// No database, no worldserver. Exercises classification (prepared and
// raw read-only text), the verified load lifecycle, the preparation epoch,
// Hold-first authorised steps, sticky quarantine, raw-write taint, and
// publication/Begin and admission races.
#include "../../src/server/database/Database/CharacterWriteFence.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

using namespace Acore::CharacterWriteOrdering::Fence;

namespace
{
    constexpr Guid G = 42;
    constexpr Guid H = 43;
    constexpr OperationId Op = 9001;

    Element Keyed(Guid guid) { return {ElementKind::Keyed, guid}; }
    Element Raw() { return {ElementKind::Raw, 0}; }
    Element Plain() { return {ElementKind::Unprotected, 0}; }

    void Classification()
    {
        std::vector<ProtectedStatement> table{{10, 0}, {11, LastParameter}, {12, 1}, {13, -2}, {14, 0, 1}};
        using P = std::vector<std::optional<std::uint64_t>>;
        assert(ClassifyPrepared(table, 99, P{1}).kind == ElementKind::Unprotected);
        auto first = ClassifyPrepared(table, 10, P{G, 5});
        assert(first.kind == ElementKind::Keyed && first.guid == G);
        auto last = ClassifyPrepared(table, 11, P{std::nullopt, 7, G});
        assert(last.kind == ElementKind::Keyed && last.guid == G);
        auto second = ClassifyPrepared(table, 12, P{100, H});
        assert(second.kind == ElementKind::Keyed && second.guid == H);
        assert(ClassifyPrepared(table, 10, P{}).kind == ElementKind::Malformed);
        assert(ClassifyPrepared(table, 12, P{G}).kind == ElementKind::Malformed);           // missing
        assert(ClassifyPrepared(table, 10, P{0}).kind == ElementKind::Malformed);           // zero GUID
        assert(ClassifyPrepared(table, 10, P{std::nullopt}).kind == ElementKind::Malformed);// non-integral
        assert(ClassifyPrepared(table, 10, P{0x1'0000'0000ull}).kind == ElementKind::Malformed);
        assert(ClassifyPrepared(table, 13, P{G}).kind == ElementKind::Malformed);           // bad table row
        assert(ClassifyPrepared(table, 14, P{G, 66001}).kind == ElementKind::Keyed);
        assert(ClassifyPrepared(table, 14, P{G, 66018}).kind == ElementKind::Keyed);
        assert(ClassifyPrepared(table, 14, P{G, 66000}).kind == ElementKind::Unprotected);
        assert(ClassifyPrepared(table, 14, P{G, 66019}).kind == ElementKind::Unprotected);
        assert(ClassifyPrepared(table, 14, P{G, 10259}).kind == ElementKind::Unprotected);
        assert(ClassifyPrepared(table, 14, P{G, std::nullopt}).kind == ElementKind::Malformed);
        assert(ClassifyPrepared(table, 14, P{G}).kind == ElementKind::Malformed);
    }

    // Admit and release once, as a logged-in buyer does before a controlled
    // relog purchase; returns the retired token.
    Token Cycle(Registry& r, Guid guid)
    {
        auto a = r.AdmitLoad(guid);
        assert(a.Allowed());
        assert(r.ReleaseLoad(a.token) == ReleaseResult::Released);
        return a.token;
    }

    void Settle(Registry& r, Guid guid, OperationId op)
    {
        for (auto step : {Step::Hold, Step::SettleDebit})
        {
            assert(r.AuthorizeStep(guid, op, step) == StepAuthorization::Authorized);
            r.RecordStep(guid, op, step, StepOutcome::VerifiedCommit);
        }
    }

    // Successor admission after a verified settle: verified hold release.
    Token ReleaseAdmit(Registry& r, Guid guid, OperationId op)
    {
        assert(r.AdmitLoad(guid).result == AdmitResult::HoldRetained);
        assert(r.PendingRelease(guid) == op);
        assert(r.AuthorizeRelease(guid, op) == StepAuthorization::Authorized);
        auto a = r.RecordReleaseAndAdmit(guid, op, StepOutcome::VerifiedCommit);
        assert(a.result == AdmitResult::SuccessorAdmitted && a.Allowed());
        assert(!r.PendingRelease(guid));
        return a.token;
    }

    void ReadOnlySqlClassifier()
    {
        for (char const* yes : {"SELECT 1", "select guid FROM characters", "  (SELECT 1)", "/* c */ SELECT 1",
                 "-- c\nSELECT 1", "# c\nSHOW TABLES", "SELECT", "Show warnings", "\t\nSELECT\n1"})
            assert(IsPlainlyReadOnlySql(yes));
        for (char const* no : {"", "   ", "UPDATE characters SET money=0", "DELETE FROM characters",
                 "INSERT INTO x VALUES (1)", "REPLACE INTO x VALUES (1)", "SELECTX", "SELECT_1",
                 "/*!50000 UPDATE characters SET money=0*/", "/*+ hint */ SELECT 1", "/* open",
                 "-- no newline", "--x\nSELECT 1", "WITH t AS (SELECT 1) UPDATE x SET y=1",
                 "EXPLAIN ANALYZE DELETE FROM x", "DESCRIBE x", "SET @a=1", "CALL p()", "DO SLEEP(1)",
                 "LOCK TABLES x WRITE", "TRUNCATE x"})
            assert(!IsPlainlyReadOnlySql(no));
    }

    void UnmanagedLegacy()
    {
        Registry r;
        // No record: legacy behaviour, nothing is refused or counted.
        assert(r.CheckPublication({Keyed(G), Raw(), Plain()}, {}).allowed);
        assert(!r.BlocksAdmission(G) && !r.RawSensitive());
        assert(r.Describe().rawWritesUncovered == 0);
        assert(!r.CheckPublication({Element{}}, {}).allowed); // malformed is never published
        assert(!r.IsQuarantined(G));
        // An admitted, never-purchased character is tracked, not enforced.
        auto a = r.AdmitLoad(G);
        assert(a.result == AdmitResult::Admitted && a.token.epoch == 1);
        assert(r.CheckPublication({Keyed(G)}, {}).allowed);
    }

    void ExplicitPreparationBeforeFirstPurchase()
    {
        Registry r;
        auto first=r.AdmitLoad(G);
        assert(first.Allowed());
        auto prepared=Keyed(G);
        prepared.preparedToken=first.token;
        assert(r.CheckPublication({prepared},{}).allowed);
        assert(r.ReleaseLoad(first.token)==ReleaseResult::Released);
        auto successor=r.AdmitLoad(G);
        assert(successor.Allowed());
        // An explicit old statement must not borrow the new lease.
        assert(!r.CheckPublication({prepared,Keyed(G)},{successor.token}).allowed);
        assert(r.IsQuarantined(G) && r.BlocksAdmission(G));
        assert(r.ReleaseLoad(successor.token)==ReleaseResult::Released);
        assert(r.BeginProtection(G,Op)==BeginResult::Quarantined);
        Registry offline;
        auto retired=Cycle(offline,H);
        auto stale=Keyed(H);
        stale.preparedToken=retired;
        assert(!offline.CheckPublication({stale},{}).allowed);
        assert(offline.IsQuarantined(H));
        Registry missing;
        auto forged=Keyed(G);
        forged.preparedToken=Token{G,1};
        assert(!missing.CheckPublication({forged},{}).allowed);
        assert(missing.BlocksAdmission(G));
    }

    void AdmissionLifecycle()
    {
        Registry r;
        assert(r.AdmitLoad(0).result == AdmitResult::Invalid);
        assert(r.BeginProtection(G, Op) == BeginResult::NotAdmitted);  // detachment unproven
        auto first = r.AdmitLoad(G);
        assert(first.result == AdmitResult::Admitted);
        assert(r.AdmitLoad(G).result == AdmitResult::AlreadyAttached); // no reacquisition
        assert(r.BeginProtection(G, Op) == BeginResult::Attached);
        assert(r.ReleaseLoad({G, first.token.epoch + 1}) == ReleaseResult::Stale);
        assert(r.ReleaseLoad(first.token) == ReleaseResult::Released);
        assert(r.ReleaseLoad(first.token) == ReleaseResult::Stale);
        assert(r.ReleaseLoad({H, 1}) == ReleaseResult::Stale);
        auto second = r.AdmitLoad(G);
        assert(second.Allowed() && second.token.epoch > first.token.epoch);
        assert(r.ReleaseLoad(second.token) == ReleaseResult::Released);
        assert(r.BeginProtection(0, Op) == BeginResult::Invalid);
        assert(r.BeginProtection(G, 0) == BeginResult::Invalid);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(r.BeginProtection(G, Op + 1) == BeginResult::AlreadyProtected);
        assert(r.AdmitLoad(G).result == AdmitResult::Protected);
        assert(r.BlocksAdmission(G) && r.RawSensitive() && !r.BlocksAdmission(H));
        auto d = r.Describe();
        assert(d.refusedAdmissions == 2 && d.staleReleases == 3);
    }

    // DEV-01 correction (3): a token from an earlier login is stale after
    // the next logout/relog, for a managed character.
    void StaleTokenAfterLogoutRelog()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        Settle(r, G, Op);
        assert(r.EndProtection(G, Op) == EndResult::Ended);
        auto successor = ReleaseAdmit(r, G, Op);
        assert(r.CheckPublication({Keyed(G)}, {successor}).allowed);
        assert(r.ReleaseLoad(successor) == ReleaseResult::Released);
        // Offline: no token is current, so even the last owner's is refused.
        assert(!r.CheckPublication({Keyed(G)}, {successor}).allowed);
        assert(r.IsQuarantined(G) && r.Reason(G) == QuarantineReason::RefusedWrite);

        Registry s;
        Cycle(s, G);
        assert(s.BeginProtection(G, Op) == BeginResult::Protected);
        Settle(s, G, Op);
        assert(s.EndProtection(G, Op) == EndResult::Ended);
        auto login1 = ReleaseAdmit(s, G, Op);
        assert(s.ReleaseLoad(login1) == ReleaseResult::Released);
        auto login2 = s.AdmitLoad(G);
        assert(login2.result == AdmitResult::Admitted && login2.token.epoch > login1.epoch);
        assert(s.CheckPublication({Keyed(G)}, {login2.token}).allowed);
        auto late = s.CheckPublication({Keyed(G)}, {login1}); // producer of login 1
        assert(!late.allowed && s.IsQuarantined(G));
    }

    void StalePreparedWriteRefused()
    {
        Registry r;
        auto stale = Cycle(r, G);                   // producer read state in the old login
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto p = r.CheckPublication({Keyed(G)}, {stale});
        assert(!p.allowed && p.refusedKeyed == 1);
        assert(r.IsQuarantined(G));                 // that character's write was lost
        assert(r.Describe().refusedKeyedWrites == 1);
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::Quarantined);
        assert(r.EndProtection(G, Op) == EndResult::EndedQuarantined); // nothing durable to resolve
        assert(r.BlocksAdmission(G) && r.AdmitLoad(G).result == AdmitResult::Quarantined);
        assert(r.BeginProtection(G, Op + 1) == BeginResult::Quarantined);
    }

    void UntaggedAndAdditiveRefusedWhileProtected()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        // Additive money is a keyed protected statement: no exemption.
        assert(!r.CheckPublication({Keyed(G)}, {}).allowed);
        assert(r.IsQuarantined(G));
    }

    void MixedTransactionRefusedWhole()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto p = r.CheckPublication({Keyed(H), Plain(), Raw(), Keyed(G)}, {});
        assert(!p.allowed && p.refusedKeyed == 1);
        assert(p.tainted == 0);                    // nothing published: no raw effect
        assert(r.IsQuarantined(G));
        assert(!r.IsQuarantined(H) && !r.BlocksAdmission(H)); // H was never managed
    }

    void HoldSequenceAndSuccessor()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        for (auto step : {Step::Reserve, Step::SettleDebit, Step::Cancel})
            assert(r.AuthorizeStep(G, Op, step) == StepAuthorization::OutOfSequence); // Hold first
        assert(r.AuthorizeStep(G, Op + 1, Step::Hold) == StepAuthorization::WrongOperation);
        assert(r.AuthorizeStep(H, Op, Step::Hold) == StepAuthorization::NotProtected);
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::Authorized);
        r.RecordStep(G, Op, Step::Hold, StepOutcome::VerifiedCommit);
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::OutOfSequence);
        assert(r.EndProtection(G, Op + 1) == EndResult::WrongOperation);
        assert(r.EndProtection(G, Op) == EndResult::HoldUnresolved);
        assert(r.Describe().unresolvedHolds == 1);
        assert(r.AuthorizeStep(G, Op, Step::Reserve) == StepAuthorization::Authorized);
        r.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
        assert(r.AuthorizeStep(G, Op, Step::Reserve) == StepAuthorization::OutOfSequence);
        assert(r.AuthorizeStep(G, Op, Step::SettleDebit) == StepAuthorization::Authorized);
        r.RecordStep(G, Op, Step::SettleDebit, StepOutcome::VerifiedCommit);
        assert(r.AuthorizeStep(G, Op, Step::Cancel) == StepAuthorization::Terminal);
        assert(r.AuthorizeStep(G, Op, Step::ReleaseHold) == StepAuthorization::Terminal);
        assert(r.AuthorizeRelease(G, Op) == StepAuthorization::NotProtected); // still Protected
        assert(r.EndProtection(G, Op) == EndResult::Ended);
        assert(r.Describe().retainedHolds == 1);
        // Not released by time or absence: AwaitingSuccessor keeps the old
        // owner's producers stale and raw SQL sensitive until admission.
        assert(!r.BlocksAdmission(G) && r.RawSensitive());
        assert(r.BeginProtection(G, Op + 1) == BeginResult::AwaitingSuccessor);
        assert(r.AuthorizeRelease(G, Op + 1) == StepAuthorization::WrongOperation);
        assert(r.AuthorizeRelease(H, Op) == StepAuthorization::NotProtected);
        // A rejected release precondition keeps the hold and admits nobody.
        assert(r.RecordReleaseAndAdmit(G, Op, StepOutcome::PreconditionRejected).result == AdmitResult::HoldRetained);
        assert(r.PendingRelease(G) == Op);
        Token successor = ReleaseAdmit(r, G, Op);
        assert(successor.epoch > 0 && r.Describe().retainedHolds == 0);
        assert(!r.RawSensitive());
        assert(r.CheckPublication({Keyed(G)}, {successor}).allowed);
        // After admission raw SQL is allowed but reported uncovered.
        auto raw = r.CheckPublication({Raw()}, {});
        assert(raw.allowed && !raw.tainted && !raw.quarantined);
        assert(r.Describe().rawWritesUncovered == 1 && !r.IsQuarantined(G));
    }

    // DEV-01 correction (1): a refused keyed write during a committed
    // reservation must not release purchase protection.
    void ReserveThenRefusedKeyedWriteKeepsProtection()
    {
        Registry r;
        auto stale = Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op, Step::Hold, StepOutcome::VerifiedCommit);
        r.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
        assert(!r.CheckPublication({Keyed(G)}, {stale}).allowed);
        assert(r.Reason(G) == QuarantineReason::RefusedWrite);
        // Protection is unchanged by the quarantine reason.
        assert(r.RawSensitive() && r.BlocksAdmission(G));
        assert(r.Describe().unresolvedHolds == 1 && r.Describe().protectedGuids == 1);
        assert(r.EndProtection(G, Op) == EndResult::HoldUnresolved);
        assert(r.AuthorizeStep(G, Op, Step::SettleDebit) == StepAuthorization::Quarantined);
        // A raw write now is still recorded against the unresolved purchase.
        auto raw = r.CheckPublication({Raw()}, {});
        assert(raw.allowed && raw.tainted == 1);
        assert(r.Describe().rawWritesWhileUnresolved == 1 && r.Describe().rawWritesUncovered == 0);
        assert(r.RawSensitive() && r.EndProtection(G, Op) == EndResult::HoldUnresolved);
        // Cancel may resolve it with no effect, but the hold row is kept and
        // its release is refused: the durable guard survives any restart.
        assert(r.AuthorizeStep(G, Op, Step::Cancel) == StepAuthorization::Authorized);
        r.RecordStep(G, Op, Step::Cancel, StepOutcome::VerifiedCommit);
        assert(r.EndProtection(G, Op) == EndResult::EndedQuarantined);
        assert(r.PendingRelease(G) == Op && r.AuthorizeRelease(G, Op) == StepAuthorization::Quarantined);
        assert(r.BlocksAdmission(G) && r.AdmitLoad(G).result == AdmitResult::Quarantined);
    }

    // DEV-01 correction (2): raw SQL is never refused; it fails the
    // purchase closed instead.
    void RawTaintBeforeDebitFailsClosed()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto early = r.CheckPublication({Plain(), Raw()}, {});
        assert(early.allowed && early.tainted == 1 && !early.quarantined);
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::Tainted);
        assert(r.EndProtection(G, Op) == EndResult::Ended); // nothing durable, nothing moved
        assert(!r.IsQuarantined(G));

        Registry s;
        Cycle(s, G);
        assert(s.BeginProtection(G, Op) == BeginResult::Protected);
        s.RecordStep(G, Op, Step::Hold, StepOutcome::VerifiedCommit);
        assert(s.CheckPublication({Raw()}, {}).tainted == 1);
        assert(s.AuthorizeStep(G, Op, Step::Reserve) == StepAuthorization::Tainted);
        assert(s.AuthorizeStep(G, Op, Step::SettleDebit) == StepAuthorization::Tainted);
        assert(s.EndProtection(G, Op) == EndResult::HoldUnresolved);
        assert(s.AuthorizeStep(G, Op, Step::Cancel) == StepAuthorization::Authorized);
        s.RecordStep(G, Op, Step::Cancel, StepOutcome::VerifiedCommit);
        assert(s.EndProtection(G, Op) == EndResult::Ended);
        // A clean (merely tainted, never debited) cancel keeps the hold
        // until the successor's verified release, which is allowed.
        ReleaseAdmit(s, G, Op);
        // Another character's purchase is unaffected by G's state.
        assert(!s.BlocksAdmission(H));
    }

    void RawAfterDebitQuarantines()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        Settle(r, G, Op);
        auto p = r.CheckPublication({Raw()}, {});
        assert(p.allowed && p.quarantined == 1);
        assert(r.Reason(G) == QuarantineReason::RawAfterDebit);
        assert(r.EndProtection(G, Op) == EndResult::EndedQuarantined);
        assert(r.AdmitLoad(G).result == AdmitResult::Quarantined);
        // The settled hold row is never released while quarantined.
        assert(r.AuthorizeRelease(G, Op) == StepAuthorization::Quarantined && r.PendingRelease(G) == Op);

        Registry s; // raw SQL in the AwaitingSuccessor window
        Cycle(s, G);
        assert(s.BeginProtection(G, Op) == BeginResult::Protected);
        Settle(s, G, Op);
        assert(s.EndProtection(G, Op) == EndResult::Ended);
        assert(s.CheckPublication({Raw()}, {}).quarantined == 1);
        assert(s.BlocksAdmission(G) && s.AdmitLoad(G).result == AdmitResult::Quarantined);
        assert(s.AuthorizeRelease(G, Op) == StepAuthorization::Quarantined);

        Registry c; // cancelled: nothing debited, raw SQL is harmless
        Cycle(c, G);
        assert(c.BeginProtection(G, Op) == BeginResult::Protected);
        c.RecordStep(G, Op, Step::Hold, StepOutcome::VerifiedCommit);
        c.RecordStep(G, Op, Step::Cancel, StepOutcome::VerifiedCommit);
        auto q = c.CheckPublication({Raw()}, {});
        assert(q.allowed && !q.tainted && !q.quarantined);
        assert(c.EndProtection(G, Op) == EndResult::Ended && !c.IsQuarantined(G));
    }

    void PreconditionRejectedHoldCanEnd()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op, Step::Hold, StepOutcome::PreconditionRejected);
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::Authorized && !r.IsQuarantined(G));
        assert(r.EndProtection(G, Op) == EndResult::Ended);
    }

    // DEV-01 correction (4), in-process half: uncertainty is never cleared
    // or inferred. (Durability across restart is the verified hold row,
    // exercised by the database harness.)
    void UncertainStepsQuarantine()
    {
        for (auto step : {Step::Hold, Step::Reserve, Step::SettleDebit, Step::Cancel})
        {
            Registry r;
            Cycle(r, G);
            assert(r.BeginProtection(G, Op) == BeginResult::Protected);
            if (step != Step::Hold)
                r.RecordStep(G, Op, Step::Hold, StepOutcome::VerifiedCommit);
            r.RecordStep(G, Op, step, StepOutcome::Uncertain);
            assert(r.IsQuarantined(G) && r.BlocksAdmission(G) && r.RawSensitive());
            for (auto s : {Step::Hold, Step::Reserve, Step::SettleDebit, Step::Cancel})
                assert(r.AuthorizeStep(G, Op, s) == StepAuthorization::Uncertain);
            assert(r.EndProtection(G, Op) == EndResult::UncertainOutcome);
            assert(r.AdmitLoad(G).result == AdmitResult::Quarantined);
            assert(r.BeginProtection(G, Op + 1) == BeginResult::Quarantined);
            assert(r.Describe().uncertainSteps == 1 && r.Describe().quarantined == 1);
            // A late outcome report cannot lift it.
            r.RecordStep(G, Op, step, StepOutcome::VerifiedCommit);
            assert(r.IsQuarantined(G) && r.EndProtection(G, Op) == EndResult::UncertainOutcome);
        }
    }

    void UncertainReleaseQuarantines()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        Settle(r, G, Op);
        assert(r.EndProtection(G, Op) == EndResult::Ended);
        auto a = r.RecordReleaseAndAdmit(G, Op, StepOutcome::Uncertain);
        assert(a.result == AdmitResult::Quarantined && !a.Allowed());
        assert(r.AuthorizeRelease(G, Op) == StepAuthorization::Uncertain);
        assert(r.AdmitLoad(G).result == AdmitResult::Quarantined && r.BlocksAdmission(G));
        // A late report cannot lift the uncertainty.
        assert(r.RecordReleaseAndAdmit(G, Op, StepOutcome::VerifiedCommit).result == AdmitResult::Quarantined);
        assert(r.IsQuarantined(G) && r.BlocksAdmission(G) && r.PendingRelease(G) == Op);
    }

    void RecordIgnoredForWrongOperation()
    {
        Registry r;
        Cycle(r, G);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op + 1, Step::Hold, StepOutcome::Uncertain);
        r.RecordStep(H, Op, Step::Hold, StepOutcome::Uncertain);
        assert(!r.IsQuarantined(G) && !r.IsQuarantined(H));
        assert(r.AuthorizeStep(G, Op, Step::Hold) == StepAuthorization::Authorized);
    }

    void DiagnosticsAreCounts()
    {
        Registry r;
        Cycle(r, G);
        Cycle(r, H);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(r.BeginProtection(H, Op + 1) == BeginResult::Protected);
        assert(r.EndProtection(H, Op + 1) == EndResult::Ended);
        assert(r.AdmitLoad(7).Allowed());
        auto d = r.Describe();
        assert(d.protectedGuids == 1 && d.awaitingSuccessor == 1 && d.attached == 1 && d.quarantined == 0);
        assert(d.protectedStatementSetVersion == ProtectedStatementSetVersion);
    }

    // Every publication that starts after BeginProtection returns must see
    // the new epoch; a producer holding a pre-Begin token is never admitted.
    void PublicationRaceWithBegin()
    {
        for (int round = 0; round < 50; ++round)
        {
            Registry r;
            auto token = Cycle(r, G);
            std::atomic<bool> begun{false}, stop{false};
            std::atomic<int> admittedAfterBegin{0};
            std::vector<std::thread> producers;
            for (int i = 0; i < 4; ++i)
                producers.emplace_back([&]
                {
                    while (!stop.load())
                    {
                        bool afterBegin = begun.load();
                        if (r.CheckPublication({Keyed(G)}, {token}).allowed && afterBegin)
                            ++admittedAfterBegin;
                    }
                });
            std::this_thread::yield();
            assert(r.BeginProtection(G, Op) == BeginResult::Protected);
            begun.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            stop.store(true);
            for (auto& t : producers)
                t.join();
            assert(admittedAfterBegin.load() == 0);
        }
    }

    // A valid current token must not borrow the native ordered lane.
    void NativeExclusiveOwnership()
    {
        Registry r;
        auto a=r.AdmitLoad(G);
        auto other=r.AdmitLoad(H);
        assert(a.Allowed() && other.Allowed());
        assert(!r.RawSensitive());
        assert(!r.BeginNativeOwnership({G,a.token.epoch+1}));
        assert(r.BeginNativeOwnership(a.token));
        assert(!r.BeginNativeOwnership(a.token));
        assert(r.BlocksAdmission(G));
        assert(r.RawSensitive()); // legacy synchronous raw writer must defer
        assert(r.ReleaseLoad(a.token)==ReleaseResult::Stale);
        assert(r.OwnsLoad(a.token));
        assert(r.CheckPublication({Keyed(G)}, {a.token},a.token).allowed);
        assert(r.CheckPublication({Keyed(H)}, {other.token}).allowed);
        assert(r.CheckPublication({Plain()}, {}).allowed);
        assert(!r.EndNativeOwnership({G,a.token.epoch+1}));
        assert(r.EndNativeOwnership(a.token));
        assert(!r.EndNativeOwnership(a.token));
        assert(!r.OwnsLoad(a.token));
        assert(!r.RawSensitive()); // sticky classification alone is not an active owner
        auto next=r.AdmitLoad(G);
        assert(next.Allowed() && next.token.epoch!=a.token.epoch);
        assert(r.CheckPublication({Keyed(G)}, {next.token}).allowed);
        assert(r.ReleaseLoad(next.token)==ReleaseResult::Released);

        Registry multiple;
        auto first=multiple.AdmitLoad(G);
        auto second=multiple.AdmitLoad(H);
        assert(first.Allowed() && second.Allowed());
        assert(multiple.BeginNativeOwnership(first.token) && multiple.BeginNativeOwnership(second.token));
        assert(multiple.RawSensitive());
        assert(multiple.EndNativeOwnership(first.token));
        assert(multiple.RawSensitive()); // cannot borrow another owner's retirement
        assert(multiple.EndNativeOwnership(second.token));
        assert(!multiple.RawSensitive());

        Registry retired;
        auto old=retired.AdmitLoad(G);
        assert(old.Allowed() && retired.BeginNativeOwnership(old.token));
        assert(retired.EndNativeOwnership(old.token));
        assert(!retired.CheckPublication({{ElementKind::Keyed,G,old.token}}, {old.token}).allowed);

        Registry untagged;
        auto previous=untagged.AdmitLoad(G);
        assert(previous.Allowed() && untagged.BeginNativeOwnership(previous.token));
        assert(untagged.EndNativeOwnership(previous.token));
        assert(!untagged.CheckPublication({Keyed(G)}, {}).allowed);

        for (int kind=0;kind<4;++kind)
        {
            Registry held;
            auto original=held.AdmitLoad(G);
            assert(original.Allowed() && held.BeginNativeOwnership(original.token));
            auto element=Keyed(G);
            if (kind==1) element.preparedToken=original.token;
            auto elements=std::vector<Element>{element};
            if (kind==2) elements.push_back(Keyed(H));
            auto owner=kind==3?std::optional<Token>{Token{G,original.token.epoch+1}}:std::nullopt;
            auto publication=held.CheckPublication(elements,kind==0?std::vector<Token>{}:std::vector<Token>{original.token},owner);
            assert(!publication.allowed && publication.refusedKeyed);
            assert(held.IsQuarantined(G));
            assert(held.RawSensitive()); // quarantine does not lift the native veto
            assert(!held.EndNativeOwnership(original.token));
            assert(held.ReleaseLoad(original.token)==ReleaseResult::Stale);
            assert(!held.CheckPublication({Keyed(G)},{original.token},original.token).allowed);
        }
    }

    // Concurrent admissions of one character: exactly one attachment.
    void AdmissionRace()
    {
        for (int round = 0; round < 50; ++round)
        {
            Registry r;
            std::atomic<int> admitted{0};
            std::vector<std::thread> loaders;
            for (int i = 0; i < 8; ++i)
                loaders.emplace_back([&] { if (r.AdmitLoad(G).Allowed()) ++admitted; });
            for (auto& t : loaders)
                t.join();
            assert(admitted.load() == 1 && r.Describe().refusedAdmissions == 7);
        }
    }
}

int main()
{
    Classification();
    ReadOnlySqlClassifier();
    UnmanagedLegacy();
    ExplicitPreparationBeforeFirstPurchase();
    AdmissionLifecycle();
    StaleTokenAfterLogoutRelog();
    StalePreparedWriteRefused();
    UntaggedAndAdditiveRefusedWhileProtected();
    MixedTransactionRefusedWhole();
    HoldSequenceAndSuccessor();
    ReserveThenRefusedKeyedWriteKeepsProtection();
    RawTaintBeforeDebitFailsClosed();
    RawAfterDebitQuarantines();
    PreconditionRejectedHoldCanEnd();
    UncertainStepsQuarantine();
    UncertainReleaseQuarantines();
    RecordIgnoredForWrongOperation();
    DiagnosticsAreCounts();
    PublicationRaceWithBegin();
    AdmissionRace();
    NativeExclusiveOwnership();
    std::puts("character_write_fence: all cases passed");
    return 0;
}
