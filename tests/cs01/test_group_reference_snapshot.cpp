#include "GroupReferenceSnapshot.h"
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>

int main()
{
    GroupReferenceSnapshot index;
    std::atomic<unsigned> checks{0};
    auto check = [&](bool yes) { if (!yes) std::abort(); ++checks; };
    int groupA = 0, groupB = 0, active = 0, original = 0, peer = 0, bgPeer = 0;
    auto equal = [&](void const* ref, std::vector<std::uint64_t> expected) {
        auto result = index.Capture(ref);
        return result && *result == expected;
    };
    check(equal(&active, {}));
    index.Publish(&active, &groupA, 10);
    index.Publish(&peer, &groupA, 20);
    check(equal(&active, {10, 20}));
    // BG transition retains the original reference. Duplicate identities
    // are equivalent for the idempotent cooldown erase operation.
    index.Publish(&original, &groupA, 10);
    check(equal(&active, {10, 20}));
    index.Withdraw(&active);
    index.Publish(&active, &groupB, 10);
    index.Publish(&bgPeer, &groupB, 30);
    check(equal(&active, {10, 30}));
    check(equal(&peer, {10, 20}));
    index.Withdraw(&active);
    index.Publish(&active, &groupA, 10);
    index.Withdraw(&original);
    check(equal(&active, {10, 20}));
    index.Withdraw(&peer);
    check(equal(&active, {10}));
    index.Publish(&peer, &groupA, 0);
    check(!index.Capture(&active));
    index.Withdraw(&peer);
    index.Withdraw(&active);
    index.Withdraw(&bgPeer);
    check(equal(&active, {}));
    index.Publish(&active, &groupA, 40);
    check(equal(&active, {40}));
    index.Withdraw(&active);
    constexpr unsigned workers = 8, iterations = 5000;
    std::array<int, workers> groups{}, subjects{}, members{};
    std::array<std::thread, workers> threads;
    for (unsigned w = 0; w < workers; ++w)
        threads[w] = std::thread([&, w] {
            auto const base = 100u + w * 10u;
            for (unsigned i = 0; i < iterations; ++i)
            {
                index.Publish(&subjects[w], &groups[w], base);
                index.Publish(&members[w], &groups[w], base + 1);
                check(equal(&subjects[w], {base, base + 1}));
                index.Withdraw(&members[w]);
                check(equal(&subjects[w], {base}));
                index.Withdraw(&subjects[w]);
                check(equal(&subjects[w], {}));
            }
        });
    for (auto& thread : threads) thread.join();
    for (auto& subject : subjects) check(equal(&subject, {}));
    std::cout << checks << " snapshot checks passed\n";
}
