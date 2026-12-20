// CosmicCuddle: strict original commissioning baseline gate for native Nokhor acceptance.
// The two codec headers are byte-identical mirrors of the pinned IP sources.
// CI must compare them to the authoritative IP revisions; never edit independently.
// No allocation, natural authority, or activation is granted by this predicate.
#pragma once
#include "AltProgressionNokhorRouteRead.h"
#include "AltProgressionTrustedSaveSql.h"
#include "AltProgressionNaturalOrigin.h"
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

    // This is deliberately a read-only candidate constructor. It does not
    // attest natural prerequisite acquisition, administrative exclusion or
    // installed-world integrity and MUST NOT submit an allocation on its own.
    // All fields derive from the original preaccept snapshot and the actual
    // confirmed native acceptance, never from a later replacement read.
    inline std::optional<Acore::AltProgressionTrustedSave::RecipientStart> PrepareCandidate(
        N::PreAccept const& p,Acore::AltProgressionNaturalOrigin::Observation const& observation,
        N::U32 guid,N::U32 account,N::U64 epoch)
    {
        namespace T=Acore::AltProgressionTrustedSave;
        namespace O=Acore::AltProgressionNaturalOrigin;
        if (!ValidPreAccept(p,guid,account,epoch) || !T::MatchesNokhorPreAcceptCursor(p) ||
            !p.giver || !N::ValidGiver(*p.giver) || !p.acceptedAt ||
            p.acceptedAt<p.commissionedAt || p.acceptedAt<p.retryCursor->lastTerminal ||
            observation.guid!=guid || observation.account!=account ||
            observation.sourceGuid!=p.giver->runtimeGuid)
            return std::nullopt;
        O::NokhorTrail actual;
        if (!actual.Accept(observation,epoch)) return std::nullopt;
        auto encoded=N::Encode(p.route);
        if (!encoded) return std::nullopt;
        T::RecipientStart request;
        request.occurrence={p.domain,p.realmRevision,p.acceptedAt,p.policy,108744,108744,5,1,{},{}};
        request.generation=p.route.generation;
        request.generationRevision=p.generationRevision;
        request.commissionedAt=p.commissionedAt;
        request.epoch=p.epoch;
        request.accountRevision=p.accountRevision;
        request.characterRevision=p.characterRevision;
        request.startedAt=p.acceptedAt;
        request.guid=guid; request.account=account; request.baselineVersion=p.baselineVersion;
        request.baseline=p.baseline; request.commissionAudit=p.commissionAudit;
        request.freshStart=std::move(*encoded); request.nokhorGiver=p.giver;
        if (!T::BindNokhorRetryIdentity(request,*p.retryCursor) ||
            !T::BuildQuestAllocation(request,&p.route,false,&*p.retryCursor)) return std::nullopt;
        return request;
    }
}
