// CosmicCuddle: bounded native producer observation, NOT a writer lock.
// Observe selected producer entry points after arming. An unchanged stamp
// does not prove coverage, completion, DB drain or absence of raw SQL.
#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#include "RepairPublicationInterruption.h"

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

        using Signal=std::shared_ptr<RepairProducerInterruptionSignal const>;
        // Shared ownership protects signal lifetime, not Player lifetime.
        bool BindMandatoryInterruption(Signal const& signal,std::uint64_t operation,std::uint64_t generation)
        {
            if (!signal || !signal->Matches(operation,generation)) return false;
            Signal empty;
            return std::atomic_compare_exchange_strong(&_mandatory,&empty,signal);
        }
        bool MatchesMandatoryInterruption(Signal const& signal) const
        { return signal && std::atomic_load(&_mandatory)==signal; }
        bool UnbindMandatoryInterruption(Signal const& signal)
        {
            if (!signal) return false;
            auto expected=signal;
            return std::atomic_compare_exchange_strong(&_mandatory,&expected,Signal{});
        }
        // Before mandatory effects. Never condition the effect on this.
        void RecordMandatory()
        {
            Record();
            if (auto signal=std::atomic_load(&_mandatory))
                (void)signal->Interrupt();
        }

        [[nodiscard]] bool Unchanged(Stamp stamp) const
        {
            return stamp && stamp!=std::numeric_limits<Stamp>::max() && _sequence.load()==stamp;
        }

    private:
        std::atomic<Stamp> _sequence{0};
        Signal _mandatory;
    };
}
