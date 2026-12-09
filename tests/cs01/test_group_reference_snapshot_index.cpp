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
    auto equal = [&](void const* ref, std::vector<std::uint64_t> expected) {
        auto result = index.Capture(ref);
        return result && *result == expected;
    };
    int a = 0, b = 0, first = 0, peer = 0, other = 0, original = 0;
    check(equal(&first, {}));
    index.Publish(&first, &a, 10);
    index.Publish(&peer, &a, 20);
    index.Publish(&other, &b, 30);
    check(equal(&first, {10, 20}));
    index.Publish(&first, &a, 11);
    check(equal(&peer, {11, 20}));
    index.Publish(&original, &a, 11);
    check(equal(&first, {11, 20}));
    index.Publish(&first, &b, 11);
    check(equal(&peer, {11, 20}));
    check(equal(&first, {11, 30}));
    index.Withdraw(&original);
    check(equal(&peer, {20}));
    index.Publish(&first, &a, 11);
    check(equal(&other, {30}));
    check(equal(&first, {11, 20}));
    index.Publish(&peer, &a, 0);
    check(!index.Capture(&first));
    check(equal(&other, {30}));
    index.Withdraw(&peer);
    index.Withdraw(&peer);
    check(equal(&first, {11}));
    index.Withdraw(&first);
    index.Withdraw(&other);
    index.Publish(&first, &a, 99);
    check(equal(&first, {99}));
    index.Withdraw(&first);
    check(equal(&first, {}));

    // Large unrelated membership set: capture must remain group-local.
    constexpr unsigned unrelated = 4096;
    std::array<int, unrelated> groups{}, refs{};
    for (unsigned i = 0; i < unrelated; ++i)
        index.Publish(&refs[i], &groups[i], i + 100);
    index.Publish(&first, &a, 10);
    for (unsigned i = 0; i < unrelated; ++i)
    {
        check(equal(&first, {10}));
        check(equal(&refs[i], {i + 100}));
        index.Withdraw(&refs[i]);
    }
    index.Withdraw(&first);

    constexpr unsigned workers = 8, cycles = 5000;
    std::array<int, workers> ownGroups{}, ownRefs{}, ownPeers{};
    std::array<std::thread, workers> threads;
    for (unsigned w = 0; w < workers; ++w)
        threads[w] = std::thread([&, w] {
            auto const id = 10000u + w * 10u;
            for (unsigned i = 0; i < cycles; ++i)
            {
                index.Publish(&ownRefs[w], &ownGroups[w], id);
                index.Publish(&ownPeers[w], &ownGroups[w], id + 1);
                check(equal(&ownRefs[w], {id, id + 1}));
                index.Publish(&ownPeers[w], &b, id + 1);
                check(equal(&ownRefs[w], {id}));
                auto shared = index.Capture(&ownPeers[w]);
                check(shared && std::binary_search(shared->begin(), shared->end(), id + 1));
                if (shared)
                {
                    check(shared->size() <= workers);
                    check(std::all_of(shared->begin(), shared->end(), [](auto value) {
                        return value >= 10001 && value <= 10071 && (value - 10001) % 10 == 0;
                    }));
                }
                index.Withdraw(&ownPeers[w]);
                index.Withdraw(&ownRefs[w]);
                check(equal(&ownRefs[w], {}));
            }
        });
    for (auto& thread : threads) thread.join();
    for (unsigned w = 0; w < workers; ++w)
    {
        check(equal(&ownRefs[w], {}));
        check(equal(&ownPeers[w], {}));
    }
    index.Publish(&first, &b, 500);
    check(equal(&first, {500}));
    index.Withdraw(&first);
    std::cout << checks << " indexed snapshot checks passed\n";
}
