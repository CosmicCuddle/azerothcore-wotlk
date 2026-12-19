// CSA-CLA-001 disposable MySQL regression for the character write fence.
// Use only a fresh disposable ip_paid_harness and the least-privilege
// harness account; load character_write_fence_fixture.sql first.
// Usage: alt_character_write_fence_harness "127.0.0.1;PORT;harness;PASS;ip_paid_harness" [restart]
// Run once without "restart", then once with it in a NEW process.
#include "CharacterPurchaseAdmissionGuard.h"
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryCallback.h"
#include "MySQLThreading.h"
#include "QueryResult.h"
#include <chrono>
#include <cstdio>
#include <sstream>
#include <string>
#include <thread>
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

    bool ReservationExists(uint64 op)
    {
        auto r = CharacterDatabase.Query("SELECT COUNT(*) FROM harness_fence_reservation WHERE operation_id={}", op);
        return r && r->Fetch()[0].Get<uint64>() == 1;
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

    R Reserve(uint32 guid, uint64 op, uint32 expectedMoney, char const* proof = nullptr)
    {
        auto pre = Acore::StringFormat("NOT EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={})"
            " AND (SELECT money FROM characters WHERE guid={})={}", op, guid, expectedMoney);
        auto committed = proof ? std::string(proof) :
            Acore::StringFormat("EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={} AND buyer_guid={})", op, guid);
        return CharacterDatabase.TryAuthorizedPurchaseStepOnce(guid, op, Step::Reserve, pre,
            Raw({Acore::StringFormat("INSERT INTO harness_fence_reservation(operation_id,buyer_guid) VALUES ({},{})", op, guid)}),
            committed);
    }

    R Settle(uint32 guid, uint64 op, uint32 before, uint32 price)
    {
        auto pre = Acore::StringFormat("EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={} AND buyer_guid={})"
            " AND (SELECT money FROM characters WHERE guid={})={}", op, guid, guid, before);
        auto proof = Acore::StringFormat("NOT EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={})"
            " AND (SELECT money FROM characters WHERE guid={})={}", op, guid, before - price);
        return CharacterDatabase.TryAuthorizedPurchaseStepOnce(guid, op, Step::SettleDebit, pre,
            Raw({Acore::StringFormat("UPDATE characters SET money=money-{} WHERE guid={} AND money={}", price, guid, before),
                 Acore::StringFormat("DELETE FROM harness_fence_reservation WHERE operation_id={}", op)}),
            proof);
    }

    R Cancel(uint32 guid, uint64 op)
    {
        auto pre = Acore::StringFormat("EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={} AND buyer_guid={})", op, guid);
        auto proof = Acore::StringFormat("NOT EXISTS (SELECT 1 FROM harness_fence_reservation WHERE operation_id={})", op);
        return CharacterDatabase.TryAuthorizedPurchaseStepOnce(guid, op, Step::Cancel, pre,
            Raw({Acore::StringFormat("DELETE FROM harness_fence_reservation WHERE operation_id={}", op)}), proof);
    }

    void LegacyUnmanaged()
    {
        Check(Commit(SetMoney(2201, 1500)) && Money(2201) == 1500, "unmanaged character: ordinary money save unchanged");
        CharacterDatabase.Execute("UPDATE characters SET level=61 WHERE guid=2201");
        Drain();
        auto r = CharacterDatabase.Query("SELECT level FROM characters WHERE guid=2201");
        Check(r && r->Fetch()[0].Get<uint8>() == 61, "unmanaged: raw write published when no purchase is unresolved");
        Check(Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(2201, false), "unmanaged: admission unaffected");
    }

    void StalePreparedWrite()
    {
        auto oldToken = CharacterDatabase.AcquireCharacterWriteToken(2202);
        Check(oldToken.result == F::AcquireResult::Unmanaged, "stale: producer token acquired before protection");
        auto stale = SetMoney(2202, 1);                        // prepared, not yet submitted
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(2202, 7202) == F::BeginResult::Protected,
            "stale: protection begun");
        Check(!Commit(std::move(stale), {oldToken.token}), "stale: prepared write published after Begin reports false");
        CharacterDatabase.CommitTransaction(SetMoney(2202, 2));  // void legacy API
        CharacterDatabase.DirectExecute([] {
            auto* s = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
            s->SetData(0, 3u); s->SetData(1, uint64(2202)); return s; }());
        Drain();
        Check(Money(2202) == 1000, "stale: async, void and direct stale writes did not overwrite money");
        Check(CharacterDatabase.BlocksCharacterAdmission(2202) &&
            !Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(2202, false),
            "stale: refused character write quarantines and blocks admission");
    }

    void SettleLifecycle()
    {
        uint32 const g = 2203; uint64 const op = 7203;
        auto preBegin = CharacterDatabase.AcquireCharacterWriteToken(g).token;
        Check(Reserve(g, op, 1000) == R::NotAuthorized, "settle: no step without protection");
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "settle: begun");
        Check(Settle(g, op, 1000, 100) == R::NotAuthorized, "settle: debit before reservation not authorised");
        Check(Reserve(g, op + 1, 1000) == R::NotAuthorized, "settle: other operation id not authorised");
        Check(Reserve(g, op, 1000) == R::VerifiedCommit && ReservationExists(op), "settle: reservation verified");
        CharacterDatabase.Execute("UPDATE characters SET money=5 WHERE guid=2203");
        CharacterDatabase.DirectExecute("UPDATE characters SET money=6 WHERE guid=2203");
        Check(CharacterDatabase.TryExclusiveIdleTransactionOnce("1=1", Raw({"UPDATE characters SET money=7 WHERE guid=2203"}), "1=1") ==
            DatabaseWorkerPool<CharacterDatabaseConnection>::ExclusiveIdleResult::Busy,
            "settle: legacy exclusive raw path refused while unresolved");
        Drain();
        Check(Money(g) == 1000, "settle: raw writes refused while purchase unresolved");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::ReservationUnresolved,
            "settle: cannot end with committed reservation");
        Check(Settle(g, op, 1000, 100) == R::VerifiedCommit && Money(g) == 900 && !ReservationExists(op),
            "settle: exact debit verified once");
        Check(Settle(g, op, 900, 100) == R::NotAuthorized && Money(g) == 900, "settle: repeated debit not authorised");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::AwaitingSuccessor, "settle: ended");
        Check(!Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(g, false),
            "settle: legacy load refused until successor takes a token");
        auto successor = CharacterDatabase.AcquireCharacterWriteToken(g);
        Check(successor.result == F::AcquireResult::SuccessorAdmitted &&
            Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(g, false), "settle: successor admitted");
        Check(Commit(SetMoney(g, 950), {successor.token}) && Money(g) == 950, "settle: successor save with fresh token applied");
        Check(!Commit(SetMoney(g, 1000), {preBegin}) && Money(g) == 950,
            "settle: old producer publishing after successor admission refused");
    }

    void Contention()
    {
        uint32 const g = 2204; uint64 const op = 7204;
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "busy: begun");
        bool slept = false;
        auto slow = CharacterDatabase.AsyncQuery("SELECT SLEEP(1)").WithCallback([&slept](QueryResult) { slept = true; });
        Check(Reserve(g, op, 1000) == R::Busy, "busy: step refused while earlier work outstanding");
        while (!slow.InvokeIfReady())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        Check(slept, "busy: earlier work completed normally");
        Drain();
        Check(Reserve(g, op, 1000) == R::VerifiedCommit, "busy: step proceeds once earlier work finished");
        Check(Cancel(g, op) == R::VerifiedCommit && !ReservationExists(op) && Money(g) == 1000, "busy: verified cancel, no debit");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::AwaitingSuccessor, "busy: ended after cancel");
    }

    void MixedAndAdditive()
    {
        uint32 const g = 2206;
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
    }

    void Uncertain()
    {
        uint32 const g = 2205; uint64 const op = 7205;
        Check(CharacterDatabase.BeginCharacterPurchaseProtection(g, op) == F::BeginResult::Protected, "uncertain: begun");
        // Simulated unverifiable readback: the effect commits, proof cannot.
        Check(Reserve(g, op, 1000, "0=1") == R::Uncertain && ReservationExists(op), "uncertain: unverified reservation");
        Check(Cancel(g, op) == R::NotAuthorized && ReservationExists(op), "uncertain: no blind cancel or retry");
        Check(CharacterDatabase.EndCharacterPurchaseProtection(g, op) == F::EndResult::Quarantined, "uncertain: cannot end");
        Check(CharacterDatabase.AcquireCharacterWriteToken(g).result == F::AcquireResult::Quarantined &&
            CharacterDatabase.BlocksCharacterAdmission(g), "uncertain: successor refused");
        CharacterDatabase.Execute("UPDATE characters SET level=62 WHERE guid=2201");
        Drain();
        auto r = CharacterDatabase.Query("SELECT level FROM characters WHERE guid=2201");
        Check(r && r->Fetch()[0].Get<uint8>() == 61, "uncertain: raw writes refused while DB outcome unknown");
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
        Uncertain();
        auto d = CharacterDatabase.DescribeCharacterWriteDiagnostics();
        Check(d.fence.quarantined == 4 && d.fence.refusedKeyedWrites == 6 && d.fence.refusedRawWrites == 3 &&
            d.fence.uncertainSteps == 1 && !d.externalWritersProven, "diagnostics report refusals and quarantine");
        // Shutdown with unresolved state: logged, nothing settled or cleared.
    }
    else
    {
        auto d = CharacterDatabase.DescribeCharacterWriteDiagnostics();
        Check(!d.fence.protectedGuids && !d.fence.quarantined && !d.fence.awaitingSuccessor,
            "restart: process-local fence starts empty");
        Check(ReservationExists(7205) && Money(2205) == 1000,
            "restart: uncertain reservation retained durably, no automatic charge or refund");
        Check(Money(2203) == 950 && Money(2202) == 1000, "restart: settled and refused states unchanged");
    }
    CharacterDatabase.Close();
    MySQL::Library_End();
    std::printf("%s: %u failure(s)\n", restart ? "restart" : "fence", failures);
    return failures ? 1 : 0;
}
