// CosmicCuddle: narrow per-session NPC repair request admission.
// Not a writer registry, SQL drain, or proof of complete writer coverage.
// No mutex held across gameplay hooks. Legacy scope is synchronous; only
// the exact existing managed owner may hold/release the protected interval.
#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <memory>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    class ManagedRepairRequestInterlock
    {
        static constexpr std::uint64_t Held=std::uint64_t(1)<<63;
        // Only the admission counter outlives a destroyed session. No
        // Player, session, coordinator or durable owner is kept alive.
        // The session itself must still be valid when entering admission.
        struct Counter
        {
            std::atomic<std::uint64_t> value{0};
        };
    public:
        ManagedRepairRequestInterlock()=default;
        ManagedRepairRequestInterlock(ManagedRepairRequestInterlock const&)=delete;
        ManagedRepairRequestInterlock& operator=(ManagedRepairRequestInterlock const&)=delete;

        class LegacyScope
        {
            friend class ManagedRepairRequestInterlock;
            explicit LegacyScope(std::shared_ptr<Counter> counter):_counter(std::move(counter)) {}
            std::shared_ptr<Counter> _counter;
        public:
            LegacyScope()=default; // invalid/refused scope only
            LegacyScope(LegacyScope const&)=delete;
            LegacyScope& operator=(LegacyScope const&)=delete;
            ~LegacyScope() { if (_counter) _counter->value.fetch_sub(1); }
            explicit operator bool() const { return static_cast<bool>(_counter); }
        };

        [[nodiscard]] LegacyScope TryEnterLegacy()
        {
            auto counter=_counter;
            auto state=counter->value.load();
            while (state<Held-1)
                if (counter->value.compare_exchange_weak(state,state+1))
                    return LegacyScope(std::move(counter));
            return {};
        }

        // Explicit admission result for reviewed direct repair callers.
        // nullopt means not admitted; a present zero is the original
        // repair return value, NOT proof that an item was repaired.
        template<class Repair>
        [[nodiscard]] std::optional<std::uint32_t> TryRunLegacyRepair(Repair repair)
        {
            auto scope=TryEnterLegacy();
            if (!scope) return std::nullopt;
            return repair();
        }

        // Owner-context only. These do not authorize a managed transaction.
        bool TryHold(std::uint64_t operation,std::uint64_t generation)
        {
            if (!operation || !generation) return false;
            std::uint64_t idle=0;
            if (!_counter->value.compare_exchange_strong(idle,Held)) return false;
            _operation=operation;
            _generation=generation;
            return true;
        }

        bool Matches(std::uint64_t operation,std::uint64_t generation) const
        {
            return _counter->value.load()==Held && operation && generation &&
                _operation==operation && _generation==generation;
        }

        bool Release(std::uint64_t operation,std::uint64_t generation)
        {
            if (!Matches(operation,generation)) return false;
            _operation=0;
            _generation=0;
            _counter->value.store(0);
            return true;
        }

    private:
        std::shared_ptr<Counter> const _counter=std::make_shared<Counter>();
        // Only exact world owner accesses these; legacy requests use atomic
        // admission alone. Detachment is NOT a release.
        std::uint64_t _operation=0,_generation=0;
    };
}
