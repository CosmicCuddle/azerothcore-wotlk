// CosmicCuddle - proposed value-only Challenge profile evidence boundary.
// Not a writer token, entitlement reader, or runtime activation.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace Acore::ManagedRepairProfileEvidence
{
    enum class Status : std::uint8_t { Unavailable, Refused, VerifiedNeutral, VerifiedNonneutral };
    struct Override
    {
        std::uint8_t kind=0;
        std::uint32_t npcEntry=0,offer=0;
        std::uint8_t category=0;
        std::string reason;
    };
    struct Image
    {
        Status status=Status::Unavailable;
        std::uint32_t guid=0,account=0;
        std::uint64_t activatedAt=0;
        std::uint32_t schema=0,handler=0,classificationRevision=0;
        std::array<std::uint8_t,7> quarters{};
        std::vector<Override> overrides;
    };

    // Exactly one substantive provider, with a fresh value each time.
    // Unavailable means no claim, not a successful default. Any refusal,
    // nonneutral tier, duplicate provider or unknown enum blocks.
    class Selection
    {
    public:
        bool Add(Image const& value)
        {
            if (_refused) return false;
            if (value.status==Status::Unavailable) return true;
            if (_found || value.status!=Status::VerifiedNeutral)
            { _refused=true; return false; }
            _image=value;
            _found=true;
            return true;
        }
        Image const* Get() const { return _found && !_refused?&_image:nullptr; }
    private:
        bool _found=false,_refused=false;
        Image _image;
    };

    // The provider, not Core, owns the independent runtime snapshot and
    // complete ledger proof. Core compares the whole supplied value against
    // the frozen candidate; the existing reservation/effect SQL separately
    // verifies the durable CoL profile. Numeric price equality is not proof.
    template<class Quote>
    bool Matches(Image const& image,Quote const& quote)
    {
        if (image.status!=Status::VerifiedNeutral ||
            image.guid!=quote.preimage.fence.key.guid || image.account!=quote.preimage.fence.key.account ||
            !image.guid || !image.account || !image.activatedAt ||
            image.activatedAt!=quote.activatedAt || image.schema!=quote.schema ||
            image.handler!=quote.handler || image.classificationRevision!=quote.classificationRevision ||
            image.quarters!=quote.quarters || image.overrides.size()!=quote.overrides.size())
            return false;
        for (std::size_t i=0;i<image.overrides.size();++i)
        {
            auto const& a=image.overrides[i];
            auto const& b=quote.overrides[i];
            if (a.kind!=b.kind || a.npcEntry!=b.npcEntry || a.offer!=b.offer ||
                a.category!=b.category || a.reason!=b.reason) return false;
        }
        return true;
    }
}
