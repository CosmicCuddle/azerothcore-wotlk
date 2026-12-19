// CSA-CLA-001 standalone tests for the per-character write fence.
// No database, no worldserver. Exercises classification, the
// preparation/ownership epoch, authorised purchase steps, refusal,
// quarantine, successor admission and a publication/Begin race.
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
        std::vector<ProtectedStatement> table{{10, 0}, {11, LastParameter}, {12, 1}, {13, -2}};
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
    }

    void UnmanagedLegacy()
    {
        Registry r;
        assert(r.CheckPublication({Keyed(G), Raw(), Plain()}, {}).allowed);
        auto token = r.AcquireToken(G);
        assert(token.result == AcquireResult::Unmanaged && token.token.epoch == 0 && token.Allowed());
        assert(!r.BlocksAdmission(G) && !r.RawBarrierActive());
        assert(r.Describe().rawWritesWhileManaged == 0);
        assert(!r.CheckPublication({Element{}}, {}).allowed); // malformed is never published
        assert(!r.IsQuarantined(G));
    }

    void BeginRules()
    {
        Registry r;
        assert(r.BeginProtection(0, Op) == BeginResult::Invalid);
        assert(r.BeginProtection(G, 0) == BeginResult::Invalid);
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(r.BeginProtection(G, Op + 1) == BeginResult::AlreadyProtected);
        assert(r.BlocksAdmission(G) && r.RawBarrierActive());
        assert(r.AcquireToken(G).result == AcquireResult::Protected);
        assert(!r.BlocksAdmission(H));
    }

    void StalePreparedWriteRefused()
    {
        Registry r;
        auto stale = r.AcquireToken(G).token;       // producer read state before Begin
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto p = r.CheckPublication({Keyed(G)}, {stale});
        assert(!p.allowed && p.refusedKeyed == 1);
        assert(r.IsQuarantined(G));                 // that character's write was lost
        assert(r.Describe().refusedKeyedWrites == 1);
        assert(!r.AuthorizesStep(G, Op, Step::Reserve));
        assert(r.EndProtection(G, Op) == EndResult::Quarantined);
        assert(r.BeginProtection(G, Op + 1) == BeginResult::Quarantined);
    }

    void UntaggedAndAdditiveRefusedWhileProtected()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        // Additive money is a keyed protected statement: no exemption.
        assert(!r.CheckPublication({Keyed(G)}, {}).allowed);
        assert(r.IsQuarantined(G));
    }

    void RawRefusedWhileUnresolvedWithoutQuarantine()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto p = r.CheckPublication({Plain(), Raw()}, {});
        assert(!p.allowed && p.refusedRaw == 1 && p.refusedKeyed == 0);
        assert(!r.IsQuarantined(G) && r.AuthorizesStep(G, Op, Step::Reserve));
        // An unprotected prepared write of another character is unaffected.
        assert(r.CheckPublication({Plain(), Keyed(H)}, {}).allowed);
        assert(r.Describe().refusedRawWrites == 1);
    }

    void MixedTransactionRefusedWhole()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        auto p = r.CheckPublication({Keyed(H), Plain(), Keyed(G)}, {});
        assert(!p.allowed && p.refusedKeyed == 1);
        assert(r.IsQuarantined(G));
        assert(!r.IsQuarantined(H) && !r.BlocksAdmission(H)); // H was never managed
    }

    void SettlementLifecycleAndSuccessor()
    {
        Registry r;
        auto preBegin = r.AcquireToken(G).token;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(!r.AuthorizesStep(G, Op, Step::SettleDebit));    // no reservation yet
        assert(!r.AuthorizesStep(G, Op, Step::Cancel));
        assert(!r.AuthorizesStep(G, Op + 1, Step::Reserve));    // wrong operation
        assert(r.AuthorizesStep(G, Op, Step::Reserve));
        r.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
        assert(!r.AuthorizesStep(G, Op, Step::Reserve));
        assert(r.EndProtection(G, Op + 1) == EndResult::WrongOperation);
        assert(r.EndProtection(G, Op) == EndResult::ReservationUnresolved);
        assert(r.AuthorizesStep(G, Op, Step::SettleDebit));
        r.RecordStep(G, Op, Step::SettleDebit, StepOutcome::VerifiedCommit);
        assert(!r.AuthorizesStep(G, Op, Step::SettleDebit) && !r.AuthorizesStep(G, Op, Step::Cancel));
        assert(r.EndProtection(G, Op) == EndResult::AwaitingSuccessor);
        // Not released by time or absence: still blocks load and raw SQL.
        assert(r.BlocksAdmission(G) && r.RawBarrierActive());
        assert(!r.CheckPublication({Keyed(G)}, {preBegin}).allowed); // old producer, pre-admission
        // Fresh registry state for the successor half (the line above quarantined G).
        Registry s;
        auto old = s.AcquireToken(G).token;
        assert(s.BeginProtection(G, Op) == BeginResult::Protected);
        s.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
        s.RecordStep(G, Op, Step::SettleDebit, StepOutcome::VerifiedCommit);
        assert(s.EndProtection(G, Op) == EndResult::AwaitingSuccessor);
        auto successor = s.AcquireToken(G);
        assert(successor.result == AcquireResult::SuccessorAdmitted && successor.Allowed());
        assert(successor.token.epoch > old.epoch);
        assert(!s.BlocksAdmission(G) && !s.RawBarrierActive());
        assert(s.CheckPublication({Keyed(G)}, {successor.token}).allowed);
        auto again = s.AcquireToken(G);
        assert(again.result == AcquireResult::Open && again.token.epoch == successor.token.epoch);
        // Raw writes are allowed again but counted as uncovered.
        assert(s.CheckPublication({Raw()}, {}).allowed);
        assert(s.Describe().rawWritesWhileManaged == 1);
        // An old producer publishing after successor admission is refused.
        auto late = s.CheckPublication({Keyed(G)}, {old});
        assert(!late.allowed && s.IsQuarantined(G));
        // Refused-write quarantine has a known DB outcome: no raw barrier.
        assert(!s.RawBarrierActive() && s.BlocksAdmission(G));
    }

    void UntaggedProducerAfterSuccessorRefused()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(r.EndProtection(G, Op) == EndResult::AwaitingSuccessor); // abandoned before reserve
        auto successor = r.AcquireToken(G);
        assert(successor.result == AcquireResult::SuccessorAdmitted);
        // A token for another character does not cover G.
        assert(!r.CheckPublication({Keyed(G)}, {{H, successor.token.epoch}}).allowed);
        assert(r.IsQuarantined(G));
        Registry u;
        assert(u.BeginProtection(G, Op) == BeginResult::Protected);
        assert(u.EndProtection(G, Op) == EndResult::AwaitingSuccessor);
        assert(u.AcquireToken(G).result == AcquireResult::SuccessorAdmitted);
        assert(!u.CheckPublication({Keyed(G)}, {}).allowed);           // untagged legacy save
        assert(u.IsQuarantined(G));
    }

    void CancelPath()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
        assert(r.AuthorizesStep(G, Op, Step::Cancel));
        r.RecordStep(G, Op, Step::Cancel, StepOutcome::PreconditionRejected);
        assert(r.EndProtection(G, Op) == EndResult::ReservationUnresolved);
        r.RecordStep(G, Op, Step::Cancel, StepOutcome::VerifiedCommit);
        assert(r.EndProtection(G, Op) == EndResult::AwaitingSuccessor);
    }

    void PreconditionRejectedReserveCanEnd()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op, Step::Reserve, StepOutcome::PreconditionRejected);
        assert(r.AuthorizesStep(G, Op, Step::Reserve) && !r.IsQuarantined(G));
        assert(r.EndProtection(G, Op) == EndResult::AwaitingSuccessor);
    }

    void UncertainReservationQuarantines()
    {
        for (auto step : {Step::Reserve, Step::SettleDebit, Step::Cancel})
        {
            Registry r;
            assert(r.BeginProtection(G, Op) == BeginResult::Protected);
            if (step != Step::Reserve)
                r.RecordStep(G, Op, Step::Reserve, StepOutcome::VerifiedCommit);
            r.RecordStep(G, Op, step, StepOutcome::Uncertain);
            // No assumption that a reservation row exists or not.
            assert(r.IsQuarantined(G) && r.BlocksAdmission(G));
            for (auto s : {Step::Reserve, Step::SettleDebit, Step::Cancel})
                assert(!r.AuthorizesStep(G, Op, s));
            assert(r.EndProtection(G, Op) == EndResult::Quarantined);
            assert(r.AcquireToken(G).result == AcquireResult::Quarantined);
            assert(r.BeginProtection(G, Op + 1) == BeginResult::Quarantined);
            assert(r.RawBarrierActive());               // DB outcome unknown
            assert(!r.CheckPublication({Raw()}, {}).allowed);
            assert(r.Describe().uncertainSteps == 1 && r.Describe().quarantined == 1);
            // A late outcome report cannot lift quarantine.
            r.RecordStep(G, Op, step, StepOutcome::VerifiedCommit);
            assert(r.IsQuarantined(G));
        }
    }

    void RecordIgnoredForWrongOperation()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        r.RecordStep(G, Op + 1, Step::Reserve, StepOutcome::Uncertain);
        r.RecordStep(H, Op, Step::Reserve, StepOutcome::Uncertain);
        assert(!r.IsQuarantined(G) && !r.IsQuarantined(H));
        assert(r.AuthorizesStep(G, Op, Step::Reserve));
    }

    void DiagnosticsAreCounts()
    {
        Registry r;
        assert(r.BeginProtection(G, Op) == BeginResult::Protected);
        assert(r.BeginProtection(H, Op + 1) == BeginResult::Protected);
        assert(r.EndProtection(H, Op + 1) == EndResult::AwaitingSuccessor);
        auto d = r.Describe();
        assert(d.protectedGuids == 1 && d.awaitingSuccessor == 1 && d.quarantined == 0);
        assert(d.protectedStatementSetVersion == ProtectedStatementSetVersion);
    }

    // Every publication that starts after BeginProtection returns must see
    // the new epoch; a producer holding a pre-Begin token is never admitted.
    void PublicationRaceWithBegin()
    {
        for (int round = 0; round < 50; ++round)
        {
            Registry r;
            auto token = r.AcquireToken(G).token;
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
}

int main()
{
    Classification();
    UnmanagedLegacy();
    BeginRules();
    StalePreparedWriteRefused();
    UntaggedAndAdditiveRefusedWhileProtected();
    RawRefusedWhileUnresolvedWithoutQuarantine();
    MixedTransactionRefusedWhole();
    SettlementLifecycleAndSuccessor();
    UntaggedProducerAfterSuccessorRefused();
    CancelPath();
    PreconditionRejectedReserveCanEnd();
    UncertainReservationQuarantines();
    RecordIgnoredForWrongOperation();
    DiagnosticsAreCounts();
    PublicationRaceWithBegin();
    std::puts("character_write_fence: all cases passed");
    return 0;
}
