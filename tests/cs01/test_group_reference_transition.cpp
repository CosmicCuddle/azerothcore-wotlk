// Controlled publication-gap reproducer for Core #264.
// Compile actual GroupReference.cpp, with the #265 fixture scalar/Player
// headers and the test-only Group.h in group_transition_stubs.
// This characterizes the existing gap; successful execution is NOT a fix.
#include "Group.h"
#include "Player.h"
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
using Guids = std::vector<std::uint64_t>;
unsigned checks = 0;
void check(bool b) { if (!b) std::abort(); ++checks; }
void snapshot(GroupReference const& ref, Guids expected) {
    auto got = ref.SnapshotConnectedMemberGuids();
    check(got && *got == expected);
}
Guids native(Group& group) {
    Guids result;
    for (auto* r = group.GetFirstMember(); r; r = r->next())
        result.push_back(r->GetSource()->GetGUID().GetRawValue());
    std::sort(result.begin(),result.end());
    return result;
}
int main() {
    Group a, b;
    Player moving(10), peerA(20), peerB(30);
    moving.active.link(&a,&moving);
    peerA.active.link(&a,&peerA);
    peerB.active.link(&b,&peerB);
    std::mutex mutex;
    std::condition_variable cv;
    bool paused=false, resume=false;
    for (unsigned i=0;i<128;++i) {
        snapshot(moving.active,{10,20});
        paused=false; resume=false;
        b.afterInsert=[&] {
            std::unique_lock<std::mutex> guard(mutex);
            paused=true;
            cv.notify_all();
            cv.wait(guard,[&]{return resume;});
        };
        std::thread writer([&]{moving.active.link(&b,&moving);});
        {
            std::unique_lock<std::mutex> guard(mutex);
            cv.wait(guard,[&]{return paused;});
            // Writer is parked after inserting native reference, before Publish.
            // The mutex handoff makes the native oracle read safe at this point.
            check(moving.active.getTarget()==&b);
            check(native(b)==Guids({10,30}));
            snapshot(moving.active,{});
            snapshot(peerB.active,{30});
            snapshot(peerA.active,{20});
            resume=true;
        }
        cv.notify_all();
        writer.join();
        snapshot(moving.active,{10,30});
        snapshot(peerB.active,{10,30});
        check(native(b)==Guids({10,30}));
        moving.active.link(&a,&moving);
        snapshot(moving.active,{10,20});
    }
    std::cout << checks << " transition observations; 128 controlled publication gaps reproduced\n";
}
