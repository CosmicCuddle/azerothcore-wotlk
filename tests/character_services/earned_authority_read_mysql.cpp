// CosmicCuddle: independent real ResultSet test of DEV-04 read-only adapter.
// Disposable synthetic schema ONLY; no certification or gameplay caller.
#include "DatabaseEnv.h"
#include "QueryResult.h"
#include "Field.h"
#include "MySQLThreading.h"
#include "IndividualProgressionEarnedAuthorityReadSql.h"
#include "IndividualProgressionEarnedEvidencePredicate.h"
#include <fstream>
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <cstdio>
#include <string_view>

namespace A=IndividualProgressionEarnedAuthority;
namespace R=A::ReadSql;
namespace E=A::EvidencePredicate;
static bool Env(char const* key,std::string_view expected)
{
    auto* value=std::getenv(key);
    return value && std::string_view(value)==expected;
}
static bool Safe(std::string_view s)
{
    constexpr std::string_view prefix="127.0.0.1;",suffix=";earnedreader;earnedreader;ip_earned_read_harness";
    if (!s.starts_with(prefix) || !s.ends_with(suffix) || s.size()<=prefix.size()+suffix.size())
        return false;
    auto port=s.substr(prefix.size(),s.size()-prefix.size()-suffix.size());
    unsigned value=0;
    auto result=std::from_chars(port.data(),port.data()+port.size(),value);
    return result.ec==std::errc{} && result.ptr==port.data()+port.size() && value && value<=65535;
}

static void Test()
{
    auto query=[](std::string const& sql){return CharacterDatabase.Query(sql);};
    auto sentinel=query("SELECT DATABASE(),CURRENT_USER()");
    assert(sentinel && sentinel->GetRowCount()==1 &&
        sentinel->Fetch()[0].Get<std::string>()=="ip_earned_read_harness" &&
        sentinel->Fetch()[1].Get<std::string>().starts_with("earnedreader@"));
    auto all=R::Read(query,71001,701,1);
    assert(all && all->size()==3);
    auto const& buyer=(*all)[0];
    auto const& earned=(*all)[1];
    auto const& paid=(*all)[2];
    assert(buyer.character.guid==71001 && !buyer.natural && !buyer.legacy && buyer.character.markers==0);
    assert(earned.character.guid==71002 && earned.natural && earned.legacy && earned.origins.size()==2);
    assert(earned.natural->revision==9 && earned.legacy->revision==20 &&
        earned.origins[0].key==std::string("\0A\xFF",3) &&
        earned.legacy->auditReference==std::string("\0a",2));
    auto authority=A::EvaluateNatural(earned.character,*earned.natural);
    assert(authority && authority->earnedCeiling==13 && authority->earnedFinalMask==3);
    assert(paid.character.guid==71003 && paid.character.markers==127 && !paid.natural && !paid.legacy);
    auto single=R::Read(query,71002,701,1,true);
    assert(single && single->size()==1 && A::SameEvidenceRead(single->front(),earned));
    assert(!R::Read(query,71001,701,0)); // no approved origin version
    assert(!R::Read(query,71099,701,1)); // missing buyer sentinel
    assert(!R::Read(query,71004,702,1)); // head belongs to prior account
    auto revoked=R::Read(query,71005,703,1);
    assert(revoked && revoked->size()==2 && revoked->front().natural &&
        revoked->front().natural->revoked && revoked->front().origins.size()==1);
    auto sources=A::ProjectEvidenceSources(revoked->front(),71005,703,1);
    assert(sources && sources->natural && sources->natural->earnedCeiling==0 &&
        sources->natural->earnedFinalMask==0 && sources->legacy && sources->legacy->earnedCeiling==7);
    auto other=A::ProjectEvidenceSources(revoked->back(),71009,703,1);
    assert(other && other->natural && other->natural->earnedCeiling==13);
    auto withRevokedAlternative=R::Read(query,71009,703,1);
    assert(withRevokedAlternative && withRevokedAlternative->size()==2);
    auto reverse=R::Read(query,71010,706,1,true);
    assert(reverse && reverse->size()==1);
    auto reverseSources=A::ProjectEvidenceSources(reverse->front(),71010,706,1);
    assert(reverseSources && reverseSources->natural->earnedCeiling==13 &&
        reverseSources->legacy->earnedCeiling==0);
    auto neither=R::Read(query,71011,707,1,true);
    assert(neither && neither->size()==1);
    auto neitherSources=A::ProjectEvidenceSources(neither->front(),71011,707,1);
    assert(neitherSources && neitherSources->natural->earnedCeiling==0 &&
        neitherSources->legacy->earnedCeiling==0);
    assert(!R::Read(query,71012,708,1,true)); // structurally wrong revoked event
    assert(!R::Read(query,71013,709,1,true)); // foreign revoked owner
    assert(!R::Read(query,71006,704,1)); // quest event lacks actual source reward
    auto revokedLegacy=R::Read(query,71007,705,1,true);
    assert(revokedLegacy && revokedLegacy->size()==1 && revokedLegacy->front().legacy &&
        revokedLegacy->front().legacy->revoked);
    std::puts("PASS real read-only ResultSet, exact binary keys, independent revisions, owner/marker/source and missing buyer checks");
    auto exact=E::Exact(71001,701,1,*all);
    auto singleExact=E::Exact(71002,701,1,*single,true);
    auto check=[&](std::optional<std::string> const& sql,bool expected)
    {
        assert(sql);
        auto result=query("SELECT IF("+*sql+",1,0)");
        assert(result && result->GetRowCount()==1 && !result->Fetch()[0].IsNull() &&
            result->Fetch()[0].Get<uint64>()==static_cast<uint64>(expected));
    };
    check(exact,true);
    check(singleExact,true);
    check(E::Exact(71005,703,1,*revoked),true);
    check(E::Exact(71010,706,1,*reverse,true),true);
    check(E::Exact(71011,707,1,*neither,true),true);
    auto revokedChange=*revoked;
    revokedChange[0].natural->revision++;
    check(E::Exact(71005,703,1,revokedChange),false);
    auto bothRevoked=*all;
    bothRevoked[1].natural->revoked=true;
    check(E::Exact(71001,701,1,bothRevoked),false);
    bothRevoked[1].legacy->revoked=true;
    check(E::Exact(71001,701,1,bothRevoked),false);
    std::puts("PASS independent revoked sources, removed markers, unrelated candidate and corrupt/foreign refusal");
    auto changed=*all;
    changed[1].natural->revision++;
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed[1].legacy->revision++;
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed[1].origins[0].key=std::string("\0A\xFE",3);
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed[2].character.markers=63;
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed.pop_back();
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed[0].natural=A::NaturalSnapshot{71001,701,1,false,{}};
    check(E::Exact(71001,701,1,changed),false);
    changed=*all;
    changed[1].origins[1].key=changed[1].origins[0].key;
    assert(!E::Exact(71001,701,1,changed));
    assert(!E::Exact(71099,701,1,*all));
    // Export only the fixed synthetic SELECT for subsequent separate
    // fixture writes by the hosted runner. No executable DML or real data.
    auto* temp=std::getenv("RUNNER_TEMP");
    assert(temp && *temp);
    std::ofstream out(std::string(temp)+"/alt-earned-evidence-predicate.sql");
    out<<"SELECT IF("<<*exact<<",1,0);\n";
    out.close();
    assert(out.good());
    std::puts("PASS exact single and account SQL predicates, changed input/absence rejection");
}

int main(int argc,char** argv)
{
    if (argc!=2 || !Env("RUNNER_ENVIRONMENT","github-hosted") ||
        !Env("GITHUB_REPOSITORY","CosmicCuddle/azerothcore-wotlk") ||
        !Env("GITHUB_REF","refs/heads/test/alt-progression-disposable-mysql-20261216") ||
        !Safe(argv[1])) return 2;
    MySQL::Library_Init();
    CharacterDatabase.SetConnectionInfo(argv[1],1,1);
    if (CharacterDatabase.Open()) {MySQL::Library_End(); return 2;}
    // No prepared writes: this account has SELECT privilege only.
    Test();
    CharacterDatabase.Close(); MySQL::Library_End();
    return 0;
}
