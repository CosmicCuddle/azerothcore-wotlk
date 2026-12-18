/*
 * This file is part of the AzerothCore Project.
 * Optional native cast lifetime receipt for CosmicCuddle's pass-by buffing.
 * Distributed under the GNU GPL v2 or (at your option) later.
 */
#ifndef COSMIC_SPELL_CAST_RETIREMENT_RECEIPT_H
#define COSMIC_SPELL_CAST_RETIREMENT_RECEIPT_H

#include <atomic>
#include <cstdint>

#define COSMIC_SPELL_CAST_RETIREMENT_RECEIPT_VERSION 1

class Spell;
class WorldObject;

// A one-shot, value-only receipt. No callbacks, game-object references,
// thread-affine data or spell pointers. A receipt does not establish a hit,
// successful aura application, or permission to cast.
class SpellCastRetirementReceipt final
{
public:
    enum class State : std::uint8_t { Fresh, Pending, Rejected, Retired };

    State Read() const noexcept { return _state.load(std::memory_order_acquire); }

    bool IsTerminal() const noexcept
    {
        auto const state = Read();
        return state == State::Rejected || state == State::Retired;
    }

private:
    friend class WorldObject;
    friend class Spell;

    bool TryClaim() noexcept
    {
        State expected = State::Fresh;
        return _state.compare_exchange_strong(expected, State::Pending,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void MarkRejected() noexcept
    {
        State expected = State::Pending;
        _state.compare_exchange_strong(expected, State::Rejected,
            std::memory_order_release, std::memory_order_relaxed);
    }

    void MarkRetired() noexcept
    {
        State expected = State::Pending;
        _state.compare_exchange_strong(expected, State::Retired,
            std::memory_order_release, std::memory_order_relaxed);
    }

    std::atomic<State> _state{State::Fresh};
};
#endif
