// CosmicCuddle: single-use, attachment-bound NPC confirmation.
// This token is NOT a durable transaction ID or a writer fence.
#pragma once
#include <chrono>
#include <cstdint>
#include <limits>

namespace Acore::CharacterWriteOrdering
{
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
        bool Take(std::uint64_t generation,std::uint32_t guid,std::uint32_t account,
            std::uint64_t npc,Clock::time_point now)
        {
            bool const matched=_confirmed && Matches(generation,guid,account,npc,now);
            Clear();
            return matched;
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
