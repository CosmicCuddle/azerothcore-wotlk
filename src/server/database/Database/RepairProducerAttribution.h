/*
 * CosmicCuddle - dormant repair producer attribution candidate.
 * Pure validation only; no registry, SQL, enqueue or runtime activation.
 */
#pragma once
#include <cstdint>
#include <vector>
#include <algorithm>

namespace Acore::CharacterWriteOrdering::RepairAttribution
{
    struct Owner { std::uint32_t guid, account; std::uint64_t epoch, revision; };
    struct Item { std::uint32_t guid; };
    inline bool Valid(Owner const& o)
    { return o.guid && o.account && o.epoch && o.revision; }
    inline bool Same(Owner const& a, Owner const& b)
    { return a.guid==b.guid && a.account==b.account && a.epoch==b.epoch && a.revision==b.revision; }

    // Existing owned-item mutations only. Creation, destruction, displaced
    // rows, guild ownership and unknown membership are not certified here.
    enum class Kind { UpdateOwned, TransferOwned };
    struct Mutation { Kind kind; Item item; Owner before, after; };

    // The caller must obtain current owner identities from the existing
    // lease authority, not from the producer's own claimed evidence.
    // This is a shape/equality check, NOT an atomic publication permit.
    inline bool Matches(std::vector<Mutation> const& mutations,
        std::vector<Owner> const& current)
    {
        if (mutations.empty() || current.empty()) return false;
        for (std::size_t i=0;i<current.size();++i)
        {
            if (!Valid(current[i])) return false;
            for (std::size_t j=0;j<i;++j)
                if (current[i].guid==current[j].guid) return false;
        }
        auto known=[&](Owner const& o)
        { return Valid(o) && std::any_of(current.begin(),current.end(),
            [&](Owner const& c){return Same(c,o);}); };
        for (std::size_t i=0;i<mutations.size();++i)
        {
            auto const& m=mutations[i];
            if (!m.item.guid || !known(m.before) || !known(m.after)) return false;
            switch(m.kind)
            {
                case Kind::UpdateOwned: if (!Same(m.before,m.after)) return false; break;
                case Kind::TransferOwned: if (m.before.guid==m.after.guid) return false; break;
                default: return false;
            }
            // Repeated item mutations require ordered pre/postimage proof,
            // deliberately outside this first bounded candidate.
            for (std::size_t j=0;j<i;++j)
                if (mutations[j].item.guid==m.item.guid) return false;
        }
        return true;
    }
}
