// CosmicCuddle: synthetic occurrence allocation/completion, no gameplay.
#include "AltProgressionTrustedSaveSql.h"
#include "DatabaseEnv.h"
#include "QueryResult.h"
#include "Field.h"
#include "MySQLThreading.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <cstdio>
#include <string_view>
namespace T=Acore::AltProgressionTrustedSave;
using R=decltype(CharacterDatabase)::ExclusiveIdleResult;
static bool Env(char const* k,std::string_view expected)
{
    auto* v=std::getenv(k); return v && std::string_view(v)==expected;
}
static bool Safe(std::string_view s)
{
    constexpr std::string_view prefix="127.0.0.1;",suffix=";trustwriter;trustwriter;ip_trust_writer_harness";
    if (!s.starts_with(prefix) || !s.ends_with(suffix) || s.size()<=prefix.size()+suffix.size()) return false;
    auto port=s.substr(prefix.size(),s.size()-prefix.size()-suffix.size());
    unsigned n=0; auto parsed=std::from_chars(port.data(),port.data()+port.size(),n);
    return parsed.ec==std::errc{} && parsed.ptr==port.data()+port.size() && n && n<=65535;
}
static bool Predicate(std::string const& sql)
{
    auto row=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
}
static R Submit(T::Step const& step,bool inject=false)
{
    auto tx=CharacterDatabase.BeginTransaction();
    tx->Append(step.statement);
    return CharacterDatabase.TryExclusiveIdleTransactionOnce(inject?"1":step.precondition,tx,step.committedProof);
}
static uint64 Lookup(T::OccurrenceStart const& start)
{
    auto query=T::LookupAllocatedOccurrence(start);
    assert(query);
    auto row=CharacterDatabase.Query(*query);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull()?row->Fetch()[0].Get<uint64>():0;
}
static uint64 RecipientId(T::RecipientStart const& s)
{
    auto query=T::LookupAllocatedRecipient(s);
    assert(query);
    auto row=CharacterDatabase.Query(*query);
    return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull()?row->Fetch()[0].Get<uint64>():0;
}
static void Test()
{
    assert(Predicate("DATABASE()='ip_trust_writer_harness' AND CURRENT_USER() LIKE 'trustwriter@%'"));
    T::OccurrenceStart s{91,4,100,1,351019,77,7,0,std::string("\0request'\\",10),std::string("\0start\xFF",7)};
    auto invalid=s; invalid.domain=0;
    assert(!T::BuildOccurrenceAllocation(invalid));
    invalid=s; invalid.canonicalStart.assign(1025,'x');
    assert(!T::BuildOccurrenceAllocation(invalid));
    auto stale=s; stale.realmRevision=3;
    auto stalePlan=T::BuildOccurrenceAllocation(stale);
    assert(stalePlan && Submit(*stalePlan)==R::PreconditionRejected);
    assert(Submit(*stalePlan,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=0"));
    auto plan=T::BuildOccurrenceAllocation(s);
    assert(plan && Submit(*plan)==R::VerifiedCommit);
    auto id=Lookup(s);
    assert(id && Submit(*plan)==R::PreconditionRejected && Lookup(s)==id);
    auto conflict=s; conflict.canonicalStart="different";
    auto conflictPlan=T::BuildOccurrenceAllocation(conflict);
    assert(conflictPlan && Submit(*conflictPlan)==R::PreconditionRejected && !Lookup(conflict));
    conflict=s; conflict.requestKey="different-request";
    conflictPlan=T::BuildOccurrenceAllocation(conflict);
    assert(conflictPlan && Submit(*conflictPlan)==R::PreconditionRejected);
    T::RecipientStart a{s,id,101,1,90,99,5,6,100,72001,42,1,
        std::string("\0base\xFF",6),"fixture-a",std::string("\0fresh\xFF",7)};
    T::RecipientStart b=a; b.guid=72002; b.generation=102; b.epoch=100;
    b.characterRevision=7; b.commissionAudit="fixture-b";
    auto staleA=a; staleA.characterRevision=5;
    auto staleAttempt=T::BuildRecipientAllocation(staleA);
    assert(staleAttempt && Submit(*staleAttempt)==R::PreconditionRejected);
    assert(Submit(*staleAttempt,true)==R::Uncertain);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt)=0"));
    auto foreign=a; foreign.account=43;
    auto foreignPlan=T::BuildRecipientAllocation(foreign);
    assert(foreignPlan && Submit(*foreignPlan)==R::PreconditionRejected);
    auto planA=T::BuildRecipientAllocation(a), planB=T::BuildRecipientAllocation(b);
    assert(planA && planB && Submit(*planA)==R::VerifiedCommit && Submit(*planB)==R::VerifiedCommit);
    auto aid=RecipientId(a),bid=RecipientId(b);
    assert(aid && bid && aid!=bid);
    assert(Submit(*planA)==R::PreconditionRejected && RecipientId(a)==aid);
    auto changed=a; changed.freshStart="not-the-original-start";
    auto changedPlan=T::BuildRecipientAllocation(changed);
    assert(changedPlan && Submit(*changedPlan)==R::PreconditionRejected && !RecipientId(changed));
    T::OccurrenceCompletion done{s,id,101,std::string("\0proof\xFF",7)};
    auto wrong=done; wrong.start.realmRevision=3;
    auto wrongPlan=T::BuildOccurrenceCompletion(wrong);
    assert(wrongPlan && Submit(*wrongPlan)==R::PreconditionRejected && Submit(*wrongPlan,true)==R::Uncertain);
    assert(Lookup(s)==id);
    T::RecipientCredit creditA{a,done,aid,102,std::string("\0credit\xFF",8)};
    auto ca=T::BuildRecipientCredit(creditA);
    assert(ca && Submit(*ca)==R::PreconditionRejected); // occurrence not complete
    auto complete=T::BuildOccurrenceCompletion(done);
    assert(complete && Submit(*complete)==R::VerifiedCommit);
    assert(Submit(*complete)==R::PreconditionRejected && Predicate(complete->committedProof));
    assert(Submit(*plan)==R::PreconditionRejected && !Lookup(s));
    auto staleCredit=creditA; staleCredit.start.accountRevision=4;
    auto staleC=T::BuildRecipientCredit(staleCredit);
    assert(staleC && Submit(*staleC)==R::PreconditionRejected && Submit(*staleC,true)==R::Uncertain);
    assert(Submit(*ca)==R::VerifiedCommit && Submit(*ca)==R::PreconditionRejected);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=0)=1"));
    T::RecipientCredit creditB{b,done,bid,103,"second-recipient"};
    auto cb=T::BuildRecipientCredit(creditB);
    assert(cb && Submit(*cb)==R::VerifiedCommit && Submit(*cb)==R::PreconditionRejected);
    assert(Predicate("(SELECT COUNT(*) FROM ip_alt_trusted_occurrence)=1 AND"
        " (SELECT COUNT(*) FROM ip_alt_trusted_attempt WHERE state=1 AND revision=2)=2 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_authority)=0 AND"
        " (SELECT COUNT(*) FROM ip_alt_natural_event)=0"));
    std::puts("PASS native occurrence and separate recipient allocation, exact binary credit, stale/conflicting refusal, independent pending credit; zero earned authority");
}
int main(int argc,char** argv)
{
    if (argc!=2 || !Env("RUNNER_ENVIRONMENT","github-hosted") ||
        !Env("GITHUB_REPOSITORY","CosmicCuddle/azerothcore-wotlk") ||
        !Env("GITHUB_REF","refs/heads/test/alt-progression-disposable-mysql-20261216") || !Safe(argv[1])) return 2;
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],1,1);
    if (CharacterDatabase.Open()) {MySQL::Library_End(); return 2;}
    Test();
    CharacterDatabase.Close(); MySQL::Library_End(); return 0;
}
