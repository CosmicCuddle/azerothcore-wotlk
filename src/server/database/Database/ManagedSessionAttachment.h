// CosmicCuddle - process-local session lifetime identity; not a durable fence.
#pragma once
#include <memory>
#include <cstdint>
#include <limits>
namespace Acore::CharacterWriteOrdering
{
    struct ManagedSessionToken final {};
    struct ManagedSessionAttachment
    {
        std::shared_ptr<ManagedSessionToken const> token;
        std::uint64_t generation=0;
        bool Valid() const { return token && generation && generation<std::numeric_limits<std::uint64_t>::max(); }
        bool Same(ManagedSessionAttachment const& other) const
        { return Valid() && other.Valid() && token==other.token && generation==other.generation; }
        bool IsNext(ManagedSessionAttachment const& next) const
        { return Valid() && next.Valid() && token==next.token && next.generation==generation+1; }
    };
}
