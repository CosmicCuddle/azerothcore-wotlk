// Deferred C++ source tests; no native build authorized.
#include "../../src/server/database/Database/CharacterWriteOrdering.h"
#include "../../src/server/game/Server/ControlledRelogOffer.h"
#include "../../src/server/game/Entities/Player/PersonalXPAwardCap.h"
#include <cassert>
#include <atomic>
#include <thread>
using namespace Acore::CharacterWriteOrdering;

int main()
{
    // Exercise the actual reduced-cap award loop, including oversized
    // awards, bonus XP, no banked overflow, and a rejected level grant.
    for (uint32_t cap : {60u,70u})
    {
        uint32_t level=cap-1;
        unsigned grants=0;
        auto remaining=Acore::PersonalXPAwardCap::Apply(900,4000,8000,cap,
            [&]{return level;},[]{return 1000u;},
            [&](uint32_t target){level=target;++grants;});
        assert(level==cap && grants==1 && remaining==0);
        remaining=Acore::PersonalXPAwardCap::Apply(0,4000,8000,cap,
            [&]{return level;},[]{return 1000u;},
            [&](uint32_t target){level=target;++grants;});
        assert(level==cap && grants==1 && remaining==0);
        level=cap-1;
        remaining=Acore::PersonalXPAwardCap::Apply(900,4000,0,cap,
            [&]{return level;},[]{return 1000u;},[](uint32_t){});
        assert(level==cap-1 && remaining==999);
    }
    // The largest possible award cannot wrap its RaF bonus or XP packet.
    namespace XP=Acore::PersonalXPAwardCap;
    constexpr uint32_t maxXP=std::numeric_limits<uint32_t>::max();
    static_assert(XP::RecruitBonus(maxXP)==8589934590ULL);
    static_assert(XP::DisplayBonus(maxXP,XP::RecruitBonus(maxXP))==0);
    static_assert(XP::DisplayBonus(100,XP::RecruitBonus(100))==200);
    assert(XP::ClampFavoredAward(float(maxXP)*1.05f)==maxXP);
    assert(XP::ClampFavoredAward(105.0f)==105);
    uint32_t rafLevel=59;
    assert(XP::Apply(0,maxXP,XP::RecruitBonus(maxXP),60,
        [&]{return rafLevel;},[]{return 1000u;},
        [&](uint32_t target){rafLevel=target;})==0 && rafLevel==60);
    ControlledRelogNotice notice;
    using Notice=ControlledRelogNotice::Outcome;
    notice.Stage(123,5,10,20,Notice::Settled);
    auto outcome=notice.Take(6,10,20);
    assert(outcome && outcome->operation==123 && outcome->outcome==Notice::Settled);
    assert(!notice.Take(6,10,20));
    notice.Stage(124,5,10,20,Notice::Refused);
    assert(!notice.Take(6,11,20) && !notice.Take(6,10,20));
    notice.Stage(124,5,10,20,Notice::Refused);
    assert(!notice.Take(7,10,20));
    notice.Stage(124,5,10,20,Notice::Refused);
    assert(!notice.Take(6,10,21));
    notice.Stage(124,5,10,20,Notice::Refused);
    auto refused=notice.Take(6,10,20);
    assert(refused && refused->outcome==Notice::Refused);
    notice.Stage(0,5,10,20,Notice::Settled);
    assert(!notice.Take(6,10,20));
    ControlledRelogOffer offer;
    auto now=ControlledRelogOffer::Clock::time_point{};
    auto first=offer.Stage(1,100,200,300,0,now);
    assert(first && offer.Confirm(first,1,100,200,300,0,now));
    auto confirmed=offer.TakeConfirmed(1,100,200,300,now);
    assert(confirmed && confirmed->sequence==first && confirmed->generation==1 &&
        confirmed->guid==100 && confirmed->account==200 && confirmed->npc==300 && confirmed->service==0);
    assert(confirmed->MatchesBeforeDetach(1,100,200,300,now+std::chrono::seconds(29)));
    assert(!confirmed->MatchesBeforeDetach(1,100,200,300,now+std::chrono::seconds(30)));
    assert(!confirmed->MatchesBeforeDetach(2,100,200,300,now));
    assert(!confirmed->MatchesBeforeDetach(1,101,200,300,now));
    assert(!confirmed->MatchesBeforeDetach(1,100,201,300,now));
    assert(!confirmed->MatchesBeforeDetach(1,100,200,301,now));
    assert(!offer.TakeConfirmed(1,100,200,300,now));
    auto second=offer.Stage(1,100,200,300,1,now);
    assert(second!=first && !offer.Confirm(first,1,100,200,300,1,now));
    auto third=offer.Stage(1,100,200,300,1,now);
    assert(!offer.Confirm(third,2,100,200,300,1,now));
    auto fourth=offer.Stage(1,100,200,300,1,now);
    assert(!offer.Confirm(fourth,1,100,200,301,1,now));
    auto fifth=offer.Stage(1,100,200,300,1,now);
    assert(!offer.Confirm(fifth,1,100,200,300,0,now));
    auto sixth=offer.Stage(1,100,200,300,1,now);
    assert(!offer.Confirm(sixth,1,100,200,300,1,now+std::chrono::seconds(30)));
    auto seventh=offer.Stage(1,100,200,300,1,now);
    assert(offer.Confirm(seventh,1,100,200,300,1,now));
    assert(!offer.Take(1,100,201,300,now));
    auto eighth=offer.Stage(1,100,200,300,1,now);
    assert(offer.Confirm(eighth,1,100,200,300,1,now));
    assert(!offer.Confirm(eighth,1,100,200,300,1,now));
    assert(!offer.Take(1,100,200,300,now));
    Queue q(8,4);
    assert(!q.Admit({}) && !q.Admit({0}) && !q.Admit({1,2,3,4,5}));
    auto a = q.Admit({10});
    auto b = q.Admit({20,10,10});
    auto c = q.Admit({20});
    auto d = q.Admit({30});
    assert(a && b && c && d);
    assert(q.TakeReady() == a);
    assert(q.TakeReady() == d);
    assert(!q.TakeReady());
    assert(q.DatabaseFinished(*a,DatabaseOutcome::Unknown));
    assert(q.State(*a) == Phase::Uncertain);
    assert(!q.Delivered(*a,true));
    assert(!q.DatabaseFinished(*a,DatabaseOutcome::Committed));
    assert(q.DatabaseFinished(*d,DatabaseOutcome::Committed));
    assert(q.Delivered(*d,true));
    assert(!q.TakeReady());
    assert(q.Reconciled(*a,ReconciledOutcome::VerifiedCommit));
    assert(!q.TakeReady()); // delivery still holds
    assert(q.Delivered(*a,false));
    assert(q.State(*a) == Phase::Uncertain && !q.TakeReady());
    assert(q.Reconciled(*a,ReconciledOutcome::VerifiedCommit));
    assert(q.Delivered(*a,true));
    assert(q.TakeReady() == b && !q.TakeReady());
    assert(q.DatabaseFinished(*b,DatabaseOutcome::NotCommitted));
    assert(q.Delivered(*b,true));
    assert(q.TakeReady() == c);
    q.CloseAdmission();
    assert(!q.Admit({50}) && !q.Drained());
    assert(q.DatabaseFinished(*c,DatabaseOutcome::Committed));
    assert(q.Delivered(*c,true) && q.Drained());
    assert(!q.Delivered(*c,true));
    Queue capped(1,1);
    assert(capped.Admit({1}) && !capped.Admit({2}));
    // Competing consumers cannot dispatch a shared key simultaneously.
    Queue concurrent(4,2);
    auto x = concurrent.Admit({1,2}), y = concurrent.Admit({2});
    std::atomic<unsigned> dispatched{0};
    auto claim = [&] { if (concurrent.TakeReady()) ++dispatched; };
    std::thread one(claim), two(claim);
    one.join(); two.join();
    assert(dispatched == 1 && concurrent.State(*x) == Phase::Running);
    assert(concurrent.State(*y) == Phase::Queued);
}
