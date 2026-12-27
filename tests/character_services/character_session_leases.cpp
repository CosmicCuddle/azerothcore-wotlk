// Isolated owner-thread policy tests; no runtime database adapter.
#include "../../src/server/database/Database/CharacterSessionLeases.h"
#include "../../src/server/database/Database/CharacterLoginSubmission.h"
#include "../../src/server/game/Server/CharacterOwnerCallbackContext.h"
#include <cassert>
#include "../../src/server/game/Entities/Player/PersonalXPAwardCap.h"
#include <limits>
#include <thread>
using namespace Acore::CharacterWriteOrdering;

// Exercise the exact helper called by Player::GiveXP on the reduced path.
// Synthetic thresholds/level callbacks; not a live Player or quest test.
static void CheckPersonalXPCap()
{
    using Acore::PersonalXPAwardCap::Apply;
    std::uint32_t level=59, threshold=100, calls=0;
    bool veto=false;
    auto readLevel=[&]{return level;};
    auto readThreshold=[&]{return threshold;};
    auto grant=[&](std::uint32_t target){++calls; if (!veto) level=target;};
    auto award=[&](std::uint32_t current,std::uint32_t xp,std::uint32_t bonus,std::uint32_t cap)
    {return Apply(current,xp,bonus,cap,readLevel,readThreshold,grant);};
    assert(award(20,30,10,60)==60 && level==59 && calls==0);
    assert(award(90,10,0,60)==0 && level==60 && calls==1);
    assert(award(0,900,900,60)==0 && level==60 && calls==1);
    level=69; calls=0;
    assert(award(99,std::numeric_limits<std::uint32_t>::max(),
        std::numeric_limits<std::uint32_t>::max(),70)==0 && level==70 && calls==1);
    level=57; calls=0;
    assert(award(0,150,150,60)==0 && level==60 && calls==3);
    level=57; calls=0;
    assert(award(0,175,30,60)==5 && level==59 && calls==2);
    level=59; calls=0; veto=true;
    assert(award(80,1000,0,60)==99 && level==59 && calls==1);
    veto=false; threshold=0; calls=0;
    assert(award(0,1000,0,60)==0 && level==59 && calls==0);
    level=19; threshold=100; calls=0;
    assert(award(0,999,0,20)==0 && level==20 && calls==1);
}

int main()
{
    CheckPersonalXPCap();
    // Scope is thread-local, exact attachment and generation bound, and
    // nested direct/map dispatch masks rather than inherits authority.
    int session=0, player=0, other=0;
    assert(!OwnerCallbackContext::Matches(&session,&player,1));
    {
        OwnerCallbackContext::Scope world(&session,&player,1);
        assert(OwnerCallbackContext::Matches(&session,&player,1));
        assert(!OwnerCallbackContext::Matches(&other,&player,1));
        assert(!OwnerCallbackContext::Matches(&session,&other,1));
        assert(!OwnerCallbackContext::Matches(&session,&player,2));
        std::thread wrong([&] { assert(!OwnerCallbackContext::Matches(&session,&player,1)); });
        wrong.join();
        {
            OwnerCallbackContext::Scope direct(nullptr,nullptr,0);
            assert(!OwnerCallbackContext::Matches(&session,&player,1));
        }
        assert(OwnerCallbackContext::Matches(&session,&player,1));
    }
    assert(!OwnerCallbackContext::Matches(&session,&player,1));
    SessionLeases leases(2);
    SessionIdentity a{10,42,100}, next{10,42,101}, b{20,42,102};
    SnapshotIdentity sa{a,1,800}, sb{b,2,801}, sn{next,3,802};
    assert(leases.BeginLoad(a) && !leases.BeginLoad(next));
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    assert(!leases.Admit({sa,true,true})); // no pre-query admission
    assert(!leases.AuthorizeSnapshot({{a,0,800},true,true,true}));
    assert(!leases.AuthorizeSnapshot({{a,1,0},true,true,true}));
    assert(!leases.AuthorizeSnapshot({sa,false,true,true}));
    assert(!leases.AuthorizeSnapshot({sa,true,false,true}));
    assert(!leases.AuthorizeSnapshot({sa,true,true,false}));
    assert(leases.AuthorizeSnapshot({sa,true,true,true}));
    assert(!leases.AuthorizeSnapshot({sa,true,true,true})); // one submission
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    assert(!leases.HoldPurchase(a,1,700));
    assert(!leases.Admit({{next,1,800},true,true}));
    assert(!leases.Admit({{{10,43,100},1,800},true,true}));
    assert(!leases.Admit({{a,2,800},true,true}));
    assert(!leases.Admit({{a,1,801},true,true}));
    assert(!leases.Admit({sa,false,true}));
    assert(!leases.Admit({sa,true,false}));
    std::thread wrongThread([&] { assert(!leases.Admit({sa,true,true})); });
    wrongThread.join();
    assert(leases.Admit({sa,true,true}));
    assert(!leases.Admit({sa,true,true})); // replayed holder
    assert(!leases.MayAdmitOrdinaryWork(a,1)); // construction is not active
    assert(!leases.HoldPurchase(a,1,700));
    assert(!leases.ConfirmPlayerAttached(sa,false,true));
    assert(!leases.ConfirmPlayerAttached(sa,true,false));
    assert(!leases.ConfirmPlayerAttached({a,1,801},true,true));
    assert(leases.ConfirmPlayerAttached(sa,true,true));
    assert(!leases.ConfirmPlayerAttached(sa,true,true));
    assert(leases.MayAdmitOrdinaryWork(a,1));
    assert(!leases.MayAdmitOrdinaryWork(next,1));
    assert(leases.HoldPurchase(a,1,700));
    assert(!leases.HoldPurchase(a,1,701));
    assert(!leases.MayAdmitOrdinaryWork(a,1));
    assert(leases.BeginLoad(b));
    assert(leases.AuthorizeSnapshot({sb,true,true,true}));
    assert(leases.Admit({sb,true,true}));
    assert(leases.ConfirmPlayerAttached(sb,true,true));
    assert(leases.MayAdmitOrdinaryWork(b,2));
    assert(leases.BeginClose(a) && !leases.BeginLoad(next));
    assert(!leases.MayPrepareFinalSave(a,1));
    assert(!leases.Retire({a,1,true,true,true,true}));
    using O=MutationOutcome;
    assert(!leases.ResolvePurchase({next,1,700,4,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolvePurchase({a,2,700,5,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolvePurchase({a,1,701,4,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolvePurchase({a,1,700,4,O::VerifiedCommit,true,false,true}));
    assert(!leases.ResolvePurchase({a,1,700,3,O::VerifiedCommit,true,true,true}));
    assert(!leases.ClaimPurchaseReconciliation(next,1,700));
    assert(!leases.ClaimPurchaseReconciliation(a,2,700));
    assert(!leases.ClaimPurchaseReconciliation(a,1,701));
    std::thread wrongReconcile([&] { assert(!leases.ClaimPurchaseReconciliation(a,1,700)); });
    wrongReconcile.join();
    assert(!leases.ResolvePurchase({a,1,700,4,O::VerifiedCommit,true,true,true})); // no local claim
    assert(leases.ClaimPurchaseReconciliation(a,1,700));
    assert(!leases.ClaimPurchaseReconciliation(a,1,700));
    assert(!leases.MayPrepareFinalSave(a,1));
    assert(!leases.ResolvePurchase({a,1,700,4,O::VerifiedCommit,true,true,true})); // started is not completed
    assert(!leases.CompletePurchaseReconciliation(next,1,700,O::VerifiedCommit));
    assert(!leases.CompletePurchaseReconciliation(a,2,700,O::VerifiedCommit));
    assert(!leases.CompletePurchaseReconciliation(a,1,701,O::VerifiedCommit));
    std::thread wrongComplete([&] { assert(!leases.CompletePurchaseReconciliation(a,1,700,O::VerifiedCommit)); });
    wrongComplete.join();
    assert(leases.CompletePurchaseReconciliation(a,1,700,O::VerifiedCommit));
    assert(!leases.CompletePurchaseReconciliation(a,1,700,O::VerifiedNoEffect));
    assert(!leases.ResolvePurchase({a,1,700,3,O::VerifiedNoEffect,true,true,true}));
    assert(leases.ResolvePurchase({a,1,700,4,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolvePurchase({a,1,700,4,O::VerifiedCommit,true,true,true}));
    assert(!leases.MayAdmitOrdinaryWork(a,4));
    assert(!leases.MayPrepareFinalSave(a,1));
    assert(leases.MayPrepareFinalSave(a,4));
    assert(leases.HoldSave(a,4,710,true));
    assert(leases.HasFinalSaveHold(a,4,710));
    assert(!leases.HasFinalSaveHold(a,4,711));
    assert(!leases.HasOrdinarySaveHold(a,4,710));
    assert(!leases.HasCommittedFinalSave(a,4));
    assert(!leases.HoldSave(a,4,711,true));
    assert(!leases.Retire({a,4,true,true,true,true}));
    assert(!leases.ResolveSave({next,4,710,5,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolveSave({a,4,710,6,O::VerifiedCommit,true,true,true}));
    assert(!leases.ResolveSave({a,4,710,5,O::VerifiedCommit,true,false,true}));
    assert(leases.ResolveSave({a,4,710,5,O::VerifiedNoEffect,true,true,true}));
    assert(!leases.MayPrepareFinalSave(a,4));
    assert(leases.HoldSave(a,5,711,true)); // fresh, explicit save after reconciliation
    assert(leases.ResolveSave({a,5,711,6,O::VerifiedCommit,true,true,true}));
    assert(leases.HasCommittedFinalSave(a,6));
    assert(!leases.HasCommittedFinalSave(a,5));
    assert(!leases.HasFinalSaveHold(a,5,711));
    assert(!leases.MayAdmitOrdinaryWork(a,6));
    assert(!leases.MayPrepareFinalSave(a,6)); // no repeat committed final save
    assert(!leases.Retire({a,5,true,true,true,true}));
    assert(!leases.Retire({a,6,false,true,true,true}));
    assert(!leases.Retire({a,6,true,true,true,false})); // still attached
    assert(leases.Retire({a,6,true,true,true,true}));
    assert(leases.BeginLoad(next));
    assert(!leases.Admit({sa,true,true})); // old holder callback
    assert(leases.AuthorizeSnapshot({sn,true,true,true}));
    assert(leases.BeginClose(next)); // disconnect during pending holder
    assert(!leases.Admit({sn,true,true}));
    assert(!leases.MayPrepareFinalSave(next,3)); // never loaded a Player
    assert(!leases.Retire({next,0,true,true,true,true}));
    assert(!leases.Retire({next,3,true,false,true,true})); // holder not drained
    assert(!leases.Retire({next,3,true,true,false,true})); // claim not released
    assert(leases.Retire({next,3,true,true,true,true}));
    SessionIdentity cancel{10,42,103};
    assert(leases.BeginLoad(cancel));
    assert(leases.BeginClose(cancel)); // cancellation before authorization
    assert(!leases.AuthorizeSnapshot({{cancel,4,803},true,true,true}));
    assert(!leases.Retire({cancel,0,true,true,false,true}));
    assert(leases.Retire({cancel,0,true,true,true,true}));
    SessionIdentity failedLoad{10,42,105};
    SnapshotIdentity failedSnapshot{failedLoad,6,805};
    assert(leases.BeginLoad(failedLoad));
    assert(leases.AuthorizeSnapshot({failedSnapshot,true,true,true}));
    assert(leases.Admit({failedSnapshot,true,true}));
    assert(leases.BeginClose(failedLoad)); // LoadFromDB failed
    assert(!leases.ConfirmPlayerAttached(failedSnapshot,true,true));
    assert(!leases.MayPrepareFinalSave(failedLoad,6));
    assert(!leases.Retire({failedLoad,6,true,false,true,true})); // init writes not drained
    assert(!leases.Retire({failedLoad,6,true,true,true,false})); // detach not verified
    assert(leases.Retire({failedLoad,6,true,true,true,true}));
    assert(leases.HoldSave(b,2,800,false));
    assert(!leases.MayAdmitOrdinaryWork(b,2));
    assert(!leases.HoldPurchase(b,2,801));
    assert(!leases.ResolveSave({b,2,800,3,O::VerifiedCommit,true,true,false}));
    assert(leases.ResolveSave({b,2,800,3,O::VerifiedCommit,true,true,true}));
    assert(!leases.MayAdmitOrdinaryWork(b,2) && leases.MayAdmitOrdinaryWork(b,3));
    assert(leases.HoldPurchase(b,3,801));
    assert(!leases.HoldSave(b,3,802,false));
    assert(!leases.ResolvePurchase({b,3,801,6,O::VerifiedNoEffect,true,true,true}));
    assert(!leases.ResolvePurchase({b,3,801,5,O::VerifiedNoEffect,true,true,true}));
    assert(leases.ClaimPurchaseReconciliation(b,3,801));
    assert(!leases.ResolvePurchase({b,3,801,5,O::VerifiedNoEffect,true,true,true}));
    assert(leases.CompletePurchaseReconciliation(b,3,801,O::VerifiedNoEffect));
    assert(leases.ResolvePurchase({b,3,801,5,O::VerifiedNoEffect,true,true,true}));
    assert(leases.MayAdmitOrdinaryWork(b,5));
    assert(leases.HoldPurchase(b,5,803));
    assert(leases.ClaimPurchaseReconciliation(b,5,803));
    assert(!leases.ClaimPurchaseReconciliation(b,5,803));
    assert(!leases.ResolvePurchase({b,5,803,7,O::VerifiedNoEffect,true,true,true}));
    assert(leases.CompletePurchaseReconciliation(b,5,803,O::VerifiedNoEffect));
    assert(leases.ResolvePurchase({b,5,803,7,O::VerifiedNoEffect,true,true,true}));
    SessionIdentity shutdown{10,42,104};
    SnapshotIdentity ss{shutdown,5,804};
    assert(leases.BeginLoad(shutdown));
    assert(leases.AuthorizeSnapshot({ss,true,true,true}));
    assert(leases.CloseAdmission() && !leases.Drained());
    assert(!leases.Admit({ss,true,true})); // shutdown before callback
    assert(!leases.BeginLoad(a));
    assert(!leases.MayAdmitOrdinaryWork(b,2));
    assert(leases.BeginClose(shutdown));
    assert(!leases.MayPrepareFinalSave(shutdown,5));
    assert(leases.Retire({shutdown,5,true,true,true,true}));
    assert(leases.BeginClose(b));
    assert(leases.Retire({b,7,true,true,true,true}) && leases.Drained());

    // One-shot runtime submission identity, including account-shared
    // sessions, reloaded mode, canceled holder and successor.
    LoginSubmissionOwner human, bot;
    LoginSubmission old, nextHolder, legacy;
    assert(human.Begin(old,LoginReadMode::ExperimentalSnapshot));
    assert(!human.Begin(nextHolder,LoginReadMode::Legacy));
    assert(!bot.Begin(old,LoginReadMode::Legacy));
    assert(!bot.Consume(old) && human.HasPending());
    assert(human.Consume(old)==LoginReadMode::ExperimentalSnapshot);
    assert(!human.Consume(old) && !human.Begin(old,LoginReadMode::Legacy));
    assert(human.Begin(nextHolder,LoginReadMode::ExperimentalSnapshot));
    assert(human.Cancel() && !human.Cancel());
    assert(human.Begin(legacy,LoginReadMode::Legacy));
    assert(!human.Consume(nextHolder) && human.HasPending());
    assert(!bot.Begin(nextHolder,LoginReadMode::ExperimentalSnapshot));
    assert(human.Consume(legacy)==LoginReadMode::Legacy);
    assert(!human.HasPending() && !human.Consume(legacy));
}
