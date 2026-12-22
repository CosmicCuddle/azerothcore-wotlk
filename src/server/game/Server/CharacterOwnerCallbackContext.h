// CosmicCuddle — local world-manager callback context, not a durable lease.
#pragma once

#include <cstdint>

namespace Acore::CharacterWriteOrdering
{
    class OwnerCallbackContext
    {
        struct Stamp
        {
            void const* session;
            void const* player;
            std::uint64_t generation;
        };
        static inline thread_local Stamp _current{nullptr,nullptr,0};

    public:
        class Scope
        {
        public:
            Scope(void const* session, void const* player, std::uint64_t generation)
                : _previous(_current)
            {
                _current = {session,player,generation};
            }
            ~Scope() { _current = _previous; }
            Scope(Scope const&) = delete;
            Scope& operator=(Scope const&) = delete;
        private:
            Stamp _previous;
        };

        static bool MatchesEmptySession(void const* session,std::uint64_t generation)
        {
            return session && generation && _current.session==session && !_current.player && _current.generation==generation;
        }

        static bool Matches(void const* session, void const* player, std::uint64_t generation)
        {
            return session && player && generation && _current.session == session &&
                _current.player == player && _current.generation == generation;
        }
    };
}
