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

        using SuccessorProvider=bool (*)(uint32,uint32,Fence::Admission&);

        // Allocate ownership storage before releasing any durable hold.
        // The provider must use exact SQL and the atomic Core release API.
        static std::unique_ptr<CharacterLoadLease> AcquireSuccessor(uint32 guid,uint32 account,SuccessorProvider provider)
        {
            if (!guid || !account || !provider || !CharacterDatabase.PendingCharacterHoldRelease(guid))
                return {};
            auto lease=std::unique_ptr<CharacterLoadLease>(new CharacterLoadLease);
            Fence::Admission admission{};
            bool accepted=false;
            try { accepted=provider(guid,account,admission); }
            catch (...) { accepted=false; }
            // Even a provider exception must not leak an issued token.
            if (admission.Allowed() && admission.token.guid==guid && admission.token.epoch)
                lease->_token=admission.token;
            if (!accepted || admission.result!=Fence::AdmitResult::SuccessorAdmitted || !lease->_token.epoch)
                return {};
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
        friend class ManagedCharacterCoordinator;
        // Called only after exact durable final retirement. Pool retires
        // the epoch and overlay atomically; destructor must not release
        // the now-retired token a second time.
        bool RetireNativeOwnership()
        {
            if (!CharacterDatabase.EndNativeCharacterOwnership(_token)) return false;
            _token={};
            return true;
        }
        CharacterLoadLease()=default;
        Fence::Token _token{};
    };
}
