// CosmicCuddle: standalone owner-thread mutation acknowledgement tests.
#include "../../src/server/game/Entities/Player/AltProgressionRewardDirtySnapshot.h"
#include <cassert>
#include <cstdio>
namespace D=Acore::AltProgressionRewardDirty;
int main()
{
    D::Owner owner{72002,42,9},successor{72002,42,10},foreign{72003,42,9},wrongAccount{72002,43,9};
    D::Tracker tracker(owner);
    using M=D::Mutation;
    using O=D::SaveOutcome;
    assert(!tracker.Changed(successor,8743,M::InsertIgnore));
    assert(!tracker.Changed(wrongAccount,8743,M::InsertIgnore));
    assert(!tracker.Changed(owner,0,M::InsertIgnore));
    assert(!tracker.Capture(owner,66004,8743));
    assert(tracker.Changed(owner,8743,M::InsertIgnore));
    assert(tracker.Changed(owner,66004,M::InsertIgnore));
    assert(tracker.Changed(owner,66005,M::InsertIgnore));
    assert(!tracker.Capture(owner,66004,66004));
    assert(!tracker.Capture(owner,66004,66005));
    assert(!tracker.Capture(owner,66000,8743));
    auto snap=tracker.Capture(owner,66004,8743);
    assert(snap && snap->Count()==2 && tracker.Current(owner,*snap));
    for (auto outcome:{O::Unavailable,O::Busy,O::PreconditionRejected,O::Uncertain})
        assert(!tracker.Acknowledge(owner,*snap,outcome).count && tracker.Current(owner,*snap));
    for (auto other:{successor,foreign,wrongAccount})
        assert(!tracker.Acknowledge(other,*snap,O::VerifiedCommit).count && !tracker.Current(other,*snap));
    // A recreated tracker with identical owner and version is not the
    // original instance. Its new mutations cannot be acknowledged.
    D::Tracker replacement(owner);
    assert(replacement.Changed(owner,8743,M::InsertIgnore));
    assert(replacement.Changed(owner,66004,M::InsertIgnore));
    assert(!replacement.Current(owner,*snap) &&
        !replacement.Acknowledge(owner,*snap,O::VerifiedCommit).count);
    // Identical-value replacement must remain dirty.
    assert(tracker.Changed(owner,8743,M::InsertIgnore) && !tracker.Current(owner,*snap));
    auto ack=tracker.Acknowledge(owner,*snap,O::VerifiedCommit);
    assert(ack.count==1 && ack.quests[0]==66004);
    assert(!tracker.Acknowledge(owner,*snap,O::VerifiedCommit).count);
    assert(tracker.Capture(owner,66005,8743));
    // Deletion is not a positive reward insertion.
    assert(tracker.Changed(owner,66004,M::Delete));
    assert(!tracker.Capture(owner,66004,8743));
    assert(tracker.Changed(owner,66004,M::InsertIgnore));
    auto second=tracker.Capture(owner,66004,8743);
    assert(second && tracker.ConsumedByLegacySave(owner,8743));
    assert(!tracker.Current(owner,*second) && !tracker.Capture(owner,66004,8743));
    // Absence after legacy submission is not proof of earlier durability.
    assert(tracker.Changed(owner,8743,M::InsertIgnore));
    assert(!tracker.Current(owner,*second));
    ack=tracker.Acknowledge(owner,*second,O::VerifiedCommit);
    assert(ack.count==1 && ack.quests[0]==66004);
    auto unrelated=tracker.Capture(owner,66005,8743);
    assert(unrelated && tracker.Current(owner,*unrelated));
    ack=tracker.Acknowledge(owner,*unrelated,O::VerifiedCommit);
    assert(ack.count==2 && ack.quests[0]==8743 && ack.quests[1]==66005);
    assert(!tracker.Acknowledge(owner,*unrelated,O::VerifiedCommit).count);
    assert(tracker.Changed(owner,66004,M::InsertIgnore));
    auto marker=tracker.Capture(owner,66004,std::nullopt);
    assert(marker && marker->Count()==1);
    tracker.Detach();
    assert(!tracker.Current(owner,*marker) && !tracker.Changed(owner,66004,M::InsertIgnore));
    assert(!tracker.Acknowledge(owner,*marker,O::VerifiedCommit).count);
    D::Tracker next(successor);
    assert(next.Changed(successor,66004,M::InsertIgnore));
    assert(!next.Acknowledge(successor,*marker,O::VerifiedCommit).count);
    assert(next.Capture(successor,66004,std::nullopt));
    std::puts("PASS finite rewarded dirty snapshot: exact owner, same-value replacement, legacy consumption, unrelated rows, verified-only acknowledgement, detach/replay refusal");
}
