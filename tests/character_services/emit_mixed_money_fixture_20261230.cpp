// Disposable CI only: emit exact production-builder SQL, no database access.
#include "ManagedMixedMoneySql.h"
#include <iostream>
#include <string>
using namespace Acore::CharacterWriteOrdering;
int main(int argc,char** argv)
{
    if (argc!=2) return 2;
    std::string mode=argv[1];
    MixedMoneyPlan p{101,9,{42,1,1000,200,7,5,3,"0123456789ABCDEF0123456789ABCDEF"},
        {43,2,400,50,8,0,0,""}};
    if (mode=="two") { p.second.durableEpoch=6; p.second.revision=4; p.second.claim="FEDCBA9876543210FEDCBA9876543210"; }
    else if (mode!="mixed") return 2;
    using S=ManagedMixedMoneySql;
    if (!S::Valid(p)) return 3;
    auto line=[](char const* k,std::string const& s){std::cout<<k<<'\t'<<s<<'\n';};
    auto group=[&](char const* k,auto const& v){for (auto const& s:v) line(k,s);};
    line("prepare_pre",S::PreparePrecondition(p)); group("prepare",S::Prepare(p));
    line("pending",S::Pending(p)); line("live_pending",S::LivePending(p));
    group("effect",S::Resolve(p,true)); group("noeffect",S::Resolve(p,false));
    line("effect_proof",S::Proof(p,true)); line("noeffect_proof",S::Proof(p,false));
    line("live_pre",S::LiveReleasePrecondition(p)); group("live_release",S::LiveRelease(p)); line("live_proof",S::LiveReleaseProof(p));
    line("stop_effect_pre",S::StoppedReleasePrecondition(p,true)); group("stop_effect",S::StoppedRelease(p,true)); line("stop_effect_proof",S::StoppedReleaseProof(p,true));
    line("stop_noeffect_pre",S::StoppedReleasePrecondition(p,false)); group("stop_noeffect",S::StoppedRelease(p,false)); line("stop_noeffect_proof",S::StoppedReleaseProof(p,false));
    line("startup",S::StartupClearance());
}
