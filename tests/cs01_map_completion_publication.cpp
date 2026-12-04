#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <array>

// Standalone model of the pinned pending-request completion sequence.
// Atomic payloads deliberately avoid undefined behavior in the negative control.
int main()
{
    unsigned checks = 0;
    for (unsigned round = 0; round < 128; ++round)
    {
        std::atomic<unsigned> pending{3};
        std::array<std::atomic<unsigned>, 4> payload{};
        for (auto& p : payload) p.store(0, std::memory_order_relaxed);
        std::mutex mutex;
        std::condition_variable cv;
        auto finish = [&] {
            if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                std::lock_guard<std::mutex> lock(mutex);
                cv.notify_all();
            }
        };
        std::thread first([&] { payload[0].store(1, std::memory_order_relaxed); finish(); });
        std::thread second([&] { payload[1].store(2, std::memory_order_relaxed); finish(); });
        std::thread parent([&] {
            pending.fetch_add(1, std::memory_order_release);
            std::thread child([&] { payload[3].store(4, std::memory_order_relaxed); finish(); });
            payload[2].store(3, std::memory_order_relaxed);
            finish();
            child.join();
        });
        // Inspect before joining: thread joins must not supply the publication edge.
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [&] { return pending.load(std::memory_order_acquire) == 0; });
            for (unsigned i = 0; i < payload.size(); ++i)
            {
                if (payload[i].load(std::memory_order_relaxed) != i + 1) std::abort();
                ++checks;
            }
        }
        first.join(); second.join(); parent.join();
    }
    std::cout << checks << " publication observations passed\n";
}
