#include "ManagedRepairConfirmation.h"
#include <cassert>
#include <cstdio>
struct Quote
{
    std::uint64_t request=0,attachmentGeneration=7;
    struct { std::uint64_t npc=123; std::uint32_t cost=250; } preimage;
};
int main()
{
    using Offer=Acore::CharacterWriteOrdering::ManagedRepairConfirmation<Quote>;
    Offer offers;
    auto t=Offer::Clock::time_point{};
    Quote q;
    assert(!offers.Stage(q,0,t));
    q.request=999;
    assert(!offers.Stage(q,80,t));
    q.request=0;
    auto first=offers.Stage(q,80,t);
    assert(first==1);
    assert(!offers.Take(first,7,123,t)); // validation not yet published
    assert(!offers.Published(first,7,123,t));
    assert(!offers.Publish(first+1,t));
    assert(offers.Publish(first,t));
    assert(!offers.Publish(first,t));
    assert(offers.Published(first,7,123,t));
    assert(!offers.Published(first,8,123,t));
    assert(!offers.Published(first,7,124,t));
    assert(!offers.Published(first,7,123,t+Offer::Lifetime));
    q.preimage.cost=500;
    assert(offers.Preview(first)->preimage.cost==250);
    assert(!offers.Take(first+1,7,123,t));
    assert(!offers.Take(first,8,123,t));
    assert(!offers.Take(first,7,124,t));
    auto consumed=offers.Take(first,7,123,t+Offer::Lifetime-std::chrono::milliseconds(1));
    assert(consumed && consumed->operation==80 && consumed->quote->preimage.cost==250);
    assert(!offers.Take(first,7,123,t));
    assert(!offers.Published(first,7,123,t));
    auto second=offers.Stage(q,81,t);
    assert(second==2);
    assert(offers.Publish(second,t));
    assert(!offers.Take(second,7,123,t+Offer::Lifetime));
    assert(!offers.Preview(second));
    auto third=offers.Stage(q,82,t);
    auto fourth=offers.Stage(q,83,t);
    assert(third==3 && fourth==4);
    assert(!offers.Publish(third,t));
    assert(offers.Publish(fourth,t));
    assert(!offers.Take(third,7,123,t));
    offers.Clear();
    assert(!offers.Take(fourth,7,123,t));
    assert(!offers.Published(fourth,7,123,t));
    q.attachmentGeneration=8;
    auto fifth=offers.Stage(q,84,t);
    assert(fifth==5 && !offers.Take(fifth,7,123,t));
    assert(offers.Publish(fifth,t));
    assert(offers.Take(fifth,8,123,t));
    auto sixth=offers.Stage(q,85,t);
    assert(!offers.Publish(sixth,t+Offer::Lifetime));
    assert(!offers.Take(sixth,8,123,t));
    auto seventh=offers.Stage(q,86,t);
    assert(offers.Publish(seventh,t));
    // The caller's replacement entry invalidates before a later refusal.
    offers.Clear();
    assert(!offers.Stage(q,0,t));
    assert(!offers.Published(seventh,8,123,t));
    assert(!offers.Take(seventh,8,123,t));
    std::puts("PASS immutable one-use repair confirmation, published display, failed replacement, expiry and attachment invalidation");
}
