/*
 * CosmicCuddle - owner-thread managed character coordinator candidate.
 * Explicit construction only; no global singleton, live activation, or
 * automatic takeover. The caller must establish exclusive writer coverage
 * and drain, not infer them from this process-local coordinator.
 */
#pragma once
#include "RepairProducerAttribution.h"
#include "RepairProducerUpdateFixtureSql.h"
#include "ManagedCharacterSaveSql.h"
#include "ManagedChallengeRewardMailSql.h"
#include "ManagedChallengeHardcoreDeathSql.h"
#include "ManagedChallengeRewardBatchSql.h"
#include "ManagedChallengeSemiPenaltySql.h"
#include "ManagedRepairFixtureSql.h"
#include "SharedServiceAdmissionFixtureSql.h"
#include "GeneratedRepairReservationFixtureSql.h"
#include "FrozenRepairQuoteFixtureSql.h"
#include "RepairReconciliationEvidenceFixtureSql.h"
#include "RepairTerminalSettlementFixtureSql.h"
#include "RepairNoDebitFenceFixtureSql.h"
#include "RepairNoDebitTerminalFixtureSql.h"
#include "BoundLoginSnapshot.h"
#include "ManagedSessionAttachment.h"
#include "CharacterLoadLease.h"
#include "OrderedCharacterTransactionDispatcher.h"

class WorldSession;

namespace Acore::CharacterWriteOrdering
{
    class ManagedCharacterCoordinator
    {
    public:
        enum class State { Claim, ClaimProof, Snapshot, SnapshotProof, Ready, Attached,
            SavePreparing, Saving, SaveProof, SaveReady, FullSavePreparing, FullSaving, FullSaveProof, FullSaveReady,
            ReferenceSaving, ReferenceProof, ReferenceReady, RepairFixturePreparing, RepairFixtureSaving, RepairFixtureProof, RepairFixtureHeld, RepairFixtureReconciling, RepairFixtureReconciledHeld, PurchasePreparing, PurchaseWaiting, PurchaseProof,
            PurchaseReserved, PurchaseReconcile, PurchaseNativeSettledHeld, PurchaseNativeReleaseProof, PurchaseNativeReleaseReady, PurchaseSettled, Closing, Retiring, RetirementProof, Blocked, Retired, SharedAdmissionPreflight, RepairIntentReserving, RepairIntentReservationProof, RepairIntentReserved, RepairIntentEffectProof, GeneratedRepairPreparing, GeneratedRepairReserving, GeneratedRepairProof, GeneratedRepairReservedHeld, FrozenRepairPreparing, FrozenRepairReserving, FrozenRepairProof, FrozenRepairReservedHeld, FrozenRepairEffectSaving, FrozenRepairEffectProof, FrozenRepairEffectHeld, FrozenRepairReconciling, FrozenRepairReconciledHeld, RepairEvidenceSaving, RepairEvidenceProof, RepairEvidenceHeld, RepairTerminalSaving, RepairTerminalProof, RepairTerminalHeld, RepairProducerPreparing, RepairProducerSaving, RepairProducerProof, RepairProducerHeld, RepairProducerReleaseProof, RepairProducerReleaseReady, RepairTerminalReleaseProof, RepairTerminalReleaseReady, FrozenRepairUnpublishedProof, FrozenRepairUnpublishedReady, RepairNoDebitFenceSaving, RepairNoDebitFenceProof, RepairNoDebitFenceHeld, RepairNoDebitReconciliationProof, RepairNoDebitReconciliationReady, RepairNoDebitReconciledHeld, RepairNoDebitTerminalSaving, RepairNoDebitTerminalProof, RepairNoDebitTerminalHeld, RepairNoDebitReleaseProof, RepairNoDebitReleaseReady, ChallengeRewardMailSaving, ChallengeRewardMailProof, ChallengeRewardMailHeld, ChallengeRewardMailReleaseProof, ChallengeRewardMailReleaseReady, ChallengeHardcoreDeathSaving, ChallengeHardcoreDeathProof, ChallengeHardcoreDeathHeld, ChallengeHardcoreDeathReleaseProof, ChallengeHardcoreDeathReleaseReady, ChallengeRewardBatchSaving, ChallengeRewardBatchProof, ChallengeRewardBatchHeld, ChallengeRewardBatchReleaseProof, ChallengeRewardBatchReleaseReady, ChallengeSemiIntentSaving, ChallengeSemiIntentProof, ChallengeSemiIntentHeld, ChallengeSemiEffectPreparing, ChallengeSemiEffectSaving, ChallengeSemiEffectProof, ChallengeSemiEffectHeld, ChallengeSemiEffectReleaseProof, ChallengeSemiEffectReleaseReady };
        using Holder=std::shared_ptr<CharacterDatabaseQueryHolder>;
        // Module-supplied immutable SQL plan. Builders are SQL-only, must
        // capture values (never Player/session pointers), and must use the
        // exact supplied fence, operation and reviewed proof predicates.
        struct PurchaseSql
        {
            DurableCharacterFence fence;
            uint64 operation;
            std::function<CharacterDatabaseTransaction()> reserve,apply,reject;
            std::function<CharacterDatabaseTransaction(MutationOutcome)> settle;
            std::string reserved,committed,noEffectCandidate,rejected,settledCommit,settledNoEffect;
        };

        explicit ManagedCharacterCoordinator(uint64 dispatcherEpoch,std::size_t limit=256)
            : _dispatcher(CharacterDatabase,dispatcherEpoch,limit), _leases(limit), _limit(limit),
              _owner(std::this_thread::get_id()) {}

        ManagedCharacterCoordinator(ManagedCharacterCoordinator const&)=delete;
        ManagedCharacterCoordinator& operator=(ManagedCharacterCoordinator const&)=delete;

        // Supplied holder must already contain the exact complete login
        // catalogue for this key. Caller owns that validation and prior
        // writer drain. No session/Player pointer is retained.
        bool BeginAdmission(DurableClaimKey key,uint64 operation,Holder holder,bool exclusiveDrainVerified,
            std::optional<ManagedSessionAttachment> session=std::nullopt,bool sharedAdmissionFixture=false)
        {
            return BeginAdmissionInternal(std::move(key),operation,std::move(holder),exclusiveDrainVerified,
                std::move(session),sharedAdmissionFixture,false);
        }

        // Nonblocking world-owner pump. No sleep, synchronous database
        // query, arbitrary Player callback, or automatic SQL retry.
        bool Pump()
        {
            if (!OnOwner() || _pumping) return false;
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            if (!_dispatcher.Pump()) return false;
            for (auto& [guid,e]:_entries)
            {
                try { Advance(e); }
                catch (...) { e.state=State::Blocked; }
            }
            return true;
        }

        // Only the original owner thread may certify an empty local lane.
        // This does not prove durable crash recovery or cross-process exclusion.
        bool HasNoRetainedEntries() const
        {
            return OnOwner() && !_pumping && _entries.empty();
        }

        std::optional<State> Status(uint32 guid) const
        {
            auto const* e=Find(guid);
            return e?std::optional<State>(e->state):std::nullopt;
        }

        // The ordinary login/reconnect path must never replace an account
        // or GUID retained by this coordinator, even after a config reload.
        // Retired entries remain protected until explicit ForgetRetired.
        // An off-owner or reentrant lookup is not proof of absence.
        [[nodiscard]] bool BlocksLegacyAdmission(uint32 account,uint32 guid=0) const
        {
            if (!OnOwner() || _pumping || !account) return true;
            for (auto const& [ownedGuid,e]:_entries)
                if (e.key.account==account || (guid && ownedGuid==guid))
                    return true;
            return false;
        }

        // Exact snapshot is single-use. The caller must independently
        // verify the session is still the requested owner before creating
        // a Player. No raw session is retained between world ticks.
        Holder TakeReadySnapshot(DurableClaimKey const& key,
            std::optional<ManagedSessionAttachment> session=std::nullopt)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Ready || e->snapshotTaken || bool(e->session)!=bool(session) ||
                (session && !e->session->Same(*session))) return {};
            e->snapshotTaken=true;
            return e->holder;
        }

        // Exact already-taken native snapshot, not a generic permit to
        // construct a Player. Shared admission fixtures remain test-only.
        bool MatchesTakenAdmissionSnapshot(DurableClaimKey const& key,CharacterDatabaseQueryHolder const& holder,
            ManagedSessionAttachment const& session) const
        {
            auto const* e=Find(key.guid);
            return e && SameKey(e->key,key) && !e->sharedAdmissionFixture &&
                e->state==State::Ready && e->snapshotTaken && e->snapshotDelivery && e->fence &&
                e->holder.get()==&holder && e->session && e->session->Same(session) &&
                holder.HasCompletedReadOnlySnapshot() &&
                holder.GetBufferStatus()==QueryHolderBufferStatus::Complete;
        }

        bool ConfirmAttachment(DurableClaimKey const& key,bool exactPlayerAttached,bool initializationWritersCovered,
            std::optional<ManagedSessionAttachment> session=std::nullopt)
        {
            auto* e=FindKey(key);
            if (!e || e->sharedAdmissionFixture || e->state!=State::Ready || !e->snapshotTaken || !e->snapshotDelivery ||
                !exactPlayerAttached || !initializationWritersCovered || bool(e->session)!=bool(session) ||
                (session && !e->session->IsNext(*session))) return false;
            if (!_leases.ConfirmPlayerAttached(e->snapshot,true,true) ||
                !_dispatcher.CompleteSnapshotDelivery(*e->snapshotDelivery,true))
            { e->state=State::Blocked; return false; }
            e->session=std::move(session);
            e->snapshotDelivery.reset();
            e->holder.reset();
            e->state=State::Attached;
            return true;
        }

        // Reserve before live capture. A caller with an actual Player
        // uses Player::CaptureManagedMoneySave against the returned fence
        // and these leases. This is NOT a general save or final save.
        std::optional<DurableCharacterFence> BeginMoneySave(DurableClaimKey const& key,uint64 saveId,bool sharedRepairFixture=false)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Attached || !e->fence || !saveId) return std::nullopt;
            auto id=Identity(*e->fence);
            if (!_leases.MayAdmitOrdinaryWork(id,e->fence->revision)) return std::nullopt;
            auto permit=_dispatcher.TryReservePreparation({key.guid},saveId);
            if (!permit) return std::nullopt;
            e->ticket=permit->ticket;
            e->savePermit=*permit;
            if (!_leases.HoldSave(id,e->fence->revision,saveId,false))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return std::nullopt; }
            e->sharedSaveFixture=sharedRepairFixture;
            e->state=State::SavePreparing;
            return e->fence;
        }

        // Exact retained preparation, not a caller-provided lease object.
        // Actual Player capture additionally verifies the WorldSession token.
        bool MatchesMoneySavePreparation(DurableCharacterFence const& fence,uint64 saveId)
        {
            auto* e=FindKey(fence.key);
            return e && e->state==State::SavePreparing && e->fence && e->savePermit &&
                saveId && e->savePermit->operationId==saveId && SameFence(*e->fence,fence) &&
                _leases.HasOrdinarySaveHold(Identity(fence),fence.revision,saveId);
        }

        SessionLeases const& Leases() const { return _leases; }

        bool MatchesSessionAttachment(DurableCharacterFence const& fence,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(fence.key);
            return e && e->session && e->session->Same(session) && e->fence && SameFence(*e->fence,fence) &&
                e->state!=State::Blocked && e->state!=State::Retired && e->state!=State::Ready &&
                e->state!=State::Snapshot && e->state!=State::SnapshotProof && e->state!=State::Claim && e->state!=State::ClaimProof && e->state!=State::SharedAdmissionPreflight;
        }

        // Read current fence only for the exact attached session. Not
        // authorization for a write or proof of external writer coverage.
        std::optional<DurableCharacterFence> ReadAttachedFence(uint32 guid,uint32 account,
            ManagedSessionAttachment const& session)
        {
            auto const* e=Find(guid);
            if (!e || e->key.account!=account || !e->session || !e->session->Same(session) ||
                !e->fence || e->state!=State::Attached || !MatchesAttachedFence(*e->fence))
                return std::nullopt;
            return e->fence;
        }

        // Provider observation, not a general attached-operation exemption.
        // Initial quote reads require ordinary Attached ownership. The
        // last pre-debit check may observe only the exact held reservation.
        bool MatchesRepairProfileOwner(uint32 guid,uint32 account,ManagedSessionAttachment const& session)
        {
            auto const* e=Find(guid);
            if (!e || !guid || !account || e->key.account!=account ||
                !e->session || !e->session->Same(session) || !e->fence ||
                !MatchesSessionAttachment(*e->fence,session))
                return false;
            if (e->state==State::Attached)
                return MatchesAttachedFence(*e->fence);
            if (e->state!=State::FrozenRepairReservedHeld || !e->frozenRepairQuote)
                return false;
            return ReadFrozenRepairAttemptHeld(*e->frozenRepairQuote,e->generatedRepairOperation,session).has_value();
        }

        // Read-only identity check before a module prepares a value-only plan.
        // This does not attest external writer drain or authorize mutation.
        bool MatchesAttachedFence(DurableCharacterFence const& fence)
        {
            auto* e=FindKey(fence.key);
            return e && e->state==State::Attached && e->fence && SameFence(*e->fence,fence) &&
                _leases.MayAdmitOrdinaryWork(Identity(fence),fence.revision);
        }

        // Dormant owner-context observation only. Every supplied attachment
        // must match the existing coordinator; no new lease or publication.
        struct RepairAttributionOwner
        {
            DurableCharacterFence fence;
            ManagedSessionAttachment session;
        };

        bool MatchesRepairProducerOwners(
            std::vector<RepairAttribution::Mutation> const& mutations,
            std::vector<RepairAttributionOwner> const& owners)
        {
            std::vector<RepairAttribution::Owner> current;
            for (auto const& owner : owners)
            {
                auto const& f=owner.fence;
                auto observed=ReadAttachedFence(f.key.guid,f.key.account,owner.session);
                if (!observed || !SameFence(*observed,f)) return false;
                current.push_back({observed->key.guid,observed->key.account,
                    observed->epoch,observed->revision});
            }
            return RepairAttribution::Matches(mutations,current);
        }

        // Bounded preparation-only producer fixture: reserve every affected
        // owner in the existing dispatcher before any producer may prepare
        // an item mutation. No raw SQL, publication, or release API.
        // Caller attests external writer drain separately; this fixture
        // does not establish coverage of legacy producers or scripts.
        bool BeginRepairProducerPreparationFixture(
            std::vector<RepairAttribution::Mutation> const& mutations,
            std::vector<RepairAttributionOwner> const& owners,uint64 operation,
            bool exclusiveDrainVerified)
        {
            if (!OnOwner() || _pumping || !exclusiveDrainVerified || !operation ||
                owners.empty() || owners.size()>32 || mutations.size()>32 ||
                !MatchesRepairProducerOwners(mutations,owners))
                return false;
            Keys keys;
            std::vector<std::pair<SessionIdentity,uint64>> leases;
            std::vector<Entry*> entries;
            for (auto const& owner:owners)
            {
                auto const& f=owner.fence;
                // Reject extra owners, not just missing owners.
                if (!std::any_of(mutations.begin(),mutations.end(),[&](auto const& m)
                    { return m.before.guid==f.key.guid || m.after.guid==f.key.guid; }))
                    return false;
                auto* entry=FindKey(f.key);
                if (!entry || f.revision==std::numeric_limits<uint64>::max() ||
                    (RequiresNativeSharedChecks(*entry) && owners.size()!=1)) return false;
                keys.push_back(f.key.guid);
                leases.emplace_back(Identity(f),f.revision);
                entries.push_back(entry);
            }
            // No producer callback or mutation before all keys are reserved.
            auto permit=_dispatcher.TryReservePreparation(std::move(keys),operation);
            if (!permit) return false;
            if (!_leases.HoldSaveGroup(leases,operation))
            {
                // Unexpected mismatch after reservation: retain the entire
                // ordered lane and quarantine every affected entry.
                _dispatcher.AbandonPreparation(*permit);
                for (auto* e:entries) { e->ticket=permit->ticket; e->state=State::Blocked; }
                return false;
            }
            for (auto* e:entries)
            {
                e->ticket=permit->ticket;
                e->savePermit=*permit;
                e->state=State::RepairProducerPreparing;
            }
            // Held-only test. No caller receives a publishable permit.
            return true;
        }

        // Exact single-owner, existing equipped-item damage fixture. The
        // group reservation alone never grants a publication API.
        bool BeginRepairProducerUpdateFixture(RepairProducerUpdateFixture plan,
            ManagedSessionAttachment const& session,bool exclusiveDrainVerified)
        {
            if (!RepairProducerUpdateFixtureSql::Valid(plan)) return false;
            auto const& f=plan.before.owner;
            RepairAttribution::Owner owner{f.key.guid,f.key.account,f.epoch,f.revision};
            if (!BeginRepairProducerPreparationFixture(
                {{RepairAttribution::Kind::UpdateOwned,{plan.before.item},owner,owner}},
                {{f,session}},plan.operation,exclusiveDrainVerified)) return false;
            auto* e=FindKey(f.key);
            e->producerUpdate.emplace(std::move(plan));
            return true;
        }

        bool SubmitRepairProducerUpdateFixture(RepairProducerUpdateFixture const& plan,
            ManagedSessionAttachment const& session)
        {
            auto const& f=plan.before.owner;
            auto* e=FindKey(f.key);
            if (!e || e->state!=State::RepairProducerPreparing || !e->producerUpdate || !e->savePermit ||
                !e->fence || !SameFence(*e->fence,f) || !MatchesSessionAttachment(f,session) ||
                e->savePermit->operationId!=plan.operation ||
                !RepairProducerUpdateFixtureSql::Same(*e->producerUpdate,plan) ||
                !_leases.HasOrdinarySaveHold(Identity(f),f.revision,plan.operation))
                return false;
            auto permit=*e->savePermit;
            try
            {
                auto tx=RepairProducerUpdateFixtureSql::Build(*e->producerUpdate);
                e->savePermit.reset();
                if (SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::RepairProducerSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->savePermit.reset(); }
            e->state=State::Blocked;
            return false;
        }

        // Disposable fixture only. Re-observe durable state AFTER the
        // original verified delivery, while retaining the same ordered lane.
        // No player pointer, no live writer coverage, no automatic release.
        bool BeginRepairProducerReleaseFixture(RepairProducerUpdateFixture const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesRepairProducerReleaseFixture(plan,session,State::RepairProducerHeld)) return false;
            auto* e=FindKey(plan.before.owner.key);
            try
            {
                StartProof(*e,RepairProducerUpdateFixtureSql::ReadProof(*e->producerUpdate),State::RepairProducerReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Local postimage and complete exclusion/dirty-state evidence must
        // be supplied by the exact owner AFTER fresh readback, and remain
        // true through completion. Synthetic fixture attestation is not
        // native Player evidence. No general or repair-terminal release.
        bool ConfirmRepairProducerReleaseFixture(RepairProducerUpdateFixture const& plan,
            ManagedSessionAttachment const& session,RepairProducerPreimageSql::Image const& localPostimage,
            bool ownerStateRecoveredAndExclusiveWritersVerified)
        {
            if (!MatchesRepairProducerReleaseFixture(plan,session,State::RepairProducerReleaseReady)) return false;
            auto const& f=plan.before.owner;
            auto* e=FindKey(f.key);
            if (!ownerStateRecoveredAndExclusiveWritersVerified ||
                !SameFence(localPostimage.owner,f) || localPostimage.item!=plan.before.item ||
                localPostimage.entry!=plan.before.entry || localPostimage.slot!=plan.before.slot ||
                localPostimage.durability!=plan.after || !e->proofResult || !e->proofResult->value_or(false))
            { e->state=State::Blocked; return false; }
            auto next=f; ++next.revision;
            // No callbacks or producer execution between these two owner-thread
            // transitions. Any failure retains a blocked coordinator entry.
            if (!_leases.ResolveSave({Identity(f),f.revision,plan.operation,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->producerUpdate.reset(); e->saveDelivery.reset(); e->proofResult.reset();
            e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        // Bind later owner decisions to the exact immutable SQL predicates
        // retained at submission, not merely a matching operation number.
        // Builders remain trusted module code; equality is not a general
        // cryptographic attestation of arbitrary callbacks.
        bool MatchesPurchasePlan(PurchaseSql const& candidate)
        {
            auto* e=FindKey(candidate.fence.key);
            if (!e || !e->purchase) return false;
            auto const& p=*e->purchase;
            return SameFence(p.fence,candidate.fence) && p.operation==candidate.operation &&
                p.reserved==candidate.reserved && p.committed==candidate.committed &&
                p.noEffectCandidate==candidate.noEffectCandidate && p.rejected==candidate.rejected &&
                p.settledCommit==candidate.settledCommit && p.settledNoEffect==candidate.settledNoEffect;
        }

        std::optional<DurableCharacterFence> BeginPurchase(DurableClaimKey const& key,uint64 operation)
        { return BeginPurchaseInternal(key,operation,false); }

        bool SubmitPurchase(PurchaseSql sql)
        { return SubmitPurchaseInternal(std::move(sql),false); }

    private:
        // Only the fixed typed WorldSession/IP expansion adapter can
        // request native scope. Generic fixture callers cannot borrow it.
        std::optional<DurableCharacterFence> BeginPurchaseInternal(DurableClaimKey const& key,uint64 operation,bool native)
        {
            auto* e=FindKey(key);
            if (!e || RequiresNativeSharedChecks(*e)!=native || e->state!=State::Attached || !e->fence || !operation)
                return std::nullopt;
            auto id=Identity(*e->fence);
            if (!_leases.MayAdmitOrdinaryWork(id,e->fence->revision)) return std::nullopt;
            auto permit=_dispatcher.TryReservePurchasePreparation({key.guid},operation);
            if (!permit) return std::nullopt;
            e->ticket=permit->ticket;
            e->purchasePermit=*permit;
            if (!_leases.HoldPurchase(id,e->fence->revision,operation))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return std::nullopt; }
            e->state=State::PurchasePreparing;
            return e->fence;
        }

        bool SubmitPurchaseInternal(PurchaseSql sql,bool native)
        {
            auto* e=FindKey(sql.fence.key);
            if (!e || RequiresNativeSharedChecks(*e)!=native || e->state!=State::PurchasePreparing || !e->fence || !e->purchasePermit ||
                !SameFence(*e->fence,sql.fence) || sql.operation!=e->purchasePermit->operationId ||
                !sql.reserve || !sql.apply || !sql.reject || !sql.settle || sql.reserved.empty() ||
                sql.committed.empty() || sql.noEffectCandidate.empty() || sql.rejected.empty() ||
                sql.settledCommit.empty() || sql.settledNoEffect.empty()) return false;
            e->purchase=std::move(sql);
            return SubmitPurchasePhase(*e,e->purchase->reserve);
        }

    public:
        // Owner must revalidate eligibility, exact live preimage and writer
        // coverage at this boundary. False deliberately abandons the effect
        // permit; it still requires a durable no-effect rejection fence.
        bool DecideReservedPurchase(DurableClaimKey const& key,uint64 operation,bool authorizeEffect)
        { return DecideReservedPurchaseInternal(key,operation,authorizeEffect,false); }

    private:
        bool DecideReservedPurchaseInternal(DurableClaimKey const& key,uint64 operation,bool authorizeEffect,bool native)
        {
            auto* e=FindKey(key);
            if (!e || RequiresNativeSharedChecks(*e)!=native || e->state!=State::PurchaseReserved || !e->purchase || !e->purchasePermit ||
                e->purchase->operation!=operation) return false;
            if (authorizeEffect) return SubmitPurchasePhase(*e,e->purchase->apply);
            auto permit=*e->purchasePermit;
            e->purchasePermit.reset();
            if (!_dispatcher.AbandonPreparation(permit)) { e->state=State::Blocked; return false; }
            e->state=State::PurchaseWaiting;
            return true;
        }

    public:
        std::optional<MutationOutcome> PurchaseReconciliationOutcome(DurableClaimKey const& key,uint64 operation)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::PurchaseReconcile || !e->purchase ||
                e->purchase->operation!=operation) return std::nullopt;
            return e->purchaseOutcome;
        }

        // Synchronous owner-context callback, never retained. IP's actual
        // reconciliation must claim and complete the exact local lease
        // itself. Returning true without that completion is insufficient.
        bool ReconcilePurchase(DurableClaimKey const& key,uint64 operation,
            std::function<bool(SessionLeases&,MutationOutcome)> reconcile)
        { return ReconcilePurchaseInternal(key,operation,std::move(reconcile),false); }

    private:
        bool ReconcilePurchaseInternal(DurableClaimKey const& key,uint64 operation,
            std::function<bool(SessionLeases&,MutationOutcome)> reconcile,bool native)
        {
            auto* e=FindKey(key);
            if (!e || RequiresNativeSharedChecks(*e)!=native || e->state!=State::PurchaseReconcile || !e->purchase || !e->purchasePermit ||
                !e->purchaseOutcome || !reconcile || e->purchase->operation!=operation) return false;
            // Prevent reentrant coordinator operations during owner callback.
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            auto const& p=*e->purchase;
            try
            {
                if (!reconcile(_leases,*e->purchaseOutcome) ||
                    !_leases.HasCompletedPurchaseReconciliation(Identity(p.fence),p.fence.revision,operation,*e->purchaseOutcome))
                { e->state=State::Blocked; return false; }
                return SubmitPurchasePhase(*e,[&]{return p.settle(*e->purchaseOutcome);});
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

    public:
        // Report a result only after durable settlement and local revision
        // advancement. Taking it once returns the coordinator to Attached.
        std::optional<MutationOutcome> TakePurchaseResult(DurableClaimKey const& key,uint64 operation)
        { return TakePurchaseResultInternal(key,operation,false); }

    private:
        std::optional<MutationOutcome> TakePurchaseResultInternal(DurableClaimKey const& key,uint64 operation,bool native)
        {
            auto* e=FindKey(key);
            if (!e || RequiresNativeSharedChecks(*e)!=native || e->state!=State::PurchaseSettled || !e->purchase ||
                e->purchase->operation!=operation || !e->purchaseOutcome) return std::nullopt;
            auto outcome=e->purchaseOutcome;
            e->purchase.reset(); e->purchaseOutcome.reset();
            e->state=State::Attached;
            return outcome;
        }

        bool MatchesNativePurchaseHeld(DurableCharacterFence const& fence,ManagedSessionAttachment const& session,
            uint64 operation,State expected)
        {
            auto* e=FindKey(fence.key);
            return e && RequiresNativeSharedChecks(*e) && e->state==expected && e->purchase &&
                e->purchaseOutcome && e->saveDelivery && MatchesSessionAttachment(fence,session) &&
                SameFence(e->purchase->fence,fence) && e->purchase->operation==operation &&
                _leases.HasCompletedPurchaseReconciliation(Identity(fence),fence.revision,operation,*e->purchaseOutcome) &&
                e->saveDelivery->request.operationId==operation &&
                e->saveDelivery->request.purchasePhase==PurchasePhase::Settlement &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==(*e->purchaseOutcome==MutationOutcome::VerifiedCommit?
                    ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect);
        }

        bool BeginNativePurchaseRelease(DurableCharacterFence const& fence,ManagedSessionAttachment const& session,
            uint64 operation,uint64 stamp)
        {
            if (!stamp || stamp>=std::numeric_limits<uint64>::max()-1 ||
                !MatchesNativePurchaseHeld(fence,session,operation,State::PurchaseNativeSettledHeld)) return false;
            auto* e=FindKey(fence.key);
            try
            {
                e->nativePurchaseReleaseStamp=stamp;
                auto const& predicate=*e->purchaseOutcome==MutationOutcome::VerifiedCommit?
                    e->purchase->settledCommit:e->purchase->settledNoEffect;
                StartProof(*e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)),
                    State::PurchaseNativeReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        std::optional<uint64> ReadNativePurchaseReleaseStamp(DurableCharacterFence const& fence,
            ManagedSessionAttachment const& session,uint64 operation)
        {
            if (!MatchesNativePurchaseHeld(fence,session,operation,State::PurchaseNativeReleaseReady)) return std::nullopt;
            return FindKey(fence.key)->nativePurchaseReleaseStamp;
        }

        void BlockNativePurchase(DurableCharacterFence const& fence,ManagedSessionAttachment const& session,uint64 operation)
        {
            auto* e=FindKey(fence.key);
            if (!e || !RequiresNativeSharedChecks(*e) || !MatchesSessionAttachment(fence,session)) return;
            bool const retained=e->purchase && e->purchase->operation==operation && SameFence(e->purchase->fence,fence);
            bool const preparing=e->state==State::PurchasePreparing && e->purchasePermit &&
                e->purchasePermit->operationId==operation;
            if (!retained && !preparing) return;
            if (e->purchasePermit)
            {
                _dispatcher.AbandonPreparation(*e->purchasePermit);
                e->purchasePermit.reset();
            }
            e->state=State::Blocked;
        }

        // Exact typed native owner verifies local postimage before this
        // call under the original publication gate. No callback here.
        std::optional<MutationOutcome> CompleteNativePurchaseRelease(DurableCharacterFence const& fence,
            ManagedSessionAttachment const& session,uint64 operation)
        {
            if (!MatchesNativePurchaseHeld(fence,session,operation,State::PurchaseNativeReleaseReady)) return std::nullopt;
            auto* e=FindKey(fence.key);
            if (!e->proofResult || !e->proofResult->value_or(false) || !e->nativePurchaseReleaseStamp)
            { e->state=State::Blocked; return std::nullopt; }
            auto outcome=*e->purchaseOutcome;
            auto next=fence; next.revision+=outcome==MutationOutcome::VerifiedCommit?3:2;
            if (!_leases.ResolvePurchase({Identity(fence),fence.revision,operation,next.revision,outcome,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return std::nullopt; }
            e->fence=std::move(next);
            e->saveDelivery.reset(); e->proofResult.reset(); e->nativePurchaseReleaseStamp.reset();
            e->state=State::PurchaseSettled;
            return TakePurchaseResultInternal(fence.key,operation,true);
        }

    public:
        bool SubmitMoneySave(ManagedMoneySave save)
        {
            auto* e=FindKey(save.fence.key);
            if (!e || e->state!=State::SavePreparing || !e->fence || !e->savePermit ||
                save.saveId!=e->savePermit->operationId || !SameFence(*e->fence,save.fence) ||
                !ManagedCharacterSaveSql::Valid(save)) return false;
            auto tx=ManagedCharacterSaveSql::Build(save,MutationOutcome::VerifiedCommit,RequiresSharedSaveChecks(*e));
            e->save=std::move(save);
            auto permit=*e->savePermit;
            e->savePermit.reset();
            if (!SubmitOrdered(*e,permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::Saving;
            return true;
        }

        // Isolated first repair candidate only. No NPC handler or module
        // runtime caller. Reserve the SAME lane before immutable capture.
        // Drain is a caller precondition, not a new coverage attestation.
        std::optional<DurableCharacterFence> BeginRepairFixture(DurableClaimKey const& key,uint64 attempt,
            ManagedSessionAttachment const& session,bool exclusiveDrainVerified,bool durableIntentFixture=false)
        {
            if (!exclusiveDrainVerified || !ReadAttachedFence(key.guid,key.account,session)) return std::nullopt;
            if (!durableIntentFixture)
            {
                auto fence=BeginMoneySave(key,attempt);
                if (fence) FindKey(key)->state=State::RepairFixturePreparing;
                return fence;
            }
            // Explicit fixture mode only; same existing session lease and
            // ordered lane. Reviewed stable intent schema required.
            auto* e=FindKey(key);
            if (!e || e->state!=State::Attached || !e->fence || !attempt) return std::nullopt;
            auto id=Identity(*e->fence);
            if (!_leases.MayAdmitOrdinaryWork(id,e->fence->revision)) return std::nullopt;
            auto permit=_dispatcher.TryReserveRepairPreparation(key.guid,attempt);
            if (!permit) return std::nullopt;
            e->ticket=permit->ticket;
            e->savePermit=*permit;
            e->durableRepairIntent=true;
            if (!_leases.HoldSave(id,e->fence->revision,attempt,false))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return std::nullopt; }
            e->state=State::RepairFixturePreparing;
            return e->fence;
        }

        // Read-only native Player capture boundary. Exact live session
        // identity is independently checked by WorldSession before use.
        bool MatchesRepairFixturePreparation(ManagedRepairFixture const& plan)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==State::RepairFixturePreparing && e->fence && e->savePermit &&
                SameFence(*e->fence,plan.fence) && e->savePermit->operationId==plan.attempt &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.attempt) &&
                ManagedRepairFixtureSql::Valid(plan);
        }

        bool SubmitRepairFixture(ManagedRepairFixture plan,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::RepairFixturePreparing || !e->fence || !e->savePermit ||
                !SameFence(*e->fence,plan.fence) || e->savePermit->operationId!=plan.attempt ||
                !MatchesSessionAttachment(plan.fence,session) ||
                !_leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.attempt) ||
                !ManagedRepairFixtureSql::Valid(plan)) return false;
            auto permit=*e->savePermit;
            try
            {
                auto tx=e->durableRepairIntent?SharedServiceAdmissionFixtureSql::ReserveRepairWithIntent(plan):
                    ManagedRepairFixtureSql::Build(plan);
                e->repairFixture=std::move(plan);
                e->savePermit.reset();
                if (SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=e->durableRepairIntent?State::RepairIntentReserving:State::RepairFixtureSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->savePermit.reset(); }
            e->state=State::Blocked;
            return false;
        }

        // Generated-key reservation only. Local operation identity is
        // deliberately distinct from the database-generated attempt ID.
        // No new ownership registry, effect, release or runtime caller.
        std::optional<DurableCharacterFence> BeginGeneratedRepairFixture(DurableClaimKey const& key,uint64 operation,
            ManagedSessionAttachment const& session,bool exclusiveDrainVerified)
        {
            auto fence=BeginRepairFixture(key,operation,session,exclusiveDrainVerified,true);
            if (!fence) return std::nullopt;
            auto* e=FindKey(key);
            e->generatedRepairOperation=operation;
            e->state=State::GeneratedRepairPreparing;
            return fence;
        }

        bool SubmitGeneratedRepairFixture(ManagedRepairFixture plan,uint64 operation,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::GeneratedRepairPreparing || !e->fence || !e->savePermit ||
                !operation || e->generatedRepairOperation!=operation || e->savePermit->operationId!=operation ||
                !SameFence(*e->fence,plan.fence) || !MatchesSessionAttachment(plan.fence,session) ||
                !_leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,operation) ||
                !GeneratedRepairReservationFixtureSql::Valid(plan)) return false;
            auto permit=*e->savePermit;
            try
            {
                auto tx=GeneratedRepairReservationFixtureSql::Build(plan);
                e->repairFixture=std::move(plan);
                e->savePermit.reset();
                if (SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::GeneratedRepairReserving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->savePermit.reset(); }
            e->state=State::Blocked;
            return false;
        }

        // Same original reservation lane, now with the complete typed
        // frozen quote. Do not allow downgrade to a preimage-only route.
        std::optional<DurableCharacterFence> BeginFrozenRepairFixture(DurableClaimKey const& key,uint64 operation,
            ManagedSessionAttachment const& session,bool exclusiveDrainVerified)
        {
            // Allocate before reserving the original lane. The token
            // cannot be replaced after any phase or interruption.
            if (!operation || !session.generation) return std::nullopt;
            auto token=std::make_shared<RepairPublicationInterruption>(operation,session.generation);
            auto fence=BeginGeneratedRepairFixture(key,operation,session,exclusiveDrainVerified);
            if (!fence) return std::nullopt;
            auto* e=FindKey(key);
            e->repairInterruption=std::move(token);
            e->historicalRepairAttempt.reset();
            e->noDebitReconciliationStamp.reset();
            e->state=State::FrozenRepairPreparing;
            return fence;
        }

        // Exact original token during preparation only, never takeover or
        // authority to publish, mutate or release.
        std::shared_ptr<RepairProducerInterruptionSignal const> ReadFrozenRepairProducerSignal(
            DurableCharacterFence const& fence,uint64 operation,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(fence.key);
            if (!e || e->state!=State::FrozenRepairPreparing || !e->repairInterruption ||
                !operation || e->generatedRepairOperation!=operation ||
                !MatchesSessionAttachment(fence,session) ||
                !_leases.HasOrdinarySaveHold(Identity(fence),fence.revision,operation))
                return {};
            return std::make_shared<RepairProducerInterruptionSignal const>(e->repairInterruption,operation,session.generation);
        }

        // Owner-context fixture signal. Not mutation permission,
        // cancellation or release.
        std::optional<RepairPublicationInterruption::Boundary> InterruptFrozenRepairFixture(
            DurableCharacterFence const& fence,uint64 operation,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(fence.key);
            if (!e || !e->repairInterruption || !operation || e->generatedRepairOperation!=operation ||
                !MatchesSessionAttachment(fence,session) ||
                !_leases.HasOrdinarySaveHold(Identity(fence),fence.revision,operation))
                return std::nullopt;
            switch (e->state)
            {
                case State::FrozenRepairPreparing: case State::FrozenRepairReserving:
                case State::FrozenRepairProof: case State::FrozenRepairReservedHeld:
                case State::FrozenRepairEffectSaving: case State::FrozenRepairEffectProof:
                case State::FrozenRepairEffectHeld:
                    return e->repairInterruption->Interrupt(operation,session.generation);
                default: return std::nullopt;
            }
        }

        // Cancellation of a LOCAL preparation only. The original SQL
        // transaction must never have been submitted. No timer, uncertain
        // ack, reserved journal or committed effect may enter this path.
        bool BeginUnpublishedFrozenRepairCancellationFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=State::FrozenRepairPreparing || !e->fence || !e->savePermit ||
                e->frozenRepairQuote || e->repairFixture || e->generatedRepairAttempt || e->saveDelivery ||
                !operation || e->generatedRepairOperation!=operation ||
                e->savePermit->operationId!=operation || e->savePermit->ticket!=e->ticket ||
                !SameFence(*e->fence,p.fence) || !MatchesSessionAttachment(p.fence,session) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !_dispatcher.MatchesUnpublishedRepairPreparation(*e->savePermit) ||
                !FrozenRepairQuoteFixtureSql::Valid(quote)) return false;
            try
            {
                auto proof=ManagedCharacterAdmissionSql::Current(p.fence)+" AND "+
                    ManagedRepairFixtureSql::ExactImage(p,false)+" AND "+
                    ManagedRepairFixtureSql::ClearPurchase(p)+" AND "+
                    ManagedCharacterAdmissionSql::ClearSharedChallengeHold(p.fence.key.guid);
                e->frozenRepairQuote=quote;
                StartProof(*e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",proof)),
                    State::FrozenRepairUnpublishedProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Dormant fixture-only confirmation. A future native caller must
        // also prove actual unchanged local owner state and continued
        // exclusion across the readback and completion, not infer these
        // from the fresh SQL result or from an expired offer.
        bool MatchesUnpublishedFrozenRepairCancellationReady(FrozenRepairQuoteFixture const& quote,uint64 operation,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=State::FrozenRepairUnpublishedReady || !e->fence || !e->savePermit ||
                !e->frozenRepairQuote || e->repairFixture || e->generatedRepairAttempt || e->saveDelivery ||
                !operation || e->generatedRepairOperation!=operation ||
                e->savePermit->operationId!=operation || e->savePermit->ticket!=e->ticket ||
                !SameFence(*e->fence,p.fence) || !MatchesSessionAttachment(p.fence,session) ||
                quote.attachmentGeneration!=session.generation ||
                !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !_dispatcher.MatchesUnpublishedRepairPreparation(*e->savePermit)) return false;
            return true;
        }

        bool ConfirmUnpublishedFrozenRepairCancellationFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            ManagedSessionAttachment const& session,bool unchangedOwnerAndExclusiveWritersVerified)
        {
            if (!MatchesUnpublishedFrozenRepairCancellationReady(quote,operation,session)) return false;
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!unchangedOwnerAndExclusiveWritersVerified ||
                !e->proofResult || !e->proofResult->value_or(false))
            { e->state=State::Blocked; return false; }
            // Local-only transitions with no callbacks or SQL. No durable
            // revision increment, no journal mutation and no payment retry.
            if (!_dispatcher.CancelUnpublishedRepairPreparation(*e->savePermit) ||
                !_leases.CancelUnpublishedRepairHold(Identity(p.fence),p.fence.revision,operation))
            { e->state=State::Blocked; return false; }
            e->savePermit.reset();
            e->frozenRepairQuote.reset();
            e->proofResult.reset();
            e->generatedRepairOperation=0;
            e->repairInterruption.reset();
            e->durableRepairIntent=false;
            e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        bool SubmitFrozenRepairFixture(FrozenRepairQuoteFixture quote,uint64 operation,ManagedSessionAttachment const& session,
            std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            auto const& plan=quote.preimage;
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::FrozenRepairPreparing || !e->fence || !e->savePermit || !e->repairInterruption ||
                !operation || e->generatedRepairOperation!=operation || e->savePermit->operationId!=operation ||
                !SameFence(*e->fence,plan.fence) || !MatchesSessionAttachment(plan.fence,session) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,operation) ||
                !FrozenRepairQuoteFixtureSql::Valid(quote)) return false;
            auto permit=*e->savePermit;
            try
            {
                auto tx=FrozenRepairQuoteFixtureSql::Build(quote);
                e->repairFixture=plan;
                e->frozenRepairQuote=std::move(quote);
                e->savePermit.reset();
                if (SubmitOrderedFrozenRepair(*e,permit,std::move(tx),*e->repairInterruption,
                        session.generation,expectedIdlePublication))
                { e->state=State::FrozenRepairReserving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->savePermit.reset(); }
            e->state=State::Blocked;
            return false;
        }

        // Historical held reservation proof only. This does not establish
        // current pricing, interaction, quote expiry or authority to pay.
        std::optional<uint64> ReadFrozenRepairAttemptHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,
            ManagedSessionAttachment const& session)
        {
            auto const& plan=quote.preimage;
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::FrozenRepairReservedHeld || !e->frozenRepairQuote || !e->fence ||
                !operation || e->generatedRepairOperation!=operation || !SameFence(*e->fence,plan.fence) ||
                !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                !MatchesSessionAttachment(plan.fence,session) || quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,operation) ||
                !e->generatedRepairAttempt || !e->generatedRepairAttempt->value_or(0)) return std::nullopt;
            return e->generatedRepairAttempt->value();
        }

        // Diagnostic only, after original acknowledged reservation
        // readback. Blocked deliberately fails MatchesSessionAttachment;
        // compare the retained attachment identity without granting any
        // live attachment, mutation, cancellation or release authority.
        // The observation is historical, NOT a fresh open-journal proof.
        std::optional<uint64> ReadObservedBlockedFrozenRepairAttemptFixture(FrozenRepairQuoteFixture const& quote,
            uint64 operation,ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=State::Blocked || !e->fence || !e->session ||
                !e->session->Same(session) || !SameFence(*e->fence,p.fence) ||
                !operation || e->generatedRepairOperation!=operation ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !e->historicalRepairAttempt || !*e->historicalRepairAttempt)
                return std::nullopt;
            return *e->historicalRepairAttempt;
        }

        // Exact original operation, generated ID and quote must match
        // the retained reservation. Owner revalidation is a prerequisite,
        // not an attestation of real gameplay coverage in this fixture.
        bool DecideFrozenRepairFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,bool exactLiveQuoteAndCoverage,
            std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            auto id=ReadFrozenRepairAttemptHeld(quote,operation,session);
            if (!id || *id!=attempt) return false;
            auto* e=FindKey(quote.preimage.fence.key);
            if (!exactLiveQuoteAndCoverage || !e->repairInterruption) { e->state=State::Blocked; return false; }
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request || request->operationId!=operation) { e->state=State::Blocked; return false; }
            auto permit=_dispatcher.AdvanceRepairEffect(*request);
            if (!permit) { e->state=State::Blocked; return false; }
            try
            {
                auto tx=FrozenRepairQuoteFixtureSql::BuildEffect(*e->frozenRepairQuote,attempt);
                if (SubmitOrderedFrozenRepair(*e,*permit,std::move(tx),*e->repairInterruption,
                        session.generation,expectedIdlePublication))
                { e->state=State::FrozenRepairEffectSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(*permit); }
            e->state=State::Blocked;
            return false;
        }

        // Explicit disposable continuation only. Do not use the
        // diagnostic historical ID as live attachment or cancellation
        // authority. Require the retained identity, lease, original
        // acknowledged reservation, and sticky pre-effect interruption.
        bool SubmitRepairNoDebitFenceFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,bool exactOwnerPreimageAndCoverage,
            std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            if (!exactOwnerPreimageAndCoverage || !operation || !attempt) return false;
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || !e->fence || !e->session || !e->session->Same(session) ||
                !SameFence(*e->fence,p.fence) || e->generatedRepairOperation!=operation ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation || !e->repairInterruption ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !e->historicalRepairAttempt || *e->historicalRepairAttempt!=attempt) return false;
            if (e->state!=State::FrozenRepairReservedHeld && e->state!=State::Blocked) return false;
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request || request->operationId!=operation ||
                !((request->purchasePhase==PurchasePhase::RepairReservation &&
                    request->observation==Observation::Acknowledged) ||
                  (e->state==State::Blocked && request->purchasePhase==PurchasePhase::RepairEffect &&
                    request->observation==Observation::NeverSubmitted))) return false;
            // Interruption is irreversible. Never continue after an effect
            // claim (even when later SQL submission may have failed).
            if (e->repairInterruption->Interrupt(operation,session.generation)!=
                RepairPublicationInterruption::Boundary::AfterReservationClaim)
            { e->state=State::Blocked; return false; }
            auto permit=_dispatcher.AdvanceRepairNoDebitFence(*request);
            if (!permit) { e->state=State::Blocked; return false; }
            try
            {
                auto tx=RepairNoDebitFenceFixtureSql::Build(*e->frozenRepairQuote,attempt,operation);
                if (SubmitOrdered(*e,*permit,std::move(tx),expectedIdlePublication))
                { e->state=State::RepairNoDebitFenceSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(*permit); }
            e->state=State::Blocked;
            return false;
        }

        // Historical fenced observation, no delivery or release. The
        // original local fence/lease remain unchanged until a future
        // dedicated owner reconciliation phase. No payment can restart.
        bool MatchesRepairNoDebitFenceHeldFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=State::RepairNoDebitFenceHeld || !e->fence || !e->session ||
                !e->session->Same(session) || !SameFence(*e->fence,p.fence) ||
                !operation || e->generatedRepairOperation!=operation || !attempt ||
                !e->historicalRepairAttempt || *e->historicalRepairAttempt!=attempt ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation)) return false;
            auto request=_dispatcher.Recovery(e->ticket);
            return request && request->operationId==operation &&
                request->purchasePhase==PurchasePhase::RepairNoDebitFence &&
                request->observation==Observation::Acknowledged &&
                _dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairNoDebitFenceVerified);
        }

        // Recheck the entire narrow unchanged preimage and original
        // fence evidence before changing only retained ownership metadata.
        // No restoration of gold, items, dirty fields or mandatory effects.
        bool BeginRepairNoDebitReconciliationFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            if (!MatchesRepairNoDebitFenceHeldFixture(quote,operation,attempt,session)) return false;
            auto* e=FindKey(quote.preimage.fence.key);
            try
            {
                auto predicate=RepairNoDebitFenceFixtureSql::Proof(quote,attempt,operation);
                auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
                if (!stamp || (expectedIdlePublication && *stamp!=*expectedIdlePublication)) return false; // local busy observation only
                e->noDebitReconciliationStamp=*stamp;
                StartProof(*e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)),
                    State::RepairNoDebitReconciliationProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Fixture-only local owner attestation. A different live image is
        // not reconciled by restoring it; keep the original hold instead.
        bool ConfirmRepairNoDebitReconciliationFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,RepairProducerPreimageSql::Image const& local,
            uint32 localMoney,bool exactOwnerPreimageAndCoverage)
        {
            auto const& p=quote.preimage;
            auto const& f=p.fence;
            auto* e=FindKey(f.key);
            if (!e || e->state!=State::RepairNoDebitReconciliationReady || !e->fence || !e->session ||
                !e->session->Same(session) || !SameFence(*e->fence,f) ||
                !operation || e->generatedRepairOperation!=operation || !attempt ||
                !e->historicalRepairAttempt || *e->historicalRepairAttempt!=attempt ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(f),f.revision,operation)) return false;
            if (!exactOwnerPreimageAndCoverage || !SameFence(local.owner,f) ||
                local.item!=p.item || local.entry!=p.entry || local.slot!=p.slot ||
                local.durability!=p.durability || localMoney!=p.beforeMoney ||
                !e->proofResult || !e->proofResult->value_or(false) || !e->noDebitReconciliationStamp)
            { e->state=State::Blocked; return false; }
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request || request->operationId!=operation)
            { e->state=State::Blocked; return false; }
            bool changed=false;
            auto gate=_dispatcher.TryAcquireNoDebitReconciliationGate(*request,*e->noDebitReconciliationStamp,changed);
            if (!gate.owns_lock())
            {
                if (changed) e->state=State::Blocked;
                return false; // busy may retry observation, never SQL
            }
            // Under the existing short publication gate: no callbacks,
            // database calls, Player mutations or allocating operations.
            if (f.revision==std::numeric_limits<uint64>::max() ||
                !_leases.AdvanceHeldRepairFence(Identity(f),f.revision,operation,f.revision+1))
            { e->state=State::Blocked; return false; }
            e->fence->revision=f.revision+1;
            e->state=State::RepairNoDebitReconciledHeld;
            return true;
        }

        // Historical metadata reconciliation only, not current DB proof.
        // The original quote remains unchanged; the local lease now
        // carries the fenced revision and cannot use ordinary save release.
        bool MatchesRepairNoDebitReconciledHeldFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto const& f=p.fence;
            auto* e=FindKey(f.key);
            if (!e || e->state!=State::RepairNoDebitReconciledHeld || !e->fence || !e->session ||
                !e->session->Same(session) || !SameKey(e->fence->key,f.key) || e->fence->epoch!=f.epoch ||
                f.revision==std::numeric_limits<uint64>::max() || e->fence->revision!=f.revision+1 ||
                !operation || e->generatedRepairOperation!=operation || !attempt ||
                !e->historicalRepairAttempt || *e->historicalRepairAttempt!=attempt ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation ||
                !_leases.HasFencedRepairHold(Identity(f),e->fence->revision,operation)) return false;
            auto request=_dispatcher.Recovery(e->ticket);
            return request && request->operationId==operation &&
                request->purchasePhase==PurchasePhase::RepairNoDebitFence &&
                request->observation==Observation::Acknowledged &&
                _dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairNoDebitFenceVerified);
        }

        // Proposed isolated terminal only: unchanged local owner
        // image must still be exact. Later dirty native events are not
        // supported and cannot be erased to make this path succeed.
        bool SubmitRepairNoDebitTerminalFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,uint64 resolvedAt,
            RepairProducerPreimageSql::Image const& local,uint32 localMoney,bool exactOwnerPreimageAndCoverage,
            std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            if (!MatchesRepairNoDebitReconciledHeldFixture(quote,operation,attempt,session)) return false;
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!resolvedAt || resolvedAt<p.prepared || !exactOwnerPreimageAndCoverage ||
                !SameFence(local.owner,*e->fence) || local.item!=p.item || local.entry!=p.entry ||
                local.slot!=p.slot || local.durability!=p.durability || localMoney!=p.beforeMoney)
            { e->state=State::Blocked; return false; }
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request || request->operationId!=operation) { e->state=State::Blocked; return false; }
            auto permit=_dispatcher.AdvanceRepairNoDebitTerminal(*request);
            if (!permit) { e->state=State::Blocked; return false; }
            e->repairResolvedAt=resolvedAt;
            try
            {
                auto tx=RepairNoDebitTerminalFixtureSql::Build(quote,attempt,operation,resolvedAt);
                if (SubmitOrdered(*e,*permit,std::move(tx),expectedIdlePublication))
                { e->state=State::RepairNoDebitTerminalSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(*permit); }
            e->state=State::Blocked;
            return false;
        }

        // Historical terminal observation only. No local lease release.
        bool MatchesRepairNoDebitTerminalHeldFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session)
        {
            return MatchesRepairNoDebitReleaseState(quote,operation,attempt,session,State::RepairNoDebitTerminalHeld);
        }

        bool BeginRepairNoDebitReleaseFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            if (!MatchesRepairNoDebitTerminalHeldFixture(quote,operation,attempt,session)) return false;
            auto* e=FindKey(quote.preimage.fence.key);
            try
            {
                auto predicate=RepairNoDebitTerminalFixtureSql::Proof(quote,attempt,operation,e->repairResolvedAt)
                    +" AND "+ManagedCharacterAdmissionSql::ClearSharedChallengeHold(quote.preimage.fence.key.guid);
                auto stamp=CharacterDatabase.TryObserveRepairReleasePoolIdle();
                if (!stamp || (expectedIdlePublication && *stamp!=*expectedIdlePublication)) return false;
                e->noDebitReconciliationStamp=*stamp;
                StartProof(*e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)),
                    State::RepairNoDebitReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Narrow disposable release, not a native Player attestation.
        // Recheck the unchanged local image; never restore an older image.
        bool ConfirmRepairNoDebitReleaseFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,RepairProducerPreimageSql::Image const& local,
            uint32 localMoney,bool ownerStateRecoveredAndExclusiveWritersVerified)
        {
            if (!MatchesRepairNoDebitReleaseState(quote,operation,attempt,session,State::RepairNoDebitReleaseReady))
                return false;
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!ownerStateRecoveredAndExclusiveWritersVerified || !SameFence(local.owner,*e->fence) ||
                local.item!=p.item || local.entry!=p.entry || local.slot!=p.slot ||
                local.durability!=p.durability || localMoney!=p.beforeMoney ||
                !e->proofResult || !e->proofResult->value_or(false) || !e->noDebitReconciliationStamp)
            { e->state=State::Blocked; return false; }
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request || request->operationId!=operation) { e->state=State::Blocked; return false; }
            bool changed=false;
            auto gate=_dispatcher.TryAcquireNoDebitTerminalReleaseGate(*request,*e->noDebitReconciliationStamp,changed);
            if (!gate.owns_lock())
            {
                if (changed) e->state=State::Blocked;
                return false;
            }
            // The dispatcher has no pending callbacks. Complete before
            // releasing the lease: any failure keeps ordinary work blocked.
            // Owner-thread only; no callback, SQL or publication between.
            if (!_dispatcher.CompleteNoDebitTerminalRelease(*request) ||
                !_leases.ReleaseFencedRepairHold(Identity(*e->fence),e->fence->revision,operation))
            { e->state=State::Blocked; return false; }
            e->frozenRepairQuote.reset(); e->repairFixture.reset(); e->generatedRepairAttempt.reset();
            e->historicalRepairAttempt.reset(); e->noDebitReconciliationStamp.reset();
            e->generatedRepairOperation=0; e->repairResolvedAt=0;
            e->repairInterruption.reset(); e->saveDelivery.reset(); e->proofResult.reset();
            e->purchaseProofResult.reset(); e->ticket=0;
            e->state=State::Attached;
            return true;
        }

    private:
        bool MatchesRepairNoDebitReleaseState(FrozenRepairQuoteFixture const& quote,uint64 operation,
            uint64 attempt,ManagedSessionAttachment const& session,State expected)
        {
            auto const& f=quote.preimage.fence;
            auto* e=FindKey(f.key);
            if (!e || e->state!=expected || !e->fence || !e->session ||
                !e->session->Same(session) || !SameKey(e->fence->key,f.key) || e->fence->epoch!=f.epoch ||
                f.revision==std::numeric_limits<uint64>::max() || e->fence->revision!=f.revision+1 ||
                !operation || e->generatedRepairOperation!=operation || !attempt ||
                !e->historicalRepairAttempt || *e->historicalRepairAttempt!=attempt ||
                !e->frozenRepairQuote || !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                quote.attachmentGeneration!=session.generation || !e->repairResolvedAt ||
                !_leases.HasFencedRepairHold(Identity(f),e->fence->revision,operation)) return false;
            auto request=_dispatcher.Recovery(e->ticket);
            return request && request->operationId==operation &&
                request->purchasePhase==PurchasePhase::RepairNoDebitTerminal &&
                request->observation==Observation::Acknowledged &&
                _dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairNoDebitTerminalVerified);
        }

    public:
        // Historical committed evidence, not permission to reconcile or
        // release. Keep original local operation and owner lease held.
        bool MatchesFrozenRepairEffectHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            return e && e->state==State::FrozenRepairEffectHeld && e->saveDelivery &&
                e->frozenRepairQuote && e->fence && SameFence(*e->fence,p.fence) &&
                operation && e->generatedRepairOperation==operation && attempt &&
                e->generatedRepairAttempt && e->generatedRepairAttempt->value_or(0)==attempt &&
                FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) &&
                MatchesSessionAttachment(p.fence,session) && quote.attachmentGeneration==session.generation &&
                _leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation);
        }

        // Consume reconciliation authority once, using the original local
        // operation for the lease, never the generated database attempt.
        bool ClaimFrozenRepairReconciliation(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesFrozenRepairEffectHeld(quote,operation,attempt,session)) return false;
            FindKey(quote.preimage.fence.key)->state=State::FrozenRepairReconciling;
            return true;
        }

        bool MatchesFrozenRepairReconciliation(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            return e && e->state==State::FrozenRepairReconciling && e->saveDelivery &&
                e->frozenRepairQuote && e->fence && SameFence(*e->fence,p.fence) &&
                operation && e->generatedRepairOperation==operation && attempt &&
                e->generatedRepairAttempt && e->generatedRepairAttempt->value_or(0)==attempt &&
                FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) &&
                MatchesSessionAttachment(p.fence,session) && quote.attachmentGeneration==session.generation &&
                _leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation);
        }

        bool FinishFrozenRepairReconciliationHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,bool exactLocalPostimage)
        {
            if (!MatchesFrozenRepairReconciliation(quote,operation,attempt,session)) return false;
            FindKey(quote.preimage.fence.key)->state=exactLocalPostimage?State::FrozenRepairReconciledHeld:State::Blocked;
            // Neither result resolves the lease, consumes delivery, advances
            // the local fence or settles the original Challenge journal.
            return exactLocalPostimage;
        }

        bool BlockFrozenRepairEffectHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesFrozenRepairEffectHeld(quote,operation,attempt,session)) return false;
            FindKey(quote.preimage.fence.key)->state=State::Blocked;
            return true;
        }

        bool MatchesFrozenRepairReconciledHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            return e && e->state==State::FrozenRepairReconciledHeld && e->saveDelivery &&
                e->frozenRepairQuote && e->fence && SameFence(*e->fence,p.fence) &&
                operation && e->generatedRepairOperation==operation && attempt &&
                e->generatedRepairAttempt && e->generatedRepairAttempt->value_or(0)==attempt &&
                FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) &&
                MatchesSessionAttachment(p.fence,session) && quote.attachmentGeneration==session.generation &&
                _leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation);
        }

        bool BlockFrozenRepairReconciledHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesFrozenRepairReconciledHeld(quote,operation,attempt,session)) return false;
            FindKey(quote.preimage.fence.key)->state=State::Blocked;
            return true;
        }

    private:
        // Exact held evidence builder.
        CharacterDatabaseTransaction BuildReconciliationEvidenceHeld(
            FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!OnOwner() || _pumping || !MatchesFrozenRepairReconciledHeld(quote,operation,attempt,session))
                return {};
            return RepairReconciliationEvidenceFixtureSql::Build(quote,attempt);
        }

    public:
        // Isolated fixture only. No live caller or release authority.
        bool SubmitRepairEvidenceFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            auto* e=FindKey(quote.preimage.fence.key);
            try
            {
                auto tx=BuildReconciliationEvidenceHeld(quote,operation,attempt,session);
                if (!tx || !e) return false;
                auto permit=_dispatcher.ContinueRepairEvidence(*e->saveDelivery);
                if (!permit) return false;
                e->saveDelivery.reset();
                e->purchaseProofResult.reset();
                e->state=State::Blocked;
                if (!SubmitOrdered(*e,*permit,std::move(tx),expectedIdlePublication)) return false;
                e->state=State::RepairEvidenceSaving;
                return true;
            }
            catch (...) { if (e) e->state=State::Blocked; return false; }
        }

        // Exact retained, acknowledged and independently verified evidence.
        // This is an owner-context observation, never release authority.
        bool MatchesRepairEvidenceHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            return e && e->state==State::RepairEvidenceHeld && e->saveDelivery &&
                e->frozenRepairQuote && e->fence && SameFence(*e->fence,p.fence) &&
                operation && e->generatedRepairOperation==operation && attempt &&
                e->generatedRepairAttempt && e->generatedRepairAttempt->value_or(0)==attempt &&
                FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) &&
                MatchesSessionAttachment(p.fence,session) && quote.attachmentGeneration==session.generation &&
                _leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation);
        }

        // An exact owner observing stale local state may quarantine this
        // phase, but a stale/foreign identity cannot block another operation.
        bool BlockRepairEvidenceHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesRepairEvidenceHeld(quote,operation,attempt,session)) return false;
            FindKey(quote.preimage.fence.key)->state=State::Blocked;
            return true;
        }

        // Historical terminal proof only. Keep the original local fence and
        // lease; the durable revision has advanced but release is not armed.
        std::optional<uint64> ReadRepairTerminalHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=State::RepairTerminalHeld || !e->saveDelivery ||
                !e->frozenRepairQuote || !e->fence || !SameFence(*e->fence,p.fence) ||
                !operation || e->generatedRepairOperation!=operation || !attempt ||
                !e->generatedRepairAttempt || e->generatedRepairAttempt->value_or(0)!=attempt ||
                !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                !MatchesSessionAttachment(p.fence,session) || quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !e->repairResolvedAt || e->repairResolvedAt<p.prepared)
                return std::nullopt;
            return e->repairResolvedAt;
        }

        // Quarantine only the exact retained terminal operation. Never
        // allow a foreign session, stale identity or generic caller to
        // discard another operation's hold or release authority.
        bool BlockRepairTerminalReleaseHeld(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesRepairTerminalReleaseFixture(quote,operation,attempt,session,State::RepairTerminalHeld))
                return false;
            FindKey(quote.preimage.fence.key)->state=State::Blocked;
            return true;
        }

        // Exact terminal release is deliberately separate from settlement.
        // The original delivery, owner fence and lease remain held during
        // the fresh independent database readback. No live caller exists.
        bool BeginRepairTerminalReleaseFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesRepairTerminalReleaseFixture(quote,operation,attempt,session,State::RepairTerminalHeld))
                return false;
            auto* e=FindKey(quote.preimage.fence.key);
            try
            {
                auto proof=RepairTerminalSettlementFixtureSql::Proof(quote,attempt,e->repairResolvedAt)+" AND "+
                    ManagedCharacterAdmissionSql::ClearSharedChallengeHold(quote.preimage.fence.key.guid);
                StartProof(*e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",proof)),State::RepairTerminalReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        bool MatchesRepairTerminalReleaseReady(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session)
        {
            return MatchesRepairTerminalReleaseFixture(quote,operation,attempt,session,State::RepairTerminalReleaseReady);
        }

        // Fixture attestation only. Native owner reconciliation, independent
        // writer exclusion and actual Player dirty-state proof are still
        // mandatory before any live caller may use this boundary.
        bool ConfirmRepairTerminalReleaseFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,RepairProducerPreimageSql::Image const& localPostimage,
            uint32 localMoney,bool ownerStateRecoveredAndExclusiveWritersVerified)
        {
            if (!MatchesRepairTerminalReleaseFixture(quote,operation,attempt,session,State::RepairTerminalReleaseReady))
                return false;
            auto const& p=quote.preimage;
            auto const& f=p.fence;
            auto* e=FindKey(f.key);
            if (!ownerStateRecoveredAndExclusiveWritersVerified ||
                !SameFence(localPostimage.owner,f) || localPostimage.item!=p.item ||
                localPostimage.entry!=p.entry || localPostimage.slot!=p.slot ||
                localPostimage.durability!=p.maximum || localMoney!=p.beforeMoney-p.cost ||
                !e->proofResult || !e->proofResult->value_or(false))
            { e->state=State::Blocked; return false; }
            auto next=f; ++next.revision;
            // No owner callback or new producer between local transitions.
            // Any failed transition retains a blocked coordinator entry.
            if (!_leases.ResolveSave({Identity(f),f.revision,operation,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteRepairTerminalDelivery(*e->saveDelivery))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->frozenRepairQuote.reset(); e->repairFixture.reset(); e->generatedRepairAttempt.reset();
            e->historicalRepairAttempt.reset();
            e->generatedRepairOperation=0; e->repairResolvedAt=0;
            e->repairInterruption.reset();
            e->saveDelivery.reset(); e->proofResult.reset(); e->purchaseProofResult.reset();
            e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        // Disposable fixture only. No runtime activation or automatic release.
        bool SubmitRepairTerminalFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,uint64 resolvedAt,std::optional<uint64> expectedIdlePublication=std::nullopt)
        {
            if (!MatchesRepairEvidenceHeld(quote,operation,attempt,session) ||
                !resolvedAt || resolvedAt<quote.preimage.prepared)
                return false;
            auto* e=FindKey(quote.preimage.fence.key);
            try
            {
                auto tx=RepairTerminalSettlementFixtureSql::Build(quote,attempt,resolvedAt);
                auto permit=_dispatcher.ContinueRepairTerminal(*e->saveDelivery);
                if (!permit) return false;
                e->saveDelivery.reset();
                e->purchaseProofResult.reset();
                e->repairResolvedAt=resolvedAt;
                e->state=State::Blocked;
                if (!SubmitOrdered(*e,*permit,std::move(tx),expectedIdlePublication)) return false;
                e->state=State::RepairTerminalSaving;
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Only returns the exact retained identity after ORIGINAL positive
        // ack and dispatcher-bound async readback. Not an effect permit.
        std::optional<uint64> ReadGeneratedRepairAttemptHeld(ManagedRepairFixture const& plan,uint64 operation,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::GeneratedRepairReservedHeld || !e->repairFixture || !e->fence ||
                !operation || e->generatedRepairOperation!=operation || !SameFence(*e->fence,plan.fence) ||
                !ManagedRepairFixtureSql::Same(*e->repairFixture,plan) ||
                !MatchesSessionAttachment(plan.fence,session) ||
                !_leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,operation) ||
                !e->generatedRepairAttempt || !e->generatedRepairAttempt->value_or(0)) return std::nullopt;
            return e->generatedRepairAttempt->value();
        }

        // An independently proven reservation does not authorize effect
        // until the original owner revalidates the exact live preimage.
        bool MatchesReservedRepairFixture(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->durableRepairIntent && e->state==State::RepairIntentReserved &&
                e->repairFixture && e->fence && SameFence(*e->fence,plan.fence) &&
                ManagedRepairFixtureSql::Same(*e->repairFixture,plan) && MatchesSessionAttachment(plan.fence,session) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.attempt);
        }

        bool DecideReservedRepairFixture(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session,
            bool exactLivePreimageAndCoverage)
        {
            if (!MatchesReservedRepairFixture(plan,session)) return false;
            auto* e=FindKey(plan.fence.key);
            if (!exactLivePreimageAndCoverage) { e->state=State::Blocked; return false; }
            auto request=_dispatcher.Recovery(e->ticket);
            if (!request) { e->state=State::Blocked; return false; }
            auto permit=_dispatcher.AdvanceRepairEffect(*request);
            if (!permit) { e->state=State::Blocked; return false; }
            try
            {
                auto tx=ManagedRepairFixtureSql::Build(*e->repairFixture,true);
                if (SubmitOrdered(*e,*permit,std::move(tx)))
                { e->state=State::RepairFixtureSaving; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(*permit); }
            e->state=State::Blocked;
            return false;
        }

        // This is a read-only held delivery check, NOT a success response
        // to an NPC. No release method until actual native dirty/stat
        // reconciliation and durable cross-feature admission are reviewed.
        bool MatchesHeldRepairFixture(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==State::RepairFixtureHeld && e->repairFixture && e->saveDelivery &&
                e->fence && SameFence(*e->fence,plan.fence) && MatchesSessionAttachment(plan.fence,session) &&
                ManagedRepairFixtureSql::Same(*e->repairFixture,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.attempt);
        }

        // The original positive async acknowledgement and independent
        // postimage are already required to enter RepairFixtureHeld.
        // Consume local reconciliation permission BEFORE any native hook.
        // Neither completion nor failure releases the durable owner hold.
        bool ClaimRepairFixtureReconciliation(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session)
        {
            if (!MatchesHeldRepairFixture(plan,session)) return false;
            auto* e=FindKey(plan.fence.key);
            e->state=State::RepairFixtureReconciling;
            return true;
        }

        bool MatchesRepairFixtureReconciliation(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==State::RepairFixtureReconciling && e->repairFixture && e->saveDelivery &&
                e->fence && SameFence(*e->fence,plan.fence) && MatchesSessionAttachment(plan.fence,session) &&
                ManagedRepairFixtureSql::Same(*e->repairFixture,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.attempt);
        }

        bool FinishRepairFixtureReconciliationHeld(ManagedRepairFixture const& plan,ManagedSessionAttachment const& session,
            bool exactLocalPostimage)
        {
            if (!MatchesRepairFixtureReconciliation(plan,session)) return false;
            auto* e=FindKey(plan.fence.key);
            e->state=exactLocalPostimage?State::RepairFixtureReconciledHeld:State::Blocked;
            // Do NOT call ResolveSave, CompleteDelivery, or update the
            // coordinator fence here. No service result/settlement/release.
            return exactLocalPostimage;
        }

        // Reserve the same ordered writer lane BEFORE invoking a serializer.
        // Full-save and money-only state/receipts are deliberately distinct.
        std::optional<DurableCharacterFence> BeginFullSave(DurableClaimKey const& key,uint64 saveId,bool sharedRepairFixture=false)
        {
            auto fence=BeginMoneySave(key,saveId,sharedRepairFixture);
            if (fence) FindKey(key)->state=State::FullSavePreparing;
            return fence;
        }

        // Final full-save preparation closes the existing lease BEFORE
        // serialization. Stable shared schema and complete producer
        // exclusion remain required; no native logout caller yet.
        std::optional<DurableCharacterFence> BeginFinalFullSave(DurableCharacterFence const& fence,uint64 saveId,
            ManagedSessionAttachment const& session,bool exclusiveWritersAndFinalCaptureVerified)
        {
            auto* e=FindKey(fence.key);
            if (!e || !saveId || !exclusiveWritersAndFinalCaptureVerified ||
                !MatchesSessionAttachment(fence,session) || !MatchesAttachedFence(fence) ||
                fence.revision==std::numeric_limits<uint64>::max()) return std::nullopt;
            auto permit=_dispatcher.TryReservePreparation({fence.key.guid},saveId);
            if (!permit) return std::nullopt;
            e->ticket=permit->ticket;
            e->savePermit=*permit;
            if (!_leases.BeginClose(Identity(fence)) ||
                !_leases.HoldSave(Identity(fence),fence.revision,saveId,true))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return std::nullopt; }
            e->sharedSaveFixture=false;
            e->finalFullSave=true;
            e->state=State::FullSavePreparing;
            return e->fence;
        }

        bool SubmitFullSave(ManagedFullSave save,
            std::function<bool(CharacterDatabaseTransaction const&)> append)
        {
            // The generic existing entry cannot manufacture a pet image.
            if (!append || save.currentPet || save.currentPetImage) return false;
            return SubmitFullSaveInternal(std::move(save),[&](CharacterDatabaseTransaction const& tx,
                std::optional<ManagedCurrentPetSaveImage>&){ return append(tx); });
        }

        // Transaction commit alone cannot release dirty state or authorize
        // retirement. Actual owner must establish full state recovery.
        bool ConfirmFullSave(DurableCharacterFence const& fence,uint64 saveId,
            uint32 currentMoney,bool allOwnerStateAndIndependentWritersRecovered)
        {
            auto* e=FindKey(fence.key);
            if (!e || e->sharedSaveFixture || e->finalFullSave || e->state!=State::FullSaveReady || !e->fullSave || !e->saveDelivery ||
                !e->fence || !SameFence(*e->fence,fence) || !SameFence(e->fullSave->fence,fence) ||
                e->fullSave->saveId!=saveId || e->fullSave->requested!=currentMoney ||
                e->fullSave->currentPet || !allOwnerStateAndIndependentWritersRecovered) return false;
            auto next=fence; ++next.revision;
            if (!_leases.ResolveSave({Identity(fence),fence.revision,saveId,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->fullSave.reset(); e->saveDelivery.reset();
            e->state=State::Attached;
            return true;
        }

        // Free reference-only operation shares the ordered character lane.
        // It cannot be submitted during a purchase or save, or masquerade
        // as a full/final character save. No Player pointer is retained.
        bool SubmitReferenceChange(ManagedReferenceChange plan)
        {
            if (!ManagedReferenceChangeSql::Valid(plan) || !MatchesAttachedFence(plan.fence)) return false;
            auto* original=FindKey(plan.fence.key);
            if (!original) return false;
            auto tx=ManagedReferenceChangeSql::Build(plan,RequiresNativeSharedChecks(*original));
            auto fence=BeginMoneySave(plan.fence.key,plan.operation);
            if (!fence) return false;
            auto* e=FindKey(plan.fence.key);
            auto permit=*e->savePermit;
            e->savePermit.reset();
            e->reference=std::move(plan);
            if (!SubmitOrdered(*e,permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::ReferenceSaving;
            return true;
        }

        // A caller must recover the exact submitted preference, not merely
        // a successful operation number or a guessed new preference.
        bool MatchesReferenceChangeDelivery(ManagedReferenceChange const& plan)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || e->state!=State::ReferenceReady || !e->reference || !e->saveDelivery ||
                !e->fence || !SameFence(*e->fence,plan.fence)) return false;
            auto const& retained=*e->reference;
            return SameFence(retained.fence,plan.fence) &&
                retained.operation==plan.operation &&
                retained.priorPreferenceRevision==plan.priorPreferenceRevision &&
                retained.priorMode==plan.priorMode && retained.priorReference==plan.priorReference &&
                retained.requestedMode==plan.requestedMode;
        }

        bool ConfirmReferenceChange(DurableCharacterFence const& fence,uint64 operation,
            bool ownerAndQuoteStateRecovered)
        {
            auto* e=FindKey(fence.key);
            if (!e || e->state!=State::ReferenceReady || !e->reference || !e->saveDelivery ||
                !e->fence || !SameFence(*e->fence,fence) || !SameFence(e->reference->fence,fence) ||
                e->reference->operation!=operation || !ownerAndQuoteStateRecovered) return false;
            auto next=fence; ++next.revision;
            if (!_leases.ResolveSave({Identity(fence),fence.revision,operation,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->reference.reset(); e->saveDelivery.reset();
            e->state=State::Attached;
            return true;
        }

        // Exact proven save delivery and current live balance, before release.
        bool MatchesMoneySaveDelivery(DurableCharacterFence const& fence,uint64 saveId,uint32 currentMoney)
        {
            auto* e=FindKey(fence.key);
            return e && e->state==State::SaveReady && e->save && e->saveDelivery && e->fence &&
                saveId && e->save->saveId==saveId && SameFence(*e->fence,fence) &&
                SameFence(e->save->fence,fence) && e->save->requested==currentMoney;
        }

        // Only after the owner proves dirty/live state still matches the
        // captured save. No-effect recovery or changed state remains held.
        bool ConfirmMoneySave(DurableClaimKey const& key,bool ownerStateRecovered)
        {
            auto* e=FindKey(key);
            if (!e || e->sharedSaveFixture || e->state!=State::SaveReady || !ownerStateRecovered ||
                !e->save || !e->saveDelivery) return false;
            auto const& s=*e->save;
            auto next=ManagedCharacterSaveSql::SettledFence(s);
            if (!_leases.ResolveSave({Identity(s.fence),s.fence.revision,s.saveId,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->save.reset(); e->saveDelivery.reset();
            e->state=State::Attached;
            return true;
        }

        // Exact final receipt delivery, after independently verified
        // native detach and complete final-state/writer recovery. This
        // never returns to Attached or admits another ordinary save.
        bool ConfirmFinalFullSaveDetached(DurableCharacterFence const& fence,uint64 saveId,
            ManagedSessionAttachment const& detached,bool finalStateAndDetachmentVerified)
        {
            auto* e=FindKey(fence.key);
            if (!e || !e->finalFullSave || e->state!=State::FullSaveReady ||
                !e->session || !e->session->IsNext(detached) || !e->fence || !SameFence(*e->fence,fence) ||
                !e->fullSave || !SameFence(e->fullSave->fence,fence) || e->fullSave->saveId!=saveId ||
                !ManagedFullSaveSql::CompletePayload(*e->fullSave,true) ||
                !e->saveDelivery || !finalStateAndDetachmentVerified ||
                !_leases.HasFinalSaveHold(Identity(fence),fence.revision,saveId)) return false;
            auto next=fence; ++next.revision;
            if (!_leases.ResolveSave({Identity(fence),fence.revision,saveId,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->session=detached;
            e->saveDelivery.reset();
            e->state=State::Closing;
            return true;
        }

        // No new mutation lane after final delivery. Recheck the exact
        // original receipt, both module slots and offline state inside
        // the release transaction, and retain on any ambiguous failure.
        bool BeginFinalFullSaveRetirement(DurableCharacterFence const& settled,uint64 saveId,uint64 operation,
            ManagedSessionAttachment const& detached,bool allLaterWritersDrainedAndDetached)
        {
            auto* e=FindKey(settled.key);
            if (!e || !e->finalFullSave || e->state!=State::Closing || !operation ||
                !e->session || !e->session->Same(detached) || !e->fence || !SameFence(*e->fence,settled) ||
                !e->fullSave || e->fullSave->saveId!=saveId || !allLaterWritersDrainedAndDetached ||
                !_leases.HasCommittedFinalSave(Identity(settled),settled.revision)) return false;
            auto tx=ManagedFullSaveSql::BuildFinalRetirement(*e->fullSave);
            auto permit=_dispatcher.TryReservePreparation({settled.key.guid},operation);
            if (!permit) return false;
            e->ticket=permit->ticket;
            if (!SubmitOrdered(*e,*permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::Retiring;
            return true;
        }

        // Legacy unbound fixture only. A native session must use the
        // exact final full-save receipt and detached closing lease.
        bool BeginRetirement(DurableClaimKey const& key,uint64 operation,bool finalSaveDrainedAndDetached)
        {
            auto* e=FindKey(key);
            if (!e || e->session || e->state!=State::Attached || !e->fence || !operation ||
                !finalSaveDrainedAndDetached) return false;
            auto tx=ManagedCharacterAdmissionSql::BuildRetirement(*e->fence,true);
            auto permit=_dispatcher.TryReservePreparation({key.guid},operation);
            if (!permit) return false;
            e->ticket=permit->ticket;
            if (!_leases.BeginClose(Identity(*e->fence)))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return false; }
            if (!SubmitOrdered(*e,*permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::Retiring;
            return true;
        }

        bool ForgetRetired(DurableClaimKey const& key)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Retired || RequiresNativeSharedChecks(*e)) return false;
            return _entries.erase(key.guid)==1;
        }

        bool Drained() const { return OnOwner() && !_pumping && _entries.empty() && _leases.Drained() && _dispatcher.Drained(); }

    private:
        friend class ::WorldSession;
        friend struct ManagedChallengeRewardMailFixtureAccess;

        // Native attached owner is NOT a shared admission fixture. It
        // nevertheless must check BOTH module holds and deleted-character
        // state, before claiming and again after the bound snapshot.
        // Only the original native session may enter this route.
        bool BeginNativeSharedAdmission(DurableClaimKey key,uint64 operation,Holder holder,
            bool exclusiveDrainVerified,ManagedSessionAttachment const& session,
            std::shared_ptr<CharacterLoadLease> originalLoad)
        {
            return BeginAdmissionInternal(std::move(key),operation,std::move(holder),exclusiveDrainVerified,
                session,false,true,std::move(originalLoad));
        }

        bool MatchesNativeLoadLease(DurableClaimKey const& key,std::shared_ptr<CharacterLoadLease> const& original)
        {
            auto* e=FindKey(key);
            return e && RequiresNativeSharedChecks(*e) && original &&
                e->nativeLoadLease==original && original->Token().guid==key.guid &&
                original->Token().epoch;
        }

        bool BeginAdmissionInternal(DurableClaimKey key,uint64 operation,Holder holder,bool exclusiveDrainVerified,
            std::optional<ManagedSessionAttachment> session,bool sharedAdmissionFixture,bool nativeShared,
            std::shared_ptr<CharacterLoadLease> originalLoad={})
        {
            if (nativeShared!=bool(originalLoad) ||
                (nativeShared && (!session || sharedAdmissionFixture || originalLoad->Token().guid!=key.guid ||
                    !originalLoad->Token().epoch)) ||
                !OnOwner() || _pumping || !exclusiveDrainVerified || !holder ||
                !ManagedCharacterAdmissionSql::Valid(key) || !operation ||
                _entries.size()>=_limit || _entries.count(key.guid) ||
                holder->GetBufferStatus()!=QueryHolderBufferStatus::NotChecked ||
                (session && (!session->Valid() || session->generation>=std::numeric_limits<uint64>::max()-1))) return false;
            // Native authenticated sessions cannot hold two characters for
            // one account. The ordinary manager already rejects duplicate
            // account login; preserve that boundary inside native admission.
            // Shared/unbound disposable fixtures are not native sessions.
            if (session && !sharedAdmissionFixture && BlocksLegacyAdmission(key.account,key.guid))
                return false;
            CharacterDatabaseTransaction tx;
            bool const sharedChecks=sharedAdmissionFixture || nativeShared;
            if (!sharedChecks) tx=ManagedCharacterAdmissionSql::BuildClaim(key);
            auto guid=key.guid;
            auto [it,inserted]=_entries.try_emplace(guid);
            if (!inserted) return false;
            auto& e=it->second;
            e.key=std::move(key);
            e.holder=std::move(holder);
            e.session=std::move(session);
            e.sharedAdmissionFixture=sharedAdmissionFixture;
            e.sharedAdmissionChecks=sharedChecks;
            e.nativeLoadLease=std::move(originalLoad);
            auto permit=_dispatcher.TryReserveAdmissionPreparation(guid,operation);
            if (!permit) { _entries.erase(it); return false; }
            // Reserve the local publication boundary before the first
            // durable claim. Failed idle observation has no SQL effect.
            if (nativeShared && !CharacterDatabase.BeginNativeCharacterOwnership(e.nativeLoadLease->Token()))
            {
                _dispatcher.AbandonPreparation(*permit);
                _entries.erase(it);
                return false;
            }
            e.ticket=permit->ticket;
            if (sharedChecks)
            {
                e.admissionPermit=*permit;
                try
                {
                    StartProof(e,ManagedCharacterAdmissionSql::ReadSharedSchemaProof(),State::SharedAdmissionPreflight);
                }
                catch (...)
                {
                    _dispatcher.AbandonPreparation(*permit);
                    e.admissionPermit.reset();
                    e.state=State::Blocked;
                }
                return true;
            }
            e.state=State::Claim;
            // Retain the entry on submission failure; caller must not
            // interpret false as permission to fall back to legacy login.
            if (!SubmitOrdered(e,*permit,std::move(tx))) e.state=State::Blocked;
            return true;
        }

        // Exact native final-save delivery before any destructive local
        // detach. The manager must separately establish producer coverage.
        bool MatchesNativeFinalSaveReady(DurableCharacterFence const& fence,uint64 saveId,
            ManagedSessionAttachment const& original,uint32 currentMoney)
        {
            auto* e=FindKey(fence.key);
            return e && e->finalFullSave && !e->sharedSaveFixture && e->state==State::FullSaveReady &&
                e->session && e->session->Same(original) && e->fence && SameFence(*e->fence,fence) &&
                e->fullSave && SameFence(e->fullSave->fence,fence) &&
                e->fullSave->saveId==saveId && e->fullSave->requested==currentMoney &&
                ManagedFullSaveSql::CompletePayload(*e->fullSave,true) && e->saveDelivery &&
                _leases.HasFinalSaveHold(Identity(fence),fence.revision,saveId);
        }

        // Retired is not sufficient by itself: bind the original final
        // receipt and the exact detached session generation before forget.
        bool ForgetNativeFinalRetirement(DurableCharacterFence const& settled,uint64 saveId,
            ManagedSessionAttachment const& detached)
        {
            auto* e=FindKey(settled.key);
            if (!e || e->state!=State::Retired || !e->finalFullSave ||
                !e->session || !e->session->Same(detached) || !e->fence ||
                !SameFence(*e->fence,settled) || !e->fullSave || e->fullSave->saveId!=saveId ||
                !ManagedFullSaveSql::CompletePayload(*e->fullSave,true))
                return false;
            if (!RequiresNativeSharedChecks(*e) || !e->nativeLoadLease ||
                !e->nativeLoadLease->RetireNativeOwnership())
                return false;
            return _entries.erase(settled.key.guid)==1;
        }

        // Native session only: one captured identity and the original
        // serializer's value image, retained with the existing save receipt.
        // No raw SQL predicate or callback is retained across world ticks.
        bool SubmitFullSaveWithCurrentPet(ManagedFullSave save,
            std::function<bool(CharacterDatabaseTransaction const&,ManagedCurrentPetSaveImage&)> append)
        {
            if (!save.currentPet || save.currentPetImage || !append) return false;
            return SubmitFullSaveInternal(std::move(save),[&](CharacterDatabaseTransaction const& tx,
                std::optional<ManagedCurrentPetSaveImage>& image)
            {
                ManagedCurrentPetSaveImage captured;
                if (!append(tx,captured)) return false;
                image=std::move(captured);
                return true;
            });
        }

        // Complete only the original, positively verified delivery.
        // Reconcile under the held lane; callbacks are synchronous, never
        // retained. No generic confirmation may release a pet payload.
        bool ConfirmFullSaveWithCurrentPet(DurableCharacterFence const& fence,uint64 saveId,
            ManagedSessionAttachment const& session,uint32 currentMoney,
            std::function<bool(uint64,ManagedCurrentPetSaveImage const&)> reconcile)
        {
            auto* e=FindKey(fence.key);
            if (!e || e->sharedSaveFixture || e->finalFullSave || e->state!=State::FullSaveReady ||
                !e->fullSave || !e->saveDelivery || !e->fence || !SameFence(*e->fence,fence) ||
                !e->session || !e->session->Same(session) || !SameFence(e->fullSave->fence,fence) ||
                e->fullSave->saveId!=saveId || e->fullSave->requested!=currentMoney ||
                !e->fullSave->currentPet || !e->fullSave->currentPetImage ||
                !ManagedFullSaveSql::CompletePayload(*e->fullSave,false) ||
                !_leases.HasOrdinarySaveHold(Identity(fence),fence.revision,saveId) || !reconcile)
                return false;
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            try
            {
                if (!reconcile(e->fullSave->currentPetNativeGuid,*e->fullSave->currentPetImage))
                { e->state=State::Blocked; return false; }
                auto next=fence; ++next.revision;
                if (!_leases.ResolveSave({Identity(fence),fence.revision,saveId,next.revision,
                    MutationOutcome::VerifiedCommit,true,true,true}) ||
                    !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
                { e->state=State::Blocked; return false; }
                e->fence=std::move(next);
                e->fullSave.reset(); e->saveDelivery.reset();
                e->state=State::Attached;
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Separate native final route. The synchronous callback must
        // stage the original pet at native removal, detach it, then
        // prepare the actual Player logout save. No fixture may enter it.
        bool SubmitFinalFullSaveWithCurrentPet(ManagedFullSave save,
            std::function<bool(CharacterDatabaseTransaction const&,ManagedCurrentPetSaveImage&)> append)
        {
            if (!save.currentPet || save.currentPetImage || save.currentPetRemovedForLogout || !append)
                return false;
            return SubmitFullSaveInternal(std::move(save),[&](CharacterDatabaseTransaction const& tx,
                std::optional<ManagedCurrentPetSaveImage>& image)
            {
                ManagedCurrentPetSaveImage captured;
                if (!append(tx,captured)) return false;
                image=std::move(captured);
                return true;
            },true);
        }

        bool SubmitFullSaveInternal(ManagedFullSave save,
            std::function<bool(CharacterDatabaseTransaction const&,std::optional<ManagedCurrentPetSaveImage>&)> append,
            bool finalPetCapture=false)
        {
            auto* e=FindKey(save.fence.key);
            if (!e || e->state!=State::FullSavePreparing || !e->fence || !e->savePermit ||
                save.saveId!=e->savePermit->operationId || !SameFence(*e->fence,save.fence) ||
                !(e->finalFullSave?
                    _leases.HasFinalSaveHold(Identity(save.fence),save.fence.revision,save.saveId):
                    _leases.HasOrdinarySaveHold(Identity(save.fence),save.fence.revision,save.saveId)) ||
                !ManagedFullSaveSql::Valid(save) || !append || save.currentPetImage || save.currentPetRemovedForLogout ||
                (finalPetCapture && (!e->finalFullSave || !save.currentPet)) ||
                (save.currentPet && (e->sharedSaveFixture || !e->session || e->finalFullSave!=finalPetCapture)))
                return false;
            // Never retain a Player callback or permit reentrant work.
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            try
            {
                auto tx=ManagedFullSaveSql::Begin(save,RequiresSharedSaveChecks(*e) || e->finalFullSave,e->finalFullSave,RequiresNativeSharedChecks(*e));
                auto initial=tx->GetSize();
                if (!append(tx,save.currentPetImage) || tx->GetSize()<=initial)
                { e->state=State::Blocked; return false; }
                save.currentPetRemovedForLogout=finalPetCapture;
                if (!ManagedFullSaveSql::CompletePayload(save,e->finalFullSave))
                { e->state=State::Blocked; return false; }
                ManagedFullSaveSql::Finish(tx,save,RequiresSharedSaveChecks(*e) || e->finalFullSave,e->finalFullSave);
                e->fullSave=std::move(save);
                auto permit=*e->savePermit;
                e->savePermit.reset();
                if (!SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::FullSaving;
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        // Retain the exact original admission when the native session
        // cannot consume or attach its snapshot. This is quarantine only:
        // no transaction retry, lease release, or legacy-login permission.
        bool BlockNativeAdmission(DurableClaimKey const& key,ManagedSessionAttachment const& original)
        {
            auto* e=FindKey(key);
            if (!e || e->sharedAdmissionFixture || !e->session || !e->session->Same(original))
                return false;
            switch (e->state)
            {
                case State::SharedAdmissionPreflight:
                    // A metadata read has no mutation authority. Abandon
                    // the original unsubmitted reservation, retain the
                    // entry for explicit recovery, never retry the claim.
                    if (e->admissionPermit)
                    {
                        _dispatcher.AbandonPreparation(*e->admissionPermit);
                        e->admissionPermit.reset();
                    }
                    e->state=State::Blocked;
                    return true;
                case State::Claim:
                case State::ClaimProof:
                case State::Snapshot:
                case State::SnapshotProof:
                case State::Ready:
                case State::Blocked:
                    e->state=State::Blocked;
                    return true;
                default:
                    return false;
            }
        }

        // Only exact native owner adapter or guarded fixture. No public raw
        // transaction submission. The native caller must verify stable
        // schema, original complete run, hook outcome and producer drain.
        // No active caller or commissioning attestation is introduced.
        // Fixed Hardcore lifecycle transition. No module SQL or Player
        // callback can enter this path. The caller must retain the original
        // native event and independently commission all relevant producers.
        bool SubmitChallengeHardcoreDeath(ManagedChallengeHardcoreDeath plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || !RequiresNativeSharedChecks(*e) || !ManagedChallengeHardcoreDeathSql::Valid(plan) ||
                plan.generation!=session.generation || !MatchesSessionAttachment(plan.fence,session) ||
                !MatchesAttachedFence(plan.fence)) return false;
            auto held=BeginMoneySave(plan.fence.key,plan.operation);
            if (!held) return false;
            if (!e->savePermit || !SameFence(*held,plan.fence) ||
                !MatchesMoneySavePreparation(plan.fence,plan.operation))
            {
                if (e->savePermit) _dispatcher.AbandonPreparation(*e->savePermit);
                e->savePermit.reset();
                e->state=State::Blocked;
                return false;
            }
            auto permit=*e->savePermit;
            e->savePermit.reset();
            e->challengeHardcoreDeath=std::move(plan);
            try
            {
                auto tx=ManagedChallengeHardcoreDeathSql::Build(*e->challengeHardcoreDeath);
                if (!SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::ChallengeHardcoreDeathSaving;
                return true;
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
        }

        bool MatchesChallengeHardcoreDeathHeld(ManagedChallengeHardcoreDeath const& plan,
            ManagedSessionAttachment const& session,State expected)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==expected && e->challengeHardcoreDeath && e->saveDelivery &&
                plan.generation==session.generation && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeHardcoreDeathSql::Same(*e->challengeHardcoreDeath,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.operation) &&
                e->saveDelivery->request.operationId==plan.operation &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==ReconciledOutcome::VerifiedCommit;
        }

        bool BeginChallengeHardcoreDeathRelease(ManagedChallengeHardcoreDeath const& plan,
            ManagedSessionAttachment const& session,uint64 stamp)
        {
            if (!stamp || stamp>=std::numeric_limits<uint64>::max()-1 ||
                !MatchesChallengeHardcoreDeathHeld(plan,session,State::ChallengeHardcoreDeathHeld)) return false;
            auto* e=FindKey(plan.fence.key);
            try
            {
                e->challengeDeathReleaseStamp=stamp;
                StartProof(*e,ManagedChallengeHardcoreDeathSql::ReadProof(plan),State::ChallengeHardcoreDeathReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        std::optional<uint64> ReadChallengeHardcoreDeathReleaseStamp(ManagedChallengeHardcoreDeath const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeHardcoreDeathHeld(plan,session,State::ChallengeHardcoreDeathReleaseReady))
                return std::nullopt;
            return FindKey(plan.fence.key)->challengeDeathReleaseStamp;
        }

        void BlockChallengeHardcoreDeath(ManagedChallengeHardcoreDeath const& plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (e && e->challengeHardcoreDeath && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeHardcoreDeathSql::Same(*e->challengeHardcoreDeath,plan))
                e->state=State::Blocked;
        }

        // Only the native owner continuation under the unchanged
        // publication gate, AFTER actual module cache/mirror recovery.
        bool CompleteChallengeHardcoreDeathRelease(ManagedChallengeHardcoreDeath const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeHardcoreDeathHeld(plan,session,State::ChallengeHardcoreDeathReleaseReady))
                return false;
            auto* e=FindKey(plan.fence.key);
            if (!e->proofResult || !e->proofResult->value_or(false) || !e->challengeDeathReleaseStamp)
            { e->state=State::Blocked; return false; }
            auto next=plan.fence; ++next.revision;
            if (!_dispatcher.CompleteDelivery(*e->saveDelivery,true) ||
                !_leases.ResolveSave({Identity(plan.fence),plan.fence.revision,plan.operation,next.revision,
                    MutationOutcome::VerifiedCommit,true,true,true}))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->challengeHardcoreDeath.reset(); e->challengeDeathReleaseStamp.reset();
            e->saveDelivery.reset(); e->proofResult.reset(); e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        // Generic non-item claims or completion only; exact original ledger.
        bool SubmitChallengeRewardBatch(ManagedChallengeRewardBatch plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || !RequiresNativeSharedChecks(*e) || !ManagedChallengeRewardBatchSql::Valid(plan) ||
                plan.generation!=session.generation || !MatchesSessionAttachment(plan.fence,session) ||
                !MatchesAttachedFence(plan.fence)) return false;
            auto held=BeginMoneySave(plan.fence.key,plan.operation);
            if (!held) return false;
            if (!e->savePermit || !SameFence(*held,plan.fence) ||
                !MatchesMoneySavePreparation(plan.fence,plan.operation))
            {
                if (e->savePermit) _dispatcher.AbandonPreparation(*e->savePermit);
                e->savePermit.reset();
                e->state=State::Blocked;
                return false;
            }
            auto permit=*e->savePermit;
            e->savePermit.reset();
            e->challengeRewardBatch=std::move(plan);
            try
            {
                auto tx=ManagedChallengeRewardBatchSql::Build(*e->challengeRewardBatch);
                if (!SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::ChallengeRewardBatchSaving;
                return true;
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
        }

        bool MatchesChallengeRewardBatchHeld(ManagedChallengeRewardBatch const& plan,
            ManagedSessionAttachment const& session,State expected)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==expected && e->challengeRewardBatch && e->saveDelivery &&
                plan.generation==session.generation && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeRewardBatchSql::Same(*e->challengeRewardBatch,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.operation) &&
                e->saveDelivery->request.operationId==plan.operation &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==ReconciledOutcome::VerifiedCommit;
        }

        bool BeginChallengeRewardBatchRelease(ManagedChallengeRewardBatch const& plan,
            ManagedSessionAttachment const& session,uint64 stamp)
        {
            if (!stamp || stamp>=std::numeric_limits<uint64>::max()-1 ||
                !MatchesChallengeRewardBatchHeld(plan,session,State::ChallengeRewardBatchHeld)) return false;
            auto* e=FindKey(plan.fence.key);
            try
            {
                e->challengeBatchReleaseStamp=stamp;
                StartProof(*e,ManagedChallengeRewardBatchSql::ReadProof(plan),State::ChallengeRewardBatchReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        std::optional<uint64> ReadChallengeRewardBatchReleaseStamp(ManagedChallengeRewardBatch const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeRewardBatchHeld(plan,session,State::ChallengeRewardBatchReleaseReady))
                return std::nullopt;
            return FindKey(plan.fence.key)->challengeBatchReleaseStamp;
        }

        void BlockChallengeRewardBatch(ManagedChallengeRewardBatch const& plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (e && e->challengeRewardBatch && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeRewardBatchSql::Same(*e->challengeRewardBatch,plan))
                e->state=State::Blocked;
        }

        // Only the native owner continuation under the unchanged
        // publication gate, AFTER actual generic reward/cache reconciliation.
        bool CompleteChallengeRewardBatchRelease(ManagedChallengeRewardBatch const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeRewardBatchHeld(plan,session,State::ChallengeRewardBatchReleaseReady))
                return false;
            auto* e=FindKey(plan.fence.key);
            if (!e->proofResult || !e->proofResult->value_or(false) || !e->challengeBatchReleaseStamp)
            { e->state=State::Blocked; return false; }
            auto next=plan.fence; ++next.revision;
            if (!_dispatcher.CompleteDelivery(*e->saveDelivery,true) ||
                !_leases.ResolveSave({Identity(plan.fence),plan.fence.revision,plan.operation,next.revision,
                    MutationOutcome::VerifiedCommit,true,true,true}))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->challengeRewardBatch.reset(); e->challengeBatchReleaseStamp.reset();
            e->saveDelivery.reset(); e->proofResult.reset(); e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        // Phase one: capture durable debt, never destroy equipment or
        // release the original lane. Intent alone is not a penalty result.
        bool SubmitChallengeSemiIntent(ManagedChallengeSemiPenalty plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (!e || !RequiresNativeSharedChecks(*e) || !ManagedChallengeSemiPenaltySql::Valid(plan) ||
                plan.generation!=session.generation || !MatchesSessionAttachment(plan.fence,session) ||
                !MatchesAttachedFence(plan.fence)) return false;
            auto held=BeginMoneySave(plan.fence.key,plan.operation);
            if (!held) return false;
            if (!e->savePermit || !SameFence(*held,plan.fence) ||
                !MatchesMoneySavePreparation(plan.fence,plan.operation))
            {
                if (e->savePermit) _dispatcher.AbandonPreparation(*e->savePermit);
                e->savePermit.reset();
                e->state=State::Blocked;
                return false;
            }
            auto permit=*e->savePermit;
            e->savePermit.reset();
            e->challengeSemiPenalty=std::move(plan);
            try
            {
                if (!_dispatcher.MarkChallengeSemiIntent(permit))
                { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
                auto tx=ManagedChallengeSemiPenaltySql::BuildIntent(*e->challengeSemiPenalty);
                if (!SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::ChallengeSemiIntentSaving;
                return true;
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
        }

        bool MatchesChallengeSemiIntentHeld(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==State::ChallengeSemiIntentHeld && e->challengeSemiPenalty &&
                e->saveDelivery && plan.generation==session.generation && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeSemiPenaltySql::Same(*e->challengeSemiPenalty,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.operation) &&
                e->saveDelivery->request.operationId==plan.operation &&
                e->saveDelivery->request.purchasePhase==PurchasePhase::ChallengeSemiIntent &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==ReconciledOutcome::VerifiedCommit;
        }

        // Only WorldSession's fixed native destruction continuation may
        // stage the effect, synchronously and once under the original
        // held lane. Refusal after local mutation retains it for recovery.
        bool SubmitChallengeSemiEffect(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session,
            std::function<bool(CharacterDatabaseTransaction const&)> const& nativeStage)
        {
            if (!nativeStage || !MatchesChallengeSemiIntentHeld(plan,session)) return false;
            auto* e=FindKey(plan.fence.key);
            auto permit=_dispatcher.ContinueChallengeSemiEffect(*e->saveDelivery);
            if (!permit) return false;
            e->saveDelivery.reset(); e->proofResult.reset();
            // Blocked rejects the exact attachment check used by the
            // native continuation. A distinct non-admissible preparation
            // state permits only this synchronous original owner stage.
            e->state=State::ChallengeSemiEffectPreparing;
            try
            {
                auto tx=ManagedChallengeSemiPenaltySql::BeginEffect(plan);
                auto count=tx->GetSize();
                if (!nativeStage(tx) || tx->GetSize()<=count ||
                    e->state!=State::ChallengeSemiEffectPreparing || !MatchesSessionAttachment(plan.fence,session))
                { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return false; }
                ManagedChallengeSemiPenaltySql::FinishEffect(tx,plan);
                if (!SubmitOrdered(*e,*permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::ChallengeSemiEffectSaving;
                return true;
            }
            catch (...) { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return false; }
        }

        bool MatchesChallengeSemiEffectHeld(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session,State expected)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==expected && e->challengeSemiPenalty && e->saveDelivery &&
                plan.generation==session.generation && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeSemiPenaltySql::Same(*e->challengeSemiPenalty,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.operation) &&
                e->saveDelivery->request.operationId==plan.operation &&
                e->saveDelivery->request.purchasePhase==PurchasePhase::ChallengeSemiEffect &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==ReconciledOutcome::VerifiedCommit;
        }

        bool BeginChallengeSemiEffectRelease(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session,uint64 stamp)
        {
            if (!stamp || stamp>=std::numeric_limits<uint64>::max()-1 ||
                !MatchesChallengeSemiEffectHeld(plan,session,State::ChallengeSemiEffectHeld)) return false;
            auto* e=FindKey(plan.fence.key);
            try
            {
                e->challengeSemiReleaseStamp=stamp;
                StartProof(*e,ManagedChallengeSemiPenaltySql::ReadEffectProof(plan),State::ChallengeSemiEffectReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        std::optional<uint64> ReadChallengeSemiEffectReleaseStamp(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeSemiEffectHeld(plan,session,State::ChallengeSemiEffectReleaseReady))
                return std::nullopt;
            return FindKey(plan.fence.key)->challengeSemiReleaseStamp;
        }

        void BlockChallengeSemiPenalty(ManagedChallengeSemiPenalty const& plan,ManagedSessionAttachment const& session)
        {
            auto* e=FindKey(plan.fence.key);
            if (e && e->challengeSemiPenalty && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeSemiPenaltySql::Same(*e->challengeSemiPenalty,plan))
                e->state=State::Blocked;
        }

        bool CompleteChallengeSemiEffectRelease(ManagedChallengeSemiPenalty const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeSemiEffectHeld(plan,session,State::ChallengeSemiEffectReleaseReady)) return false;
            auto* e=FindKey(plan.fence.key);
            if (!e->proofResult || !e->proofResult->value_or(false) || !e->challengeSemiReleaseStamp)
            { e->state=State::Blocked; return false; }
            auto next=plan.fence; ++next.revision;
            if (!_dispatcher.CompleteChallengeSemiEffect(*e->saveDelivery) ||
                !_leases.ResolveSave({Identity(plan.fence),plan.fence.revision,plan.operation,next.revision,
                    MutationOutcome::VerifiedCommit,true,true,true}))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->challengeSemiPenalty.reset(); e->challengeSemiReleaseStamp.reset();
            e->saveDelivery.reset(); e->proofResult.reset(); e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        bool SubmitChallengeRewardMail(ManagedChallengeRewardMail plan,
            ManagedSessionAttachment const& session,
            std::function<bool(CharacterDatabaseTransaction const&)> const& stageOriginalMail)
        {
            if (!ManagedChallengeRewardMailSql::Valid(plan) || plan.generation!=session.generation ||
                !stageOriginalMail || !MatchesSessionAttachment(plan.fence,session) || !MatchesAttachedFence(plan.fence))
                return false;
            auto fence=BeginMoneySave(plan.fence.key,plan.operation,true);
            if (!fence) return false;
            auto* e=FindKey(plan.fence.key);
            if (!e || !e->savePermit) return false; // retain lane for recovery
            auto permit=*e->savePermit;
            if (!SameFence(*fence,plan.fence) ||
                !MatchesMoneySavePreparation(plan.fence,plan.operation) ||
                !MatchesSessionAttachment(plan.fence,session))
            {
                _dispatcher.AbandonPreparation(permit);
                e->savePermit.reset();
                e->state=State::Blocked;
                return false;
            }
            e->savePermit.reset();
            e->challengeRewardMail=std::move(plan);
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            try
            {
                auto tx=ManagedChallengeRewardMailSql::Begin(*e->challengeRewardMail);
                auto initial=tx->GetSize();
                // Exactly one item, one mail and one link; the SQL
                // postimage checks all three and the original claim.
                if (!stageOriginalMail(tx) || tx->GetSize()!=initial+3)
                { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
                ManagedChallengeRewardMailSql::Finish(tx,*e->challengeRewardMail);
                if (!SubmitOrdered(*e,permit,std::move(tx)))
                { e->state=State::Blocked; return false; }
                e->state=State::ChallengeRewardMailSaving;
                return true;
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e->state=State::Blocked; return false; }
        }

        // Positive ack plus exact original proof only. Not delivery
        // authorization: retain the lease until actual mailbox recovery.
        bool MatchesChallengeRewardMailHeld(ManagedChallengeRewardMail const& plan,
            ManagedSessionAttachment const& session,State expected=State::ChallengeRewardMailHeld)
        {
            auto* e=FindKey(plan.fence.key);
            return e && e->state==expected && e->challengeRewardMail && e->saveDelivery &&
                plan.generation==session.generation && MatchesSessionAttachment(plan.fence,session) &&
                ManagedChallengeRewardMailSql::Same(*e->challengeRewardMail,plan) &&
                _leases.HasOrdinarySaveHold(Identity(plan.fence),plan.fence.revision,plan.operation) &&
                e->saveDelivery->request.operationId==plan.operation &&
                e->saveDelivery->request.observation==Observation::Acknowledged &&
                e->saveDelivery->outcome==ReconciledOutcome::VerifiedCommit;
        }

        bool BeginChallengeRewardMailRelease(ManagedChallengeRewardMail const& plan,
            ManagedSessionAttachment const& session,uint64 idleStamp)
        {
            if (!idleStamp || idleStamp>=std::numeric_limits<uint64>::max()-1 ||
                !MatchesChallengeRewardMailHeld(plan,session)) return false;
            auto* e=FindKey(plan.fence.key);
            try
            {
                e->challengeRewardReleaseStamp=idleStamp;
                StartProof(*e,ManagedChallengeRewardMailSql::ReadProof(plan),State::ChallengeRewardMailReleaseProof);
                return true;
            }
            catch (...) { e->state=State::Blocked; return false; }
        }

        std::optional<uint64> ReadChallengeRewardReleaseStamp(ManagedChallengeRewardMail const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeRewardMailHeld(plan,session,State::ChallengeRewardMailReleaseReady))
                return std::nullopt;
            return FindKey(plan.fence.key)->challengeRewardReleaseStamp;
        }

        void BlockChallengeRewardRelease(ManagedChallengeRewardMail const& plan,
            ManagedSessionAttachment const& session)
        {
            if (MatchesChallengeRewardMailHeld(plan,session,State::ChallengeRewardMailReleaseReady))
                FindKey(plan.fence.key)->state=State::Blocked;
        }

        // Only WorldSession, after exact local item/mail insertion with
        // the fresh proof's publication gate still held. No hook or SQL
        // may run between insertion and this local completion.
        bool CompleteChallengeRewardMailRelease(ManagedChallengeRewardMail const& plan,
            ManagedSessionAttachment const& session)
        {
            if (!MatchesChallengeRewardMailHeld(plan,session,State::ChallengeRewardMailReleaseReady))
                return false;
            auto* e=FindKey(plan.fence.key);
            if (!e->proofResult || !e->proofResult->value_or(false) || !e->challengeRewardReleaseStamp)
            { e->state=State::Blocked; return false; }
            auto next=plan.fence; ++next.revision;
            if (!_dispatcher.CompleteDelivery(*e->saveDelivery,true) ||
                !_leases.ResolveSave({Identity(plan.fence),plan.fence.revision,plan.operation,next.revision,
                    MutationOutcome::VerifiedCommit,true,true,true}))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->challengeRewardMail.reset();
            e->challengeRewardReleaseStamp.reset();
            e->saveDelivery.reset(); e->proofResult.reset(); e->ticket=0;
            e->state=State::Attached;
            return true;
        }

        struct Entry
        {
            DurableClaimKey key{};
            State state=State::Blocked;
            Ticket ticket=0;
            Holder holder;
            std::optional<ManagedSessionAttachment> session;
            std::optional<DurableCharacterFence> fence;
            SnapshotIdentity snapshot{};
            BoundLoginSnapshot binding;
            std::optional<SnapshotDelivery> snapshotDelivery;
            bool snapshotTaken=false;
            // Test-only claim/readback/snapshot boundary. No attachment or
            // service execution/release authorised by this mode.
            bool sharedAdmissionFixture=false;
            bool sharedAdmissionChecks=false; // fixture OR actual native shared claim
            // Retain the exact process-local load lease through durable
            // retirement, even after the original Player is destroyed.
            // No separate acquisition or successor token for a save.
            std::shared_ptr<CharacterLoadLease> nativeLoadLease;
            std::optional<PreparationPermit> admissionPermit;
            std::shared_ptr<std::optional<bool>> sharedClaimReadbackDone;
            std::optional<PreparationPermit> purchasePermit;
            std::optional<PurchaseSql> purchase;
            std::optional<MutationOutcome> purchaseOutcome;
            std::optional<uint64> nativePurchaseReleaseStamp;
            PurchasePhaseProof purchaseProof=PurchasePhaseProof::ReservationVerified;
            std::shared_ptr<std::optional<bool>> purchaseProofResult;
            std::optional<PreparationPermit> savePermit;
            bool sharedSaveFixture=false; // held proof only; no release
            bool finalFullSave=false; // exact final receipt retained through retirement
            std::optional<ManagedMoneySave> save;
            std::optional<ManagedFullSave> fullSave;
            std::optional<ManagedReferenceChange> reference;
            std::optional<ManagedChallengeSemiPenalty> challengeSemiPenalty;
            std::optional<uint64> challengeSemiReleaseStamp;
            std::optional<ManagedChallengeRewardBatch> challengeRewardBatch;
            std::optional<uint64> challengeBatchReleaseStamp;
            std::optional<ManagedChallengeHardcoreDeath> challengeHardcoreDeath;
            std::optional<uint64> challengeDeathReleaseStamp;
            std::optional<ManagedChallengeRewardMail> challengeRewardMail;
            std::optional<uint64> challengeRewardReleaseStamp;
            std::optional<ManagedRepairFixture> repairFixture;
            std::optional<RepairProducerUpdateFixture> producerUpdate;
            bool durableRepairIntent=false;
            uint64 generatedRepairOperation=0;
            uint64 repairResolvedAt=0;
            std::shared_ptr<RepairPublicationInterruption> repairInterruption;
            std::optional<FrozenRepairQuoteFixture> frozenRepairQuote;
            std::shared_ptr<std::optional<uint64>> generatedRepairAttempt;
            // Separate historical observation; never consumed by effect
            // admission or substituted for the verified generated ID.
            std::shared_ptr<uint64> historicalRepairAttempt;
            std::optional<uint64> noDebitReconciliationStamp;
            std::optional<Delivery> saveDelivery;
            std::optional<QueryCallback> proof;
            std::shared_ptr<std::optional<bool>> proofResult;
            std::shared_ptr<std::optional<DurableCharacterFence>> claimResult;
        };

        // Admission establishes this immutable scope; a save caller
        // cannot opt out of either module's open-operation checks.
        // Fixture status continues to control delivery independently.
        static bool RequiresNativeSharedChecks(Entry const& e)
        {
            return e.sharedAdmissionChecks && !e.sharedAdmissionFixture;
        }
        static bool RequiresSharedSaveChecks(Entry const& e)
        {
            return e.sharedSaveFixture || RequiresNativeSharedChecks(e);
        }

        bool SubmitOrdered(Entry const& e,PreparationPermit const& permit,CharacterDatabaseTransaction tx,
            std::optional<uint64> idle=std::nullopt)
        {
            if (!RequiresNativeSharedChecks(e))
                return _dispatcher.SubmitPrepared(permit,std::move(tx),idle);
            if (!e.nativeLoadLease || e.nativeLoadLease->Token().guid!=e.key.guid ||
                !e.nativeLoadLease->Token().epoch || e.ticket!=permit.ticket)
            {
                _dispatcher.AbandonPreparation(permit);
                return false;
            }
            return _dispatcher.SubmitPreparedInternal(permit,std::move(tx),idle,e.nativeLoadLease->Token());
        }

        bool SubmitOrderedFrozenRepair(Entry const& e,PreparationPermit const& permit,CharacterDatabaseTransaction tx,
            RepairPublicationInterruption& interruption,uint64 generation,std::optional<uint64> idle)
        {
            if (!RequiresNativeSharedChecks(e))
                return _dispatcher.SubmitPreparedFrozenRepair(permit,std::move(tx),interruption,generation,idle);
            if (!e.nativeLoadLease || e.nativeLoadLease->Token().guid!=e.key.guid ||
                !e.nativeLoadLease->Token().epoch || e.ticket!=permit.ticket)
            {
                _dispatcher.AbandonPreparation(permit);
                return false;
            }
            return _dispatcher.SubmitPreparedFrozenRepair(permit,std::move(tx),interruption,generation,idle,
                e.nativeLoadLease->Token());
        }

        static SessionIdentity Identity(DurableCharacterFence const& f) { return {f.key.guid,f.key.account,f.epoch}; }
        static bool SameKey(DurableClaimKey const& a,DurableClaimKey const& b)
        { return a.guid==b.guid && a.account==b.account && a.token==b.token; }
        static bool SameFence(DurableCharacterFence const& a,DurableCharacterFence const& b)
        { return SameKey(a.key,b.key) && a.epoch==b.epoch && a.revision==b.revision; }
        bool OnOwner() const { return std::this_thread::get_id()==_owner; }
        Entry const* Find(uint32 guid) const
        {
            if (!OnOwner() || _pumping) return nullptr;
            auto it=_entries.find(guid);
            return it==_entries.end()?nullptr:&it->second;
        }
        Entry* FindKey(DurableClaimKey const& key)
        {
            auto const* e=Find(key.guid);
            return e && SameKey(e->key,key)?const_cast<Entry*>(e):nullptr;
        }

        bool MatchesRepairTerminalReleaseFixture(FrozenRepairQuoteFixture const& quote,uint64 operation,uint64 attempt,
            ManagedSessionAttachment const& session,State expected)
        {
            auto const& p=quote.preimage;
            auto* e=FindKey(p.fence.key);
            if (!e || e->state!=expected || !e->saveDelivery || !e->frozenRepairQuote ||
                !e->fence || !SameFence(*e->fence,p.fence) || !operation ||
                e->generatedRepairOperation!=operation || !attempt || !e->generatedRepairAttempt ||
                e->generatedRepairAttempt->value_or(0)!=attempt ||
                !FrozenRepairQuoteFixtureSql::Same(*e->frozenRepairQuote,quote) ||
                !MatchesSessionAttachment(p.fence,session) || quote.attachmentGeneration!=session.generation ||
                !_leases.HasOrdinarySaveHold(Identity(p.fence),p.fence.revision,operation) ||
                !e->repairResolvedAt || e->repairResolvedAt<p.prepared) return false;
            auto const& d=*e->saveDelivery;
            return d.request.ticket==e->ticket && d.request.operationId==operation &&
                d.request.purchasePhase==PurchasePhase::RepairTerminal && !d.request.snapshot &&
                d.request.observation==Observation::Acknowledged && d.outcome==ReconciledOutcome::VerifiedCommit;
        }

        bool MatchesRepairProducerReleaseFixture(RepairProducerUpdateFixture const& plan,
            ManagedSessionAttachment const& session,State expected)
        {
            auto const& f=plan.before.owner;
            auto* e=FindKey(f.key);
            if (!e || e->state!=expected || !e->producerUpdate || !e->saveDelivery ||
                !e->fence || !SameFence(*e->fence,f) || !MatchesSessionAttachment(f,session) ||
                !RepairProducerUpdateFixtureSql::Same(*e->producerUpdate,plan) ||
                !_leases.HasOrdinarySaveHold(Identity(f),f.revision,plan.operation)) return false;
            auto const& d=*e->saveDelivery;
            return d.request.ticket==e->ticket && d.request.operationId==plan.operation &&
                d.request.purchasePhase==PurchasePhase::Single && !d.request.snapshot &&
                d.request.observation==Observation::Acknowledged && d.outcome==ReconciledOutcome::VerifiedCommit;
        }

        void StartProof(Entry& e,QueryCallback query,State state)
        {
            e.proofResult=std::make_shared<std::optional<bool>>();
            query.WithCallback([result=e.proofResult](QueryResult row)
            { *result=ManagedCharacterSaveSql::DecodeProof(std::move(row)); });
            e.proof.emplace(std::move(query));
            e.state=state;
        }
        bool PollProof(Entry& e)
        {
            if (!e.proof || !e.proof->InvokeIfReady()) return false;
            e.proof.reset();
            if (!e.proofResult || !e.proofResult->value_or(false))
            { e.state=State::Blocked; return false; }
            return true;
        }

        bool SubmitPurchasePhase(Entry& e,std::function<CharacterDatabaseTransaction()> const& build)
        {
            if (!e.purchasePermit || !build) return false;
            auto permit=*e.purchasePermit;
            try
            {
                auto tx=build();
                e.purchasePermit.reset();
                if (SubmitOrdered(e,permit,std::move(tx)))
                { e.state=State::PurchaseWaiting; return true; }
            }
            catch (...) { _dispatcher.AbandonPreparation(permit); e.purchasePermit.reset(); }
            e.state=State::Blocked;
            return false;
        }

        bool StartPurchaseProof(Entry& e,RecoveryRequest const& request,PurchasePhaseProof kind,std::string predicate)
        {
            e.purchaseProof=kind;
            e.purchaseProofResult=std::make_shared<std::optional<bool>>();
            auto result=e.purchaseProofResult;
            if (!_dispatcher.StartPurchaseReadback(request,kind,[predicate=std::move(predicate),result]
            {
                auto cb=std::make_shared<QueryCallback>(CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",predicate)));
                cb->WithCallback([result](QueryResult row){*result=ManagedCharacterSaveSql::DecodeProof(std::move(row));});
                return [cb,result]() -> std::optional<bool> { cb->InvokeIfReady(); return *result; };
            })) { e.state=State::Blocked; return false; }
            e.state=State::PurchaseProof;
            return true;
        }

        void AdvancePurchase(Entry& e,RecoveryRequest const& req)
        {
            auto const& p=*e.purchase;
            using K=PurchasePhaseProof;
            using O=MutationOutcome;
            if (e.state==State::PurchaseWaiting)
            {
                if (RequiresNativeSharedChecks(e))
                {
                    if (req.operationId!=p.operation)
                    { e.state=State::Blocked; return; }
                    // Explicitly abandoned effect may enter the positive
                    // no-effect/rejection path. Never infer no debit from
                    // a missing/negative acknowledgement after submission.
                    if (req.purchasePhase==PurchasePhase::Effect && req.observation==Observation::NeverSubmitted)
                    { StartPurchaseProof(e,req,K::EffectNoEffectCandidate,p.noEffectCandidate); return; }
                    if (req.observation!=Observation::Acknowledged)
                    { e.state=State::Blocked; return; }
                }
                switch (req.purchasePhase)
                {
                    case PurchasePhase::Reservation: StartPurchaseProof(e,req,K::ReservationVerified,p.reserved); return;
                    case PurchasePhase::Effect: StartPurchaseProof(e,req,K::EffectObservedCommit,p.committed); return;
                    case PurchasePhase::RejectionFence: StartPurchaseProof(e,req,K::RejectionFenced,p.rejected); return;
                    case PurchasePhase::Settlement:
                        if (e.purchaseOutcome==O::VerifiedCommit) StartPurchaseProof(e,req,K::SettlementCommit,p.settledCommit);
                        else if (e.purchaseOutcome==O::VerifiedNoEffect) StartPurchaseProof(e,req,K::SettlementNoEffect,p.settledNoEffect);
                        else e.state=State::Blocked;
                        return;
                    default: e.state=State::Blocked; return;
                }
            }
            auto kind=e.purchaseProof;
            if (!_dispatcher.HasVerifiedPurchaseReadback(req,kind))
            {
                if (!e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                if (e.purchaseProofResult->value()) { e.state=State::Blocked; return; }
                // Only a separate positive readback may establish a
                // no-effect candidate or the winning committed effect.
                if (kind==K::EffectObservedCommit)
                { StartPurchaseProof(e,req,K::EffectNoEffectCandidate,p.noEffectCandidate); return; }
                if (kind==K::RejectionFenced)
                { StartPurchaseProof(e,req,K::EffectWonRejectionRace,p.committed); return; }
                e.state=State::Blocked; return;
            }
            if (kind==K::SettlementCommit || kind==K::SettlementNoEffect)
            {
                auto outcome=kind==K::SettlementCommit?O::VerifiedCommit:O::VerifiedNoEffect;
                auto verified=kind==K::SettlementCommit?ReconciledOutcome::VerifiedCommit:ReconciledOutcome::VerifiedNoEffect;
                if (e.purchaseOutcome!=outcome || !_dispatcher.AcceptVerifiedOutcome(req,verified))
                { e.state=State::Blocked; return; }
                auto delivery=_dispatcher.TakeDelivery(req.ticket);
                if (RequiresNativeSharedChecks(e))
                {
                    if (!delivery) { e.state=State::Blocked; return; }
                    e.saveDelivery=std::move(delivery);
                    e.state=State::PurchaseNativeSettledHeld;
                    return;
                }
                auto next=p.fence; next.revision+=outcome==O::VerifiedCommit?3:2;
                if (!delivery || !_leases.ResolvePurchase({Identity(p.fence),p.fence.revision,p.operation,next.revision,
                    outcome,true,true,true}) || !_dispatcher.CompleteDelivery(*delivery,true))
                { e.state=State::Blocked; return; }
                e.fence=std::move(next);
                e.state=State::PurchaseSettled;
                return;
            }
            e.purchasePermit=_dispatcher.AdvancePurchasePhase(req,kind);
            if (!e.purchasePermit) { e.state=State::Blocked; return; }
            switch (kind)
            {
                case K::ReservationVerified: e.state=State::PurchaseReserved; return;
                case K::EffectNoEffectCandidate: SubmitPurchasePhase(e,p.reject); return;
                case K::EffectObservedCommit:
                case K::EffectWonRejectionRace: e.purchaseOutcome=O::VerifiedCommit; break;
                case K::RejectionFenced: e.purchaseOutcome=O::VerifiedNoEffect; break;
                default: e.state=State::Blocked; return;
            }
            e.state=State::PurchaseReconcile;
        }

        void Advance(Entry& e)
        {
            auto request=_dispatcher.Recovery(e.ticket);
            using A=ManagedCharacterAdmissionSql;
            using S=ManagedCharacterSaveSql;
            switch (e.state)
            {
                case State::SharedAdmissionPreflight:
                {
                    if (!e.admissionPermit) { e.state=State::Blocked; return; }
                    if (!PollProof(e))
                    {
                        if (e.state==State::Blocked)
                        {
                            _dispatcher.AbandonPreparation(*e.admissionPermit);
                            e.admissionPermit.reset();
                        }
                        return;
                    }
                    auto permit=*e.admissionPermit;
                    e.admissionPermit.reset();
                    try
                    {
                        auto tx=A::BuildClaim(e.key,true);
                        if (SubmitOrdered(e,permit,std::move(tx)))
                        { e.state=State::Claim; return; }
                    }
                    catch (...) { _dispatcher.AbandonPreparation(permit); }
                    e.state=State::Blocked;
                    return;
                }
                case State::Claim:
                {
                    if (!request) return;
                    if (e.sharedAdmissionChecks && request->observation!=Observation::Acknowledged)
                    { e.state=State::Blocked; return; }
                    e.claimResult=std::make_shared<std::optional<DurableCharacterFence>>();
                    auto result=e.claimResult;
                    auto done=std::make_shared<std::optional<bool>>();
                    if (e.sharedAdmissionChecks) e.sharedClaimReadbackDone=done;
                    if (!_dispatcher.StartPurchaseReadback(*request,PurchasePhaseProof::AdmissionClaimVerified,[key=e.key,result,shared=e.sharedAdmissionChecks,done]
                    {
                        auto cb=std::make_shared<QueryCallback>(A::ReadClaim(key,shared));
                        cb->WithCallback([key,result,done](QueryResult row)
                        { *result=A::DecodeClaim(key,std::move(row)); *done=bool(*result); });
                        return [cb,done]() -> std::optional<bool> { cb->InvokeIfReady(); return *done; };
                    })) { e.state=State::Blocked; return; }
                    e.state=State::ClaimProof;
                    return;
                }
                case State::ClaimProof:
                {
                    // Dispatcher retains the lane even when readback is
                    // negative. Do not leave the coordinator waiting for
                    // a verification which is known to have failed.
                    if (e.sharedAdmissionChecks && e.sharedClaimReadbackDone &&
                        e.sharedClaimReadbackDone->has_value() && !e.sharedClaimReadbackDone->value())
                    { e.state=State::Blocked; return; }
                    if (!request || !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::AdmissionClaimVerified)) return;
                    if (!e.claimResult || !*e.claimResult) { e.state=State::Blocked; return; }
                    e.fence=**e.claimResult;
                    e.snapshot={Identity(*e.fence),e.fence->revision,e.ticket};
                    if (!_leases.BeginLoad(e.snapshot.owner) ||
                        !_dispatcher.AdvanceAdmissionSnapshot(*request,[&](Ticket ticket)->std::future<void>
                        {
                            if (ticket!=e.snapshot.queryTicket || !e.binding.Authorize(_leases,{e.snapshot,true,true,true},e.holder)) return {};
                            auto cb=CharacterDatabase.DelayQueryHolderSnapshotOnce(e.holder);
                            return std::move(cb.m_future);
                        })) { e.state=State::Blocked; return; }
                    e.state=State::Snapshot;
                    return;
                }
                case State::Snapshot:
                    if (!request) return;
                    if (request->observation!=Observation::SnapshotFutureReady || !e.holder->HasCompletedReadOnlySnapshot())
                    { e.state=State::Blocked; return; }
                    StartProof(e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}) AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={}){},1,0)",
                        A::Current(*e.fence),e.key.guid,e.sharedAdmissionChecks?
                        " AND "+A::ClearSharedChallengeHold(e.key.guid)+" AND "+StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL)",e.key.guid,e.key.account):
                        std::string{})),State::SnapshotProof);
                    return;
                case State::SnapshotProof:
                    if (!request || !PollProof(e)) return;
                    if (!e.binding.Complete(_leases,*e.holder,true) ||
                        !_dispatcher.AcceptVerifiedSnapshot(*request,SnapshotDisposition::ReadyForOwner,true,true))
                    { e.state=State::Blocked; return; }
                    e.snapshotDelivery=_dispatcher.TakeSnapshotDelivery(e.ticket);
                    e.state=e.snapshotDelivery?State::Ready:State::Blocked;
                    return;
                case State::PurchaseWaiting:
                case State::PurchaseProof:
                    if (request && e.purchase) AdvancePurchase(e,*request);
                    return;
                case State::PurchaseNativeReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::PurchaseNativeReleaseReady;
                    return;
                case State::Saving:
                    if (!request || !e.save) return;
                    if (RequiresSharedSaveChecks(e) &&
                        (request->observation!=Observation::Acknowledged || request->operationId!=e.save->saveId))
                    { e.state=State::Blocked; return; }
                    StartProof(e,S::ReadProof(*e.save,MutationOutcome::VerifiedCommit,RequiresSharedSaveChecks(e)),State::SaveProof);
                    return;
                case State::SaveProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::SaveReady:State::Blocked;
                    return;
                case State::FrozenRepairReserving:
                case State::GeneratedRepairReserving:
                {
                    if (!request || !e.repairFixture) return;
                    if (request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.generatedRepairOperation)
                    { e.state=State::Blocked; return; }
                    e.generatedRepairAttempt=std::make_shared<std::optional<uint64>>();
                    auto result=e.generatedRepairAttempt;
                    bool const frozen=e.state==State::FrozenRepairReserving;
                    if (frozen!=bool(e.frozenRepairQuote)) { e.state=State::Blocked; return; }
                    auto plan=*e.repairFixture;
                    auto quote=e.frozenRepairQuote;
                    if (frozen) e.historicalRepairAttempt=std::make_shared<uint64>(0);
                    auto historical=e.historicalRepairAttempt;
                    if (!_dispatcher.StartPurchaseReadback(*request,PurchasePhaseProof::RepairReservationVerified,[plan,quote,result,historical]
                    {
                        auto cb=std::make_shared<QueryCallback>(quote?FrozenRepairQuoteFixtureSql::ReadReservationObservationAsync(*quote):
                            GeneratedRepairReservationFixtureSql::ReadBoundAttemptAsync(plan));
                        cb->WithCallback([result,historical,frozen=bool(quote)](QueryResult row)
                        {
                            if (!frozen)
                            {
                                *result=GeneratedRepairReservationFixtureSql::DecodeBoundAttempt(std::move(row)).value_or(0);
                                return;
                            }
                            auto observed=FrozenRepairQuoteFixtureSql::DecodeReservationObservation(std::move(row));
                            if (historical && observed) *historical=observed->historicalAttempt;
                            // Only the original complete live proof can
                            // advance dispatcher reservation authority.
                            *result=observed && observed->liveQuoteVerified?observed->historicalAttempt:0;
                        });
                        return [cb,result]() -> std::optional<bool>
                        {
                            cb->InvokeIfReady();
                            if (!result->has_value()) return std::nullopt;
                            return result->value()!=0;
                        };
                    })) { e.state=State::Blocked; return; }
                    e.state=frozen?State::FrozenRepairProof:State::GeneratedRepairProof;
                    return;
                }
                case State::FrozenRepairProof:
                case State::GeneratedRepairProof:
                    if (!request || !e.generatedRepairAttempt || !e.generatedRepairAttempt->has_value()) return;
                    if (!e.generatedRepairAttempt->value() ||
                        !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairReservationVerified))
                    { e.state=State::Blocked; return; }
                    e.state=e.state==State::FrozenRepairProof?State::FrozenRepairReservedHeld:State::GeneratedRepairReservedHeld;
                    return;
                case State::RepairIntentReserving:
                    if (!request || !e.repairFixture) return;
                    if (request->observation!=Observation::Acknowledged)
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairReservationVerified,
                        SharedServiceAdmissionFixtureSql::ReservedRepair(*e.repairFixture)+" AND "+
                        ManagedRepairFixtureSql::Intent(*e.repairFixture)+StringFormat(
                        " AND NOT EXISTS (SELECT 1 FROM repair_fixture_receipt WHERE attempt_id={})",e.repairFixture->attempt)))
                        e.state=State::RepairIntentReservationProof;
                    return;
                case State::RepairIntentReservationProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() ||
                        !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairReservationVerified))
                    { e.state=State::Blocked; return; }
                    e.state=State::RepairIntentReserved;
                    return;
                case State::RepairFixtureSaving:
                    if (!request || !e.repairFixture) return;
                    // Unlike generic recovery, this first proof requires
                    // the ORIGINAL positive async acknowledgement.
                    if (request->observation!=Observation::Acknowledged)
                    { e.state=State::Blocked; return; }
                    if (e.durableRepairIntent)
                    {
                        if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairEffectVerified,
                            ManagedRepairFixtureSql::Proof(*e.repairFixture)+" AND "+ManagedRepairFixtureSql::Intent(*e.repairFixture)))
                            e.state=State::RepairIntentEffectProof;
                    }
                    else StartProof(e,ManagedRepairFixtureSql::ReadProof(*e.repairFixture),State::RepairFixtureProof);
                    return;
                case State::RepairNoDebitFenceSaving:
                    if (!request) return;
                    if (!e.frozenRepairQuote || !e.historicalRepairAttempt || !*e.historicalRepairAttempt ||
                        request->purchasePhase!=PurchasePhase::RepairNoDebitFence ||
                        request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.generatedRepairOperation)
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairNoDebitFenceVerified,
                        RepairNoDebitFenceFixtureSql::Proof(*e.frozenRepairQuote,*e.historicalRepairAttempt,e.generatedRepairOperation)))
                        e.state=State::RepairNoDebitFenceProof;
                    return;
                case State::RepairNoDebitFenceProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() ||
                        !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairNoDebitFenceVerified))
                    { e.state=State::Blocked; return; }
                    // Deliberately keep dispatcher Uncertain and original
                    // local lease held. No generic delivery or release.
                    e.state=State::RepairNoDebitFenceHeld;
                    return;
                case State::RepairNoDebitReconciliationProof:
                    if (!PollProof(e)) return;
                    e.state=State::RepairNoDebitReconciliationReady;
                    return;
                case State::RepairNoDebitTerminalSaving:
                    if (!request) return;
                    if (!e.frozenRepairQuote || !e.historicalRepairAttempt || !*e.historicalRepairAttempt ||
                        !e.repairResolvedAt || request->purchasePhase!=PurchasePhase::RepairNoDebitTerminal ||
                        request->observation!=Observation::Acknowledged || request->operationId!=e.generatedRepairOperation)
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairNoDebitTerminalVerified,
                        RepairNoDebitTerminalFixtureSql::Proof(*e.frozenRepairQuote,*e.historicalRepairAttempt,
                            e.generatedRepairOperation,e.repairResolvedAt)))
                        e.state=State::RepairNoDebitTerminalProof;
                    return;
                case State::RepairNoDebitTerminalProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() ||
                        !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::RepairNoDebitTerminalVerified))
                    { e.state=State::Blocked; return; }
                    e.state=State::RepairNoDebitTerminalHeld;
                    return;
                case State::RepairNoDebitFenceHeld:
                case State::RepairNoDebitReconciliationReady:
                case State::RepairNoDebitReconciledHeld:
                case State::RepairNoDebitTerminalHeld:
                case State::RepairNoDebitReleaseReady:
                    return;
                case State::RepairNoDebitReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::RepairNoDebitReleaseReady;
                    return;
                case State::FrozenRepairEffectSaving:
                    if (!request || !e.frozenRepairQuote || !e.generatedRepairAttempt) return;
                    if (request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.generatedRepairOperation || !e.generatedRepairAttempt->value_or(0))
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairEffectVerified,
                        FrozenRepairQuoteFixtureSql::EffectProof(*e.frozenRepairQuote,e.generatedRepairAttempt->value())))
                        e.state=State::FrozenRepairEffectProof;
                    return;
                case State::FrozenRepairEffectProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() || !_dispatcher.AcceptVerifiedRepairHeld(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::FrozenRepairEffectHeld:State::Blocked;
                    return;
                case State::RepairEvidenceSaving:
                    if (!request || !e.frozenRepairQuote || !e.generatedRepairAttempt) return;
                    if (request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.generatedRepairOperation || !e.generatedRepairAttempt->value_or(0))
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairReconciliationEvidenceVerified,
                        RepairReconciliationEvidenceFixtureSql::Proof(*e.frozenRepairQuote,e.generatedRepairAttempt->value())))
                        e.state=State::RepairEvidenceProof;
                    return;
                case State::RepairEvidenceProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() || !_dispatcher.AcceptVerifiedRepairEvidenceHeld(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::RepairEvidenceHeld:State::Blocked;
                    return;
                case State::RepairTerminalSaving:
                    if (!request || !e.frozenRepairQuote || !e.generatedRepairAttempt) return;
                    if (request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.generatedRepairOperation || !e.generatedRepairAttempt->value_or(0) ||
                        !e.repairResolvedAt)
                    { e.state=State::Blocked; return; }
                    if (StartPurchaseProof(e,*request,PurchasePhaseProof::RepairTerminalVerified,
                        RepairTerminalSettlementFixtureSql::Proof(*e.frozenRepairQuote,e.generatedRepairAttempt->value(),e.repairResolvedAt)))
                        e.state=State::RepairTerminalProof;
                    return;
                case State::RepairTerminalProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() || !_dispatcher.AcceptVerifiedRepairTerminalHeld(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::RepairTerminalHeld:State::Blocked;
                    return;
                case State::FrozenRepairUnpublishedProof:
                    if (!PollProof(e)) return;
                    e.state=State::FrozenRepairUnpublishedReady;
                    return;
                case State::RepairTerminalReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::RepairTerminalReleaseReady;
                    return;
                case State::RepairIntentEffectProof:
                    if (!request || !e.purchaseProofResult || !e.purchaseProofResult->has_value()) return;
                    if (!e.purchaseProofResult->value() || !_dispatcher.AcceptVerifiedRepairHeld(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::RepairFixtureHeld:State::Blocked;
                    return;
                case State::RepairFixtureProof:
                    if (!request || !PollProof(e)) return;
                    if (request->observation!=Observation::Acknowledged ||
                        !_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::RepairFixtureHeld:State::Blocked;
                    return;
                case State::FullSaving:
                    if (!request || !e.fullSave) return;
                    if ((RequiresSharedSaveChecks(e) || e.finalFullSave || e.fullSave->currentPet) &&
                        (request->observation!=Observation::Acknowledged || request->operationId!=e.fullSave->saveId))
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedFullSaveSql::ReadProof(*e.fullSave,RequiresSharedSaveChecks(e),e.finalFullSave),State::FullSaveProof);
                    return;
                case State::FullSaveProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::FullSaveReady:State::Blocked;
                    return;
                case State::RepairProducerSaving:
                    if (!request || !e.producerUpdate) return;
                    if (request->observation!=Observation::Acknowledged ||
                        request->operationId!=e.producerUpdate->operation)
                    { e.state=State::Blocked; return; }
                    StartProof(e,RepairProducerUpdateFixtureSql::ReadProof(*e.producerUpdate),State::RepairProducerProof);
                    return;
                case State::RepairProducerProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::RepairProducerHeld:State::Blocked;
                    return;
                case State::RepairProducerReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::RepairProducerReleaseReady;
                    return;
                case State::ChallengeHardcoreDeathSaving:
                    if (!request || !e.challengeHardcoreDeath) return;
                    if (request->observation!=Observation::Acknowledged || request->operationId!=e.challengeHardcoreDeath->operation)
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedChallengeHardcoreDeathSql::ReadProof(*e.challengeHardcoreDeath),State::ChallengeHardcoreDeathProof);
                    return;
                case State::ChallengeHardcoreDeathProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ChallengeHardcoreDeathHeld:State::Blocked;
                    return;
                case State::ChallengeHardcoreDeathReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::ChallengeHardcoreDeathReleaseReady;
                    return;
                case State::ChallengeSemiIntentSaving:
                    if (!request || !e.challengeSemiPenalty) return;
                    if (request->observation!=Observation::Acknowledged || request->operationId!=e.challengeSemiPenalty->operation ||
                        request->purchasePhase!=PurchasePhase::ChallengeSemiIntent)
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedChallengeSemiPenaltySql::ReadIntentProof(*e.challengeSemiPenalty),State::ChallengeSemiIntentProof);
                    return;
                case State::ChallengeSemiIntentProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedChallengeSemiIntent(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ChallengeSemiIntentHeld:State::Blocked;
                    return;
                case State::ChallengeSemiEffectSaving:
                    if (!request || !e.challengeSemiPenalty) return;
                    if (request->observation!=Observation::Acknowledged || request->operationId!=e.challengeSemiPenalty->operation ||
                        request->purchasePhase!=PurchasePhase::ChallengeSemiEffect)
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedChallengeSemiPenaltySql::ReadEffectProof(*e.challengeSemiPenalty),State::ChallengeSemiEffectProof);
                    return;
                case State::ChallengeSemiEffectProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedChallengeSemiEffect(*request))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ChallengeSemiEffectHeld:State::Blocked;
                    return;
                case State::ChallengeSemiEffectReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::ChallengeSemiEffectReleaseReady;
                    return;
                case State::ChallengeRewardBatchSaving:
                    if (!request || !e.challengeRewardBatch) return;
                    if (request->observation!=Observation::Acknowledged || request->operationId!=e.challengeRewardBatch->operation)
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedChallengeRewardBatchSql::ReadProof(*e.challengeRewardBatch),State::ChallengeRewardBatchProof);
                    return;
                case State::ChallengeRewardBatchProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ChallengeRewardBatchHeld:State::Blocked;
                    return;
                case State::ChallengeRewardBatchReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::ChallengeRewardBatchReleaseReady;
                    return;
                case State::ChallengeRewardMailSaving:
                    if (!request || !e.challengeRewardMail) return;
                    if (request->observation!=Observation::Acknowledged || request->operationId!=e.challengeRewardMail->operation)
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedChallengeRewardMailSql::ReadProof(*e.challengeRewardMail),State::ChallengeRewardMailProof);
                    return;
                case State::ChallengeRewardMailProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ChallengeRewardMailHeld:State::Blocked;
                    return;
                case State::ChallengeRewardMailReleaseProof:
                    if (!PollProof(e)) return;
                    e.state=State::ChallengeRewardMailReleaseReady;
                    return;
                case State::ReferenceSaving:
                    if (!request || !e.reference) return;
                    if (RequiresNativeSharedChecks(e) &&
                        (request->observation!=Observation::Acknowledged || request->operationId!=e.reference->operation))
                    { e.state=State::Blocked; return; }
                    StartProof(e,ManagedReferenceChangeSql::ReadProof(*e.reference,RequiresNativeSharedChecks(e)),State::ReferenceProof);
                    return;
                case State::ReferenceProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::ReferenceReady:State::Blocked;
                    return;
                case State::Retiring:
                    if (!request) return;
                    if (e.finalFullSave && (!e.fullSave || request->observation!=Observation::Acknowledged ||
                        !_leases.HasCommittedFinalSave(Identity(*e.fence),e.fence->revision)))
                    { e.state=State::Blocked; return; }
                    StartProof(e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",
                        e.finalFullSave?ManagedFullSaveSql::FinalRetirementProof(*e.fullSave):A::Retired(*e.fence))),State::RetirementProof);
                    return;
                case State::RetirementProof:
                {
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    auto delivery=_dispatcher.TakeDelivery(e.ticket);
                    if (!delivery || !_leases.Retire({Identity(*e.fence),e.fence->revision,true,true,true,true}) ||
                        !_dispatcher.CompleteDelivery(*delivery,true))
                    { e.state=State::Blocked; return; }
                    e.state=State::Retired;
                    return;
                }
                default: return;
            }
        }

        TransactionDispatcher<decltype(CharacterDatabase)> _dispatcher;
        SessionLeases _leases;
        std::size_t const _limit;
        std::thread::id const _owner;
        std::map<uint32,Entry> _entries;
        bool _pumping=false;
    };
}
