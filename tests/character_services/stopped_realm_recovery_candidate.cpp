// CosmicCuddle: isolated operator recovery command candidate, NOT installed.
// Hard restricted to the synthetic hosted fixture. Never run on real data.
// No automatic recovery, purchase delivery, refund, replay or retry.
#include "IndividualProgressionProtectedPurchaseSql.h"
#include "CharacterPurchaseAdmissionGuard.h"
#include "MySQLThreading.h"
#include "Field.h"
#include "QueryResult.h"
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace P=IndividualProgressionProtectedPurchase;
using S=P::RecoveryState;
using R=decltype(CharacterDatabase)::ExclusiveIdleResult;

static bool EnvEquals(char const* key,std::string_view value)
{
    auto const* actual=std::getenv(key);
    return actual && std::string_view(actual)==value;
}

template<class T> static bool Number(std::string_view s,T& value)
{
    auto const result=std::from_chars(s.data(),s.data()+s.size(),value);
    return !s.empty() && result.ec==std::errc{} &&
        result.ptr==s.data()+s.size() && value!=0;
}

static bool SafeConnection(std::string_view s)
{
    // Exact disposable login shape; do not accept any other host, database,
    // username/password, socket or connection options.
    constexpr std::string_view start="127.0.0.1;",end=";harness;harness;ip_paid_harness";
    if (!s.starts_with(start) || !s.ends_with(end) || s.size()<=start.size()+end.size())
        return false;
    unsigned port=0;
    return Number(s.substr(start.size(),s.size()-start.size()-end.size()),port) && port<=65535;
}

static std::string_view Name(S state)
{
    switch (state)
    {
        case S::UnpaidReservation: return "unpaid";
        case S::CommittedEffect: return "committed-effect";
        case S::PaidRetained: return "paid-retained";
        case S::CancelledRetained: return "cancelled-retained";
        default: return "unverified";
    }
}

static S ParseState(std::string_view text)
{
    for (auto state:{S::UnpaidReservation,S::CommittedEffect,S::PaidRetained,S::CancelledRetained})
        if (text==Name(state)) return state;
    return S::Unverified;
}

static bool Predicate(std::string_view sql)
{
    auto row=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() &&
        row->Fetch()[0].Get<uint32>()==1;
}

static int Run(bool apply,uint32 guid,uint32 account,uint64 operation,S expected)
{
    // Positive fixture identity, NOT a proof of real operational exclusivity.
    if (!Predicate("BINARY DATABASE()=BINARY 'ip_paid_harness'"
        " AND EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"
        " AND EXISTS (SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid=1291 AND account_id=93"
        " AND BINARY audit_reference=BINARY 'SYNTHETIC-STOPPED-REALM')"))
        return 2;

    auto inspected=P::InspectRetained(guid,account);
    if (!inspected.plan || inspected.plan->quote.operationId!=operation ||
        inspected.state==S::Unverified || inspected.state!=expected)
    {
        std::puts("REFUSED: exact retained operation/state not verified");
        return 3;
    }
    std::printf("INSPECTED %s, exact operation verified\n",Name(expected).data());
    if (!apply) return 0;

    auto disposition=P::BuildStoppedRealmDisposition(guid,account,operation,expected);
    if (!disposition || !Predicate(disposition->precondition))
        return 3;
    // One attempt only. No fresh quote or new debit. The actual executor
    // still requires an independently reviewed stopped-realm access gate.
    auto result=CharacterDatabase.TryExclusiveIdleTransactionOnce(
        disposition->precondition,disposition->transaction,disposition->proof);
    if (result!=R::VerifiedCommit)
    {
        std::printf("STOP: disposition not verified, result=%d\n",static_cast<int>(result));
        return result==R::Uncertain?5:4;
    }
    if (!Predicate(disposition->proof) ||
        !Acore::CharacterWriteOrdering::MayLoadWithoutPendingPurchase(guid,true) ||
        P::BuildStoppedRealmDisposition(guid,account,operation,expected))
    {
        std::puts("STOP: positive postcondition not independently verified");
        return 5;
    }
    std::puts("VERIFIED: exact disposition, no new debit");
    return 0;
}

int main(int argc,char** argv)
{
    if (argc!=7 || !EnvEquals("RUNNER_ENVIRONMENT","github-hosted") ||
        !EnvEquals("GITHUB_REPOSITORY","CosmicCuddle/azerothcore-wotlk") ||
        !EnvEquals("GITHUB_REF","refs/heads/test/alt-progression-disposable-mysql-20261216") ||
        !SafeConnection(argv[1]))
        return 2;
    std::string_view action=argv[2];
    if (action!="inspect" && action!="apply-disposable") return 2;
    uint32 guid=0,account=0;
    uint64 operation=0;
    auto expected=ParseState(argv[6]);
    if (!Number(argv[3],guid) || !Number(argv[4],account) || !Number(argv[5],operation) ||
        expected==S::Unverified || guid!=1291 || account!=93 || operation!=9298)
        return 2;

    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],2,1);
    if (CharacterDatabase.Open())
    {
        MySQL::Library_End();
        return 2;
    }
    int result=2;
    if (CharacterDatabase.PrepareStatements())
    {
        try { result=Run(action=="apply-disposable",guid,account,operation,expected); }
        catch (...) { std::puts("STOP: exception; no retry"); result=5; }
    }
    CharacterDatabase.Close();
    MySQL::Library_End();
    return result;
}
