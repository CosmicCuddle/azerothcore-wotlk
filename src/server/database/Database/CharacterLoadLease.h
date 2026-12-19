// CosmicCuddle: scoped ownership for the experimental character snapshot.
// The holder retains ownership until delivery or destruction; successful
// delivery moves it to the Player. This is not durable payment authority.
#pragma once
#include "DatabaseEnv.h"
#include <memory>

namespace Acore::CharacterWriteOrdering
{
    class CharacterLoadLease final
    {
    public:
        static std::unique_ptr<CharacterLoadLease> Acquire(uint32 guid)
        {
            auto lease=std::unique_ptr<CharacterLoadLease>(new CharacterLoadLease);
            auto admission=CharacterDatabase.AdmitCharacterLoad(guid);
            if (!admission.Allowed()) return {};
            lease->_token=admission.token;
            return lease;
        }

        ~CharacterLoadLease()
        {
            if (_token.guid && _token.epoch)
                CharacterDatabase.ReleaseCharacterLoad(_token);
        }

        CharacterLoadLease(CharacterLoadLease const&)=delete;
        CharacterLoadLease& operator=(CharacterLoadLease const&)=delete;
        [[nodiscard]] Fence::Token Token() const { return _token; }

    private:
        CharacterLoadLease()=default;
        Fence::Token _token{};
    };
}
