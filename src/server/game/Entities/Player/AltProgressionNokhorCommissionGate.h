// CosmicCuddle: strict original commissioning baseline gate for native Nokhor acceptance.
// The two codec headers are byte-identical mirrors of the pinned IP sources.
// CI must compare them to the authoritative IP revisions; never edit independently.
// No allocation, natural authority, or activation is granted by this predicate.
#pragma once
#include "AltProgressionNokhorRouteRead.h"
#include "AltProgressionCodec/IndividualProgressionForwardBaseline.h"

namespace Acore::AltProgressionNokhorCommission
{
    namespace N=IndividualProgressionNokhorRouteRead;
    namespace B=IndividualProgressionForwardBaseline;
    inline bool ValidPreAccept(N::PreAccept const& p,N::U32 guid,N::U32 account,N::U64 epoch)
    {
        if (!guid || !account || !epoch || p.epoch!=epoch ||
            p.route.guid!=guid || p.route.account!=account ||
            !p.domain || !p.realmRevision || !p.accountRevision || !p.characterRevision ||
            !p.generationRevision || !p.commissionedAt || p.policy!=1 ||
            p.commissionAudit.empty() || p.commissionAudit.size()>128 ||
            !N::ReadyForFreshAcceptance(p.route))
            return false;
        auto baseline=B::Decode(p.baseline,p.baselineVersion,guid,account);
        return baseline && B::NoPriorTrackedReward(*baseline,108744);
    }
}
