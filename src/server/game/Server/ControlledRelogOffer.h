// CosmicCuddle: single-use, attachment-bound NPC confirmation.
// This token is NOT a durable transaction ID or a writer fence.
#pragma once
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace Acore::CharacterWriteOrdering
{
    // A transient notification only, never admission or payment authority.
    // Deliver once to the exact next attachment of the same session.
    class ControlledRelogNotice
    {
    public:
        enum class Outcome : std::uint8_t { Refused, Settled };
        struct Value
        {
            std::uint64_t operation,generation;
            std::uint32_t guid,account;
            Outcome outcome;
        };
        void Stage(std::uint64_t operation,std::uint64_t detachedGeneration,
            std::uint32_t guid,std::uint32_t account,Outcome outcome)
        {
            _value.reset();
            if (operation && detachedGeneration && guid && account &&
                detachedGeneration<std::numeric_limits<std::uint64_t>::max()-1)
                _value=Value{operation,detachedGeneration+1,guid,account,outcome};
        }
        std::optional<Value> Take(std::uint64_t generation,std::uint32_t guid,std::uint32_t account)
        {
            auto value=_value;
            _value.reset(); // another character/attachment must never inherit this notice
            if (value && value->generation==generation && value->guid==guid && value->account==account)
                return value;
            return std::nullopt;
        }
        void Clear() { _value.reset(); }
    private:
        std::optional<Value> _value;
    };

    class ControlledRelogOffer
    {
    public:
        using Clock=std::chrono::steady_clock;
        std::uint32_t Stage(std::uint64_t generation,std::uint32_t guid,std::uint32_t account,
            std::uint64_t npc,std::uint8_t service,Clock::time_point now)
        {
            Clear();
            if (!generation || !guid || !account || !npc ||
                _sequence==std::numeric_limits<std::uint32_t>::max()) return 0;
            _token=++_sequence;
            _generation=generation;
            _guid=guid; _account=account; _npc=npc; _service=service;
            _expires=now+std::chrono::seconds(30);
            return _token;
        }
        bool Confirm(std::uint32_t token,std::uint64_t generation,std::uint32_t guid,
            std::uint32_t account,std::uint64_t npc,std::uint8_t service,Clock::time_point now)
        {
            if (_confirmed || !_token || token!=_token || service!=_service ||
                !Matches(generation,guid,account,npc,now))
            {
                Clear(); return false;
            }
            _confirmed=true;
            return true;
        }
        struct Confirmation
        {
            std::uint64_t generation,npc;
            std::uint32_t guid,account,sequence;
            std::uint8_t service;
            Clock::time_point expires;

            bool MatchesBeforeDetach(std::uint64_t currentGeneration,std::uint32_t currentGuid,
                std::uint32_t currentAccount,std::uint64_t currentNpc,Clock::time_point now) const
            {
                return sequence && npc && generation==currentGeneration && guid==currentGuid &&
                    account==currentAccount && npc==currentNpc && now<expires;
            }
        };
        std::optional<Confirmation> TakeConfirmed(std::uint64_t generation,std::uint32_t guid,
            std::uint32_t account,std::uint64_t npc,Clock::time_point now)
        {
            std::optional<Confirmation> result;
            if (_confirmed && Matches(generation,guid,account,npc,now))
                result=Confirmation{_generation,_npc,_guid,_account,_token,_service,_expires};
            Clear();
            return result;
        }
        bool Take(std::uint64_t generation,std::uint32_t guid,std::uint32_t account,
            std::uint64_t npc,Clock::time_point now)
        {
            return TakeConfirmed(generation,guid,account,npc,now).has_value();
        }
        void Clear() { _token=0; _confirmed=false; _npc=0; }
        bool Confirmed() const { return _confirmed; }
        std::uint64_t Npc() const { return _npc; }
    private:
        bool Matches(std::uint64_t generation,std::uint32_t guid,std::uint32_t account,
            std::uint64_t npc,Clock::time_point now) const
        {
            return _token && _generation==generation && _guid==guid && _account==account &&
                _npc==npc && now<_expires;
        }
        std::uint32_t _sequence=0,_token=0,_guid=0,_account=0;
        std::uint64_t _generation=0,_npc=0;
        std::uint8_t _service=0;
        bool _confirmed=false;
        Clock::time_point _expires{};
    };
}
