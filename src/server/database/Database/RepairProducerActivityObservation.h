// CosmicCuddle: bounded native producer observation, NOT a writer lock.
// Observe selected producer entry points after arming. An unchanged stamp
// does not prove coverage, completion, DB drain or absence of raw SQL.
#pragma once
#include <atomic>
#include <cstdint>
#include <limits>

namespace Acore::CharacterWriteOrdering
{
    class RepairProducerActivityObservation
    {
    public:
        using Stamp=std::uint64_t;
        // No reset or wrap during this Player lifetime. Zero is unarmed.
        Stamp Arm()
        {
            Stamp expected=0;
            if (_sequence.compare_exchange_strong(expected,1))
                return 1;
            return expected;
        }

        void Record()
        {
            auto observed=_sequence.load();
            while (observed && observed!=std::numeric_limits<Stamp>::max())
                if (_sequence.compare_exchange_weak(observed,observed+1))
                    return;
        }

        [[nodiscard]] bool Unchanged(Stamp stamp) const
        {
            return stamp && stamp!=std::numeric_limits<Stamp>::max() && _sequence.load()==stamp;
        }

    private:
        std::atomic<Stamp> _sequence{0};
    };
}
