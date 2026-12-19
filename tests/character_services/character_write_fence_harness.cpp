// CSA-CLA-001 disposable MySQL regression for the character write fence.
// Use only a fresh disposable ip_paid_harness and the least-privilege
// harness account; load character_write_fence_fixture.sql first.
// Usage: alt_character_write_fence_harness "127.0.0.1;PORT;harness;PASS;ip_paid_harness" [restart]
// Run once without "restart", then once with it in a NEW process.
#include "CharacterPurchaseAdmissionGuard.h"
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryCallback.h"
#include "QueryHolder.h"
#include "MySQLThreading.h"
#include "QueryResult.h"
#include <chrono>
#include <cstdio>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace
{
    namespace F = Acore::CharacterWriteOrdering::Fence;
    using Step = F::Step;
    using R = DatabaseWorkerPool<CharacterDatabaseConnection>::PurchaseStepResult;

    unsigned failures = 0;
    void Check(bool ok, char const* text)
    {
        std::printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
        if (!ok)
            ++failures;
    }

    bool SafeConnection(std::string const& connection)
    {
        std::istringstream in(connection);
        std::vector<std::string> fields;
        std::string field;
        while (std::getline(in, field, ';'))
            fields.push_back(field);
        return fields.size() == 5 && fields[0] == "127.0.0.1" && fields[2] == "harness" &&
            fields[4] == "ip_paid_harness";
    }

    uint32 Money(uint32 guid)
    {
        auto r = CharacterDatabase.Query("SELECT money FROM characters WHERE guid={}", guid);
        return r ? r->Fetch()[0].Get<uint32>() : 0xFFFFFFFFu;
    }

    uint8 Level(uint32 guid)
    {
        auto r = CharacterDatabase.Query("SELECT level FROM characters WHERE guid={}", guid);
        return r ? r->Fetch()[0].Get<uint8>() : 0;
    }

    bool Exists(std::string const& sql)
    {
        auto r = CharacterDatabase.Query(sql);
        return r && r->Fetch()[0].Get<uint64>() != 0;
    }

    bool HoldExists(uint32 guid)
    {
        return Exists(Acore::StringFormat("SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid={}", guid));
    }

    bool ReservationExists(uint64 op)
    {
        return Exists(Acore::StringFormat("SELECT COUNT(*) FROM harness_fence_reservation WHERE operation_id={}", op));
    }

    bool MayLoad(uint32 guid)
    {
        return Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(guid, true);
    }

    // Wait for every earlier async publication (single worker, FIFO).
    void Drain()
    {
        while (CharacterDatabase.DescribeCharacterWriteDiagnostics().outstanding)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    CharacterDatabaseTransaction SetMoney(uint32 guid, uint32 money)
    {
        auto tx = CharacterDatabase.BeginTransaction();
        auto* stmt = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        stmt->SetData(0, money);
        stmt->SetData(1, uint64(guid)); // as Player::SaveGoldToDB (raw ObjectGuid)
        tx->Append(stmt);
        return tx;
    }

    bool Commit(CharacterDatabaseTransaction tx, std::vector<F::Token> const& tokens = {})
    {
        return CharacterDatabase.AsyncCommitCharacterTransaction(std::move(tx), tokens).m_future.get();
    }

    CharacterDatabaseTransaction Raw(std::initializer_list<std::string> sql)
    {
        auto tx = CharacterDatabase.BeginTransaction();
        for (auto const& s : sql)
            tx->Append(s);
        return tx;
    }

    // A logged-in buyer's login and the controlled relog detach.
    F::Token LoginLogout(uint32 guid)
    {
        auto a = CharacterDatabase.AdmitCharacterLoad(guid);
        bool released = a.Allowed() && CharacterDatabase.ReleaseCharacterLoad(a.token) == F::ReleaseResult::Released;
        if (!released)
            Check(false, "login/logout cycle admitted and released");
        return a.token;
    }

    F::StepAuthorization lastRefusal = F::StepAuthorization::Authorized;

    R StepOnce(uint32 guid, uint64 op, Step step, std::string const& pre, CharacterDatabaseTransaction tx,
        std::string const& proof)
    {
        return CharacterDatabase.TryAuthorizedPurchaseStepOnce(guid, op, step, pre, tx, proof, &lastRefusal);
    }

    // Trusted-caller-contract shaped steps (exact buyer and operation id).
    // Hold = active row; Settle/Cancel add the exact resolution and keep
    // the active row; the successor's release deletes the active row only.
    std::string Active(uint32 guid, uint64 op)
    {
        return Acore::StringFormat("EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={} AND operation_id={})", guid, op);
    }

    std::string Resolution(uint32 guid, uint64 op, int outcome)
    {
        return outcome ? Acore::StringFormat("EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id={} AND buyer_guid={} AND outcome={})", op, guid, outcome) :
            Acore::StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_resolution WHERE operation_id={})", op);
    }

    std::string MoneyIs(uint32 guid, uint32 money)
    {
        return Acore::StringFormat("(SELECT money FROM characters WHERE guid={})={}", guid, money);
    }

    R Hold(uint32 guid, uint64 op, uint32 expectedMoney)
    {
        return StepOnce(guid, op, Step::Hold,
            Acore::StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={} OR operation_id={})", guid, op) +
                " AND " + Resolution(guid, op, 0) + " AND " + MoneyIs(guid, expectedMoney),
            Raw({Acore::StringFormat("INSERT INTO ip_alt_active_operation(buyer_guid,operation_id) VALUES ({},{})", guid, op)}),
            Active(guid, op) + " AND " + Resolution(guid, op, 0));
    }

    R Reserve(uint32 guid, uint64 op, char const* proof = nullptr)
    {
        return StepOnce(guid, op, Step::Reserve,
            Active(guid, op) + Acore::StringFormat(" AND NOT EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={})", op),
            Raw({Acore::StringFormat("INSERT INTO harness_fence_reservation(operation_id,buyer_guid) VALUES ({},{})", op, guid)}),
            proof ? std::string(proof) :
                Acore::StringFormat("EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={} AND buyer_guid={})", op, guid));
    }

    R Settle(uint32 guid, uint64 op, uint32 before, uint32 price)
    {
        return StepOnce(guid, op, Step::SettleDebit,
            Active(guid, op) + " AND " + Resolution(guid, op, 0) + " AND " + MoneyIs(guid, before) +
                Acore::StringFormat(" AND NOT EXISTS (SELECT 1 FROM harness_fence_receipt WHERE operation_id={})", op),
            Raw({Acore::StringFormat("UPDATE characters SET money=money-{} WHERE guid={} AND money={}", price, guid, before),
                 Acore::StringFormat("INSERT INTO harness_fence_receipt(operation_id,buyer_guid,price) VALUES ({},{},{})", op, guid, price),
                 Acore::StringFormat("DELETE FROM harness_fence_reservation WHERE operation_id={}", op),
                 Acore::StringFormat("INSERT INTO ip_alt_resolution(operation_id,buyer_guid,outcome) VALUES ({},{},1)", op, guid)}),
            Acore::StringFormat("EXISTS (SELECT 1 FROM harness_fence_receipt WHERE operation_id={} AND buyer_guid={} AND price={})", op, guid, price) +
                " AND " + Resolution(guid, op, 1) + " AND " + Active(guid, op) + " AND " + MoneyIs(guid, before - price));
    }

    R Cancel(uint32 guid, uint64 op)
    {
        return StepOnce(guid, op, Step::Cancel,
            Active(guid, op) + " AND " + Resolution(guid, op, 0),
            Raw({Acore::StringFormat("DELETE FROM harness_fence_reservation WHERE operation_id={}", op),
                 Acore::StringFormat("INSERT INTO ip_alt_resolution(operation_id,buyer_guid,outcome) VALUES ({},{},2)", op, guid)}),
            Resolution(guid, op, 2) + " AND " + Active(guid, op) +
                Acore::StringFormat(" AND NOT EXISTS (SELECT 1 FROM harness_fence_receipt WHERE operation_id={})", op));
    }

    // Successor admission: revalidate the exact resolution and postimage,
    // delete only the active row, and issue the token in one exclusive
    // critical section.
    R ReleaseAdmit(uint32 guid, uint64 op, int outcome, uint32 postimageMoney, F::Admission& admission, char const* proof = nullptr)
    {
        return CharacterDatabase.TryAdmitSuccessorAfterReleaseOnce(guid, op,
            Active(guid, op) + " AND " + Resolution(guid, op, outcome) + " AND " + MoneyIs(guid, postimageMoney),
            Raw({Acore::StringFormat("DELETE FROM ip_alt_active_operation WHERE buyer_guid={} AND operation_id={}", guid, op)}),
            proof ? std::string(proof) :
                Acore::StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE operation_id={}) AND ", op) + Resolution(guid, op, outcome),
            admission, &lastRefusal);
    }

    uint8 legacyLevel = 60;
    // An unrelated raw gameplay write: it must be published, never lost.
    void RawGameplayWrite(char const* via)
    {
        ++legacyLevel;
        auto sql = Acore::StringFormat("UPDATE characters SET level={} WHERE guid=2201", legacyLevel);
        if (std::string(via) == "AsyncQuery")
            CharacterDatabase.AsyncQuery(sql).WithCallback([](QueryResult) {});
        else if (std::string(via) == "DirectExecute")
            CharacterDatabase.DirectExecute(sql);
        else
            CharacterDatabase.Execute(sql);
        Drain();
    }

    void LegacyUnmanaged()
    {
        Check(Commit(SetMoney(2201, 1500)) && Money(2201) == 1500, "unmanaged character: ordinary money save unchanged");
        RawGameplayWrite("Execute");
        Check(Level(2201) == legacyLevel, "unmanaged: raw write published");
        Check(MayLoad(2201), "unmanaged: admission unaffected");
    }

    void StalePreparedWrite()
    {
        uint32 const g = 2202;
        auto login = CharacterDatabase.AdmitCharacterLoad(g);
        Check(login.result == F::AdmitResult::Admitted, "stale: login admitted with a fresh token");
        Check(CharacterDatabase.AdmitCharacterLoad(g).result == F::AdmitResult::AlreadyAttached,
            "stale: second concurrent admission refused (no reacquisition)");
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, 7202) == F::BeginResult::Attached,
            "stale: protection refused while the character is attached");
        auto stale = SetMoney(g, 1);                           // prepared, not yet submitted
        Check(CharacterDatabase.ReleaseCharacterLoad(login.token) == F::ReleaseResult::Released, "stale: detached");
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, 7202) == F::BeginResult::Protected,
            "stale: protection begun");
        Check(!Commit(std::move(stale), {login.token}), "stale: prepared write published after Begin reports false");
        CharacterDatabase.CommitTransaction(SetMoney(g, 2));   // void legacy API
        CharacterDatabase.DirectExecute([] {
            auto* s = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
            s->SetData(0, 3u); s->SetData(1, uint64(2202)); return s; }());
        auto* q = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        q->SetData(0, 4u); q->SetData(1, uint64(g));
        Check(!CharacterDatabase.Query(q), "stale: protected statement through Query refused (null result)");
        Drain();
        Check(Money(g) == 1000, "stale: async, void, direct and query stale writes did not overwrite money");
        Check(CharacterDatabase.BlocksCharacterAdmission(g) && !MayLoad(g),
            "stale: refused character write quarantines and blocks admission");
    }

    void SettleLifecycle()
    {
        uint32 const g = 2203; uint64 const op = 7203;
        Check(Hold(g, op, 1000) == R::NotAuthorized && lastRefusal == F::StepAuthorization::NotProtected,
            "settle: no step without protection");
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::NotAdmitted,
            "settle: Begin refused without a released admission");
        auto preBegin = LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "settle: begun");
        Check(!MayLoad(g), "settle: admission blocked while protected");
        Check(Settle(g, op, 1000, 100) == R::NotAuthorized && lastRefusal == F::StepAuthorization::OutOfSequence,
            "settle: debit before verified hold not authorised");
        Check(Hold(g, op + 1, 1000) == R::NotAuthorized && lastRefusal == F::StepAuthorization::WrongOperation,
            "settle: other operation id not authorised");
        Check(Hold(g, op, 1000) == R::VerifiedCommit && HoldExists(g), "settle: durable hold verified");
        Check(Reserve(g, op) == R::VerifiedCommit && ReservationExists(op), "settle: reservation verified");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::HoldUnresolved,
            "settle: cannot end with an unresolved hold");
        Check(Settle(g, op, 1000, 100) == R::VerifiedCommit && Money(g) == 900 && HoldExists(g) && !ReservationExists(op),
            "settle: debit, receipt and resolution verified atomically once; hold row retained");
        Check(Settle(g, op, 900, 100) == R::NotAuthorized && lastRefusal == F::StepAuthorization::Terminal && Money(g) == 900,
            "settle: repeated debit not authorised");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Ended, "settle: ended");
        Check(!MayLoad(g), "settle: retained settled hold still blocks every load path");
        Check(CharacterDatabase.AdmitCharacterLoad(g).result == F::AdmitResult::HoldRetained &&
            CharacterDatabase.PendingCharacterHoldRelease(g) == op, "settle: plain admission refused until the hold is released");
        F::Admission successor;
        Check(ReleaseAdmit(g, op + 1, 1, 900, successor) == R::NotAuthorized &&
            lastRefusal == F::StepAuthorization::WrongOperation && HoldExists(g), "settle: release for another operation refused");
        Check(ReleaseAdmit(g, op, 1, 1000, successor) == R::PreconditionRejected && HoldExists(g) &&
            CharacterDatabase.PendingCharacterHoldRelease(g) == op, "settle: release with a wrong postimage rejected, hold kept");
        Check(ReleaseAdmit(g, op, 1, 900, successor) == R::VerifiedCommit && !HoldExists(g) &&
            successor.result == F::AdmitResult::SuccessorAdmitted && successor.token.epoch > preBegin.epoch,
            "settle: verified hold release admits the successor with a new epoch");
        Check(MayLoad(g), "settle: guard admits once the hold is released");
        Check(Commit(SetMoney(g, 950), {successor.token}) && Money(g) == 950, "settle: successor save with fresh token applied");
        Check(!Commit(SetMoney(g, 1000), {preBegin}) && Money(g) == 950,
            "settle: old producer publishing after successor admission refused");
        Check(!MayLoad(g), "settle: refused stale write quarantines the successor's character");
    }

    void Contention()
    {
        uint32 const g = 2204; uint64 const op = 7204;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "busy: begun");
        bool slept = false;
        auto slow = CharacterDatabase.AsyncQuery("SELECT SLEEP(1)").WithCallback([&slept](QueryResult) { slept = true; });
        Check(Hold(g, op, 1000) == R::Busy, "busy: step refused while earlier work outstanding");
        while (!slow.InvokeIfReady())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        Check(slept, "busy: earlier work completed normally");
        Drain();
        Check(Hold(g, op, 1000) == R::VerifiedCommit, "busy: step proceeds once earlier work finished");
        Check(Cancel(g, op) == R::VerifiedCommit && Money(g) == 1000, "busy: verified cancel, no debit");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Ended, "busy: ended after cancel");
        Check(HoldExists(g) && !MayLoad(g), "busy: clean cancel keeps the hold until the successor's release");
        F::Admission login1;
        Check(ReleaseAdmit(g, op, 2, 1000, login1) == R::VerifiedCommit && login1.result == F::AdmitResult::SuccessorAdmitted &&
            !HoldExists(g), "relog: successor login 1 after verified release");
        Check(CharacterDatabase.ReleaseCharacterLoad(login1.token) == F::ReleaseResult::Released, "relog: logout 1");
        auto login2 = CharacterDatabase.AdmitCharacterLoad(g);
        Check(login2.result == F::AdmitResult::Admitted && login2.token.epoch > login1.token.epoch, "relog: login 2");
        Check(Commit(SetMoney(g, 1100), {login2.token}) && Money(g) == 1100, "relog: current login's save applied");
        Check(!Commit(SetMoney(g, 1000), {login1.token}) && Money(g) == 1100,
            "relog: token from the earlier login refused after logout/relog");
    }

    void MixedAndAdditive()
    {
        uint32 const g = 2206;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, 7206) == F::BeginResult::Protected, "mixed: begun");
        auto tx = SetMoney(2201, 1);
        auto* s = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        s->SetData(0, 1u); s->SetData(1, uint64(g));
        tx->Append(s);
        Check(!Commit(std::move(tx)), "mixed: transaction touching protected character refused");
        Check(Money(2201) == 1500 && Money(g) == 1000, "mixed: no part of the refused transaction applied");
        auto* add = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY_ACCUMULATIVE);
        add->SetData(0, 50u); add->SetData(1, uint64(g));
        CharacterDatabase.Execute(add);
        Drain();
        Check(Money(g) == 1000, "mixed: additive money has no exemption while protected");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, 7206) == F::EndResult::EndedQuarantined,
            "mixed: ends without a hold, stays quarantined");
    }

    // DEV-01 correction (2): raw SQL is published (not lost) and fails the
    // purchase closed instead. Plainly read-only text has no effect.
    void RawTaintBeforeDebit()
    {
        uint32 const g = 2207; uint64 const op = 7207;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "taint: begun");
        (void)CharacterDatabase.Query("SELECT COUNT(*) FROM characters");
        CharacterDatabase.AsyncQuery("/* read */ SELECT 1").WithCallback([](QueryResult) {});
        Drain();
        Check(Hold(g, op, 1000) == R::VerifiedCommit, "taint: read-only raw queries do not taint");
        RawGameplayWrite("Execute");
        Check(Level(2201) == legacyLevel, "taint: unrelated raw write published, not lost");
        Check(Settle(g, op, 1000, 100) == R::NotAuthorized && lastRefusal == F::StepAuthorization::Tainted &&
            Money(g) == 1000, "taint: no debit after a raw write in the purchase window");
        Check(Cancel(g, op) == R::VerifiedCommit && HoldExists(g), "taint: cancel resolves with no effect, hold kept");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Ended && !MayLoad(g),
            "taint: ended, still held until release");
        F::Admission next;
        Check(ReleaseAdmit(g, op, 2, 1000, next) == R::VerifiedCommit && next.Allowed() && MayLoad(g),
            "taint: nothing moved; verified release admits the successor");
    }

    void RawAfterDebit()
    {
        uint32 const g = 2208; uint64 const op = 7208;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "raw-after-debit: begun");
        Check(Hold(g, op, 1000) == R::VerifiedCommit && Settle(g, op, 1000, 100) == R::VerifiedCommit && Money(g) == 900,
            "raw-after-debit: settled");
        RawGameplayWrite("AsyncQuery");
        Check(Level(2201) == legacyLevel, "raw-after-debit: raw write through AsyncQuery published");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::EndedQuarantined && !MayLoad(g),
            "raw-after-debit: buyer quarantined for reconciliation");
        F::Admission none;
        Check(ReleaseAdmit(g, op, 1, 900, none) == R::NotAuthorized && lastRefusal == F::StepAuthorization::Quarantined &&
            HoldExists(g) && !none.Allowed(), "raw-after-debit: settled hold is not released while quarantined (durable)");
    }

    // DEV-01 correction (1), against the database.
    void ReserveThenRefusedKeyedWrite()
    {
        uint32 const g = 2209; uint64 const op = 7209;
        auto stale = LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "refused: begun");
        Check(Hold(g, op, 1000) == R::VerifiedCommit && Reserve(g, op) == R::VerifiedCommit, "refused: hold and reservation");
        Check(!Commit(SetMoney(g, 5), {stale}) && Money(g) == 1000, "refused: stale keyed write refused");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::HoldUnresolved,
            "refused: protection not released by the quarantine reason");
        Check(CharacterDatabase.TryExclusiveIdleTransactionOnce("1=1", Raw({"UPDATE characters SET level=99 WHERE guid=2201"}), "1=1") ==
            DatabaseWorkerPool<CharacterDatabaseConnection>::ExclusiveIdleResult::Busy && Level(2201) == legacyLevel,
            "refused: legacy exclusive raw path still deferred");
        auto before = CharacterDatabase.DescribeCharacterWriteDiagnostics().fence.rawWritesWhileUnresolved;
        RawGameplayWrite("DirectExecute");
        Check(Level(2201) == legacyLevel &&
            CharacterDatabase.DescribeCharacterWriteDiagnostics().fence.rawWritesWhileUnresolved == before + 1,
            "refused: later raw write still recorded against the unresolved purchase");
        Check(Settle(g, op, 1000, 100) == R::NotAuthorized && Money(g) == 1000, "refused: no debit");
        Check(Cancel(g, op) == R::VerifiedCommit && HoldExists(g) && !ReservationExists(op),
            "refused: cancel resolves with no effect; the hold row is kept");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::EndedQuarantined && !MayLoad(g),
            "refused: ended, still quarantined and blocked");
        F::Admission none;
        Check(ReleaseAdmit(g, op, 2, 1000, none) == R::NotAuthorized && lastRefusal == F::StepAuthorization::Quarantined &&
            HoldExists(g), "refused: quarantined cancellation is not released (distinct from a clean cancel)");
    }

    // DEV-01 correction (4): the verified hold makes an uncertain later
    // step durable; the restart run checks it in a new process.
    void Uncertain()
    {
        uint32 const g = 2205; uint64 const op = 7205;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "uncertain: begun");
        Check(Hold(g, op, 1000) == R::VerifiedCommit, "uncertain: durable hold verified first");
        // Simulated unverifiable readback: the effect commits, proof cannot.
        Check(Reserve(g, op, "0=1") == R::Uncertain && ReservationExists(op), "uncertain: unverified reservation");
        Check(Cancel(g, op) == R::NotAuthorized && lastRefusal == F::StepAuthorization::Uncertain && HoldExists(g),
            "uncertain: no blind cancel or retry");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::UncertainOutcome, "uncertain: cannot end");
        Check(CharacterDatabase.AdmitCharacterLoad(g).result == F::AdmitResult::Quarantined && !MayLoad(g),
            "uncertain: successor refused");
        RawGameplayWrite("Execute");
        Check(Level(2201) == legacyLevel, "uncertain: unrelated raw writes still published");
    }

    // DEV-01 Q2: every holder statement is classified at submission.
    void Holders()
    {
        auto run = [](SQLQueryHolderCallback cb, bool& done)
        {
            cb.AfterComplete([&done](SQLQueryHolderBase const&) { done = true; });
            for (int i = 0; i < 500 && !cb.InvokeIfReady(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return cb.m_holder;
        };
        // Regression: an ordinary SELECT holder (plus an unprotected
        // non-SELECT statement) is published and completes normally.
        auto ordinary = std::make_shared<CharacterDatabaseQueryHolder>();
        ordinary->SetSize(2);
        auto* sel = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_RACE_OR_FACTION_CHANGE_INFOS);
        sel->SetData(0, 2201u);
        ordinary->SetPreparedQuery(0, sel);
        auto* online = CharacterDatabase.GetPreparedStatement(CHAR_UPD_CHAR_ONLINE);
        online->SetData(0, 2201u);
        ordinary->SetPreparedQuery(1, online);
        bool done = false;
        auto held = run(CharacterDatabase.DelayQueryHolder(ordinary), done);
        auto row = held->GetPreparedResult(0);
        Check(done && row && row->Fetch()[2].Get<uint32>() == 1500 &&
            Exists("SELECT COUNT(*) FROM characters WHERE guid=2201 AND online=1"),
            "holder: ordinary SELECT holder and unprotected statement complete normally");
        // A protected write in a holder for a protected character is refused
        // whole; the future completes with no results and nothing executes.
        auto before = CharacterDatabase.DescribeCharacterWriteDiagnostics().fence.refusedKeyedWrites;
        auto bad = std::make_shared<CharacterDatabaseQueryHolder>();
        bad->SetSize(2);
        auto* sel2 = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_RACE_OR_FACTION_CHANGE_INFOS);
        sel2->SetData(0, 2209u);
        bad->SetPreparedQuery(0, sel2);
        auto* money = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
        money->SetData(0, 1u);
        money->SetData(1, uint64(2209));
        bad->SetPreparedQuery(1, money);
        bool badDone = false;
        auto refused = run(CharacterDatabase.DelayQueryHolderChecked(bad), badDone);
        Drain();
        Check(badDone && !refused->GetPreparedResult(0) && refused->GetBufferStatus() != QueryHolderBufferStatus::Complete &&
            Money(2209) == 1000 && CharacterDatabase.DescribeCharacterWriteDiagnostics().fence.refusedKeyedWrites == before + 1,
            "holder: protected write in a holder refused whole, reported as not complete, nothing executed");
    }

    // Crash window after the terminal commit and before release: no
    // release in this process; the restart run proves the durable block.
    void CrashAfterSettle()
    {
        uint32 const g = 2210; uint64 const op = 7210;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected &&
            Hold(g, op, 1000) == R::VerifiedCommit && Settle(g, op, 1000, 100) == R::VerifiedCommit &&
            CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Ended, "crash-settle: settled and ended");
        Check(HoldExists(g) && !MayLoad(g), "crash-settle: retained hold blocks before any release");
    }

    void ReleaseBusyAndUncertain()
    {
        uint32 const g = 2211; uint64 const op = 7211;
        LoginLogout(g);
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected &&
            Hold(g, op, 1000) == R::VerifiedCommit && Settle(g, op, 1000, 100) == R::VerifiedCommit &&
            CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Ended, "release: settled and ended");
        bool slept = false;
        auto slow = CharacterDatabase.AsyncQuery("SELECT SLEEP(1)").WithCallback([&slept](QueryResult) { slept = true; });
        F::Admission busy;
        Check(ReleaseAdmit(g, op, 1, 900, busy) == R::Busy && !busy.Allowed() && HoldExists(g),
            "release: busy while earlier work is outstanding; hold kept, nobody admitted");
        while (!slow.InvokeIfReady())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        Drain();
        // Simulated unverifiable readback: the delete commits, proof cannot.
        F::Admission uncertain;
        Check(ReleaseAdmit(g, op, 1, 900, uncertain, "0=1") == R::Uncertain && !uncertain.Allowed(),
            "release: uncertain release admits nobody");
        Check(CharacterDatabase.AdmitCharacterLoad(g).result == F::AdmitResult::Quarantined && !MayLoad(g),
            "release: uncertain release keeps the character blocked in this process");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2 || !SafeConnection(argv[1]))
    {
        std::puts("refusing: not the disposable ip_paid_harness connection");
        return 2;
    }
    bool const restart = argc > 2 && std::string(argv[2]) == "restart";
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1], 1, 1);
    if (CharacterDatabase.Open() || !CharacterDatabase.PrepareStatements())
        return 2;
    if (!restart)
    {
        LegacyUnmanaged();
        StalePreparedWrite();
        SettleLifecycle();
        Contention();
        MixedAndAdditive();
        RawTaintBeforeDebit();
        RawAfterDebit();
        ReserveThenRefusedKeyedWrite();
        Uncertain();
        Holders();
        CrashAfterSettle();
        ReleaseBusyAndUncertain();
        auto d = CharacterDatabase.DescribeCharacterWriteDiagnostics();
        std::printf("diagnostics: quarantined=%zu refusedKeyed=%llu rawUnresolved=%llu rawUncovered=%llu uncertain=%llu\n",
            d.fence.quarantined, (unsigned long long)d.fence.refusedKeyedWrites,
            (unsigned long long)d.fence.rawWritesWhileUnresolved, (unsigned long long)d.fence.rawWritesUncovered,
            (unsigned long long)d.fence.uncertainSteps);
        Check(d.fence.quarantined == 8 && d.fence.refusedKeyedWrites == 10 && d.fence.uncertainSteps == 2 &&
            d.fence.rawWritesWhileUnresolved == 4 && !d.externalWritersProven, "diagnostics report refusals and quarantine");
        // Shutdown with unresolved state: logged, nothing settled or cleared.
    }
    else
    {
        auto d = CharacterDatabase.DescribeCharacterWriteDiagnostics();
        Check(!d.fence.protectedGuids && !d.fence.quarantined && !d.fence.awaitingSuccessor,
            "restart: process-local fence starts empty");
        Check(HoldExists(2205) && ReservationExists(7205) && Money(2205) == 1000,
            "restart: hold before the uncertain step retained durably, no automatic charge or refund");
        Check(!MayLoad(2205), "restart: durable hold blocks admission although the fence is empty");
        Check(!HoldExists(2203) && !HoldExists(2204) && !HoldExists(2207) && MayLoad(2203) && MayLoad(2204) && MayLoad(2207),
            "restart: verified releases left no hold rows and admit normally");
        Check(HoldExists(2208) && HoldExists(2209) && !MayLoad(2208) && !MayLoad(2209),
            "restart: raw-after-debit and refused-write quarantines stay blocked by their durable hold (no marker)");
        Check(HoldExists(2210) && !MayLoad(2210) && Money(2210) == 900,
            "restart: crash after terminal commit, before release, stays blocked");
        // No automatic release in a new process from the resolution alone.
        for (auto [g, op, outcome, money] : {std::tuple<uint32, uint64, int, uint32>{2210, 7210, 1, 900}, {2208, 7208, 1, 900},
                 {2209, 7209, 2, 1000}})
        {
            F::Admission none;
            Check(ReleaseAdmit(g, op, outcome, money, none) == R::NotAuthorized && HoldExists(g) && !none.Allowed(),
                "restart: retained hold from an earlier process is not released automatically");
        }
        Check(!HoldExists(2211) && Exists("SELECT COUNT(*) FROM ip_alt_resolution WHERE operation_id=7211 AND outcome=1"),
            "restart: an uncertain release that committed left the resolution and no active row");
        Check(Money(2203) == 950 && Money(2202) == 1000 && Money(2208) == 900 && Money(2207) == 1000 && Money(2209) == 1000,
            "restart: settled, cancelled and refused states unchanged");
    }
    CharacterDatabase.Close();
    MySQL::Library_End();
    std::printf("%s: %u failure(s)\n", restart ? "restart" : "fence", failures);
    return failures ? 1 : 0;
}
