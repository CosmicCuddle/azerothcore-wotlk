/*
 * CosmicCuddle — explicit, owner-thread transaction dispatcher candidate.
 * Uses a DatabaseWorkerPool's existing async transaction API. Not installed
 * globally; no legacy writer is routed here yet. No durability API version
 * is advertised. Only use with reviewed durable reservation and writer fence.
 */
#pragma once

#include "CharacterWriteOrdering.h"
#include "CharacterWriteFence.h"
#include "RepairPublicationInterruption.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    enum class Observation : std::uint8_t
    {
        Waiting, NeverSubmitted, Acknowledged, MissingAcknowledgement, SnapshotFutureReady
    };

    enum class PurchasePhase : std::uint8_t { Single, Reservation, ReservationCancellation, Effect, RejectionFence, Settlement, AdmissionClaim, RepairReservation, RepairEffect, RepairReconciliationEvidence, RepairTerminal, RepairNoDebitFence, RepairNoDebitTerminal, ChallengeSemiIntent, ChallengeSemiEffect };
    // No-effect candidate is NOT a terminal no-effect proof. Settlement
    // must durably fence the original revision and prove exact preimage.
    enum class PurchasePhaseProof : std::uint8_t { AdmissionClaimVerified, ReservationVerified, ReservationAbsentCandidate, ReservationCancelled, ReservationWonCancellationRace, EffectObservedCommit, EffectNoEffectCandidate, RejectionFenced, EffectWonRejectionRace, SettlementCommit, SettlementNoEffect, RepairReservationVerified, RepairEffectVerified, RepairReconciliationEvidenceVerified, RepairTerminalVerified, RepairNoDebitFenceVerified, RepairNoDebitTerminalVerified };

    struct RecoveryRequest
    {
        Ticket ticket;
        std::uint64_t dispatcherEpoch;
        std::uint64_t operationId;
        std::uint64_t generation;
        Observation observation;
        bool snapshot;
        PurchasePhase purchasePhase = PurchasePhase::Single;
    };

    // Non-reused process-local permit. This is NOT a durable lease,
    // and does not authorize touching a Player on another thread.
    struct PreparationPermit
    {
        Ticket ticket;
        std::uint64_t dispatcherEpoch;
        std::uint64_t operationId;
        std::uint64_t generation = 1;
        PurchasePhase purchasePhase = PurchasePhase::Single;
    };

    struct Delivery
    {
        RecoveryRequest request;
        ReconciledOutcome outcome;
    };

    enum class SnapshotDisposition : std::uint8_t { ReadyForOwner, Discarded };
    struct SnapshotDelivery
    {
        RecoveryRequest request;
        SnapshotDisposition disposition;
    };

    // Pool supplies BeginTransaction() and AsyncCommitTransactionOnce().
    // Builder is called once, on the owning thread, only at dispatch time.
    // It must build SQL only, with no Player mutations or unowned pointers.
    // Acknowledgement is deliberately NOT treated as proof of purchase.
    template<class Pool>
    class TransactionDispatcher
    {
    public:
        using Transaction = decltype(std::declval<Pool&>().BeginTransaction());
        using Builder = std::function<bool(Transaction&)>;
        using SnapshotSubmitter = std::function<std::future<void>(Ticket)>;
        // Nullopt = pending; false = absent/invalid/failed proof. Submitter
        // must start a fresh reviewed read-only query, after phase observation.
        using ReadbackPoller = std::function<std::optional<bool>()>;
        using ReadbackSubmitter = std::function<ReadbackPoller()>;

        explicit TransactionDispatcher(Pool& pool, std::uint64_t dispatcherEpoch,
            std::size_t limit = 256,
            std::size_t keyLimit = 32, std::size_t statementLimit = 512)
            : _pool(pool), _order(limit,keyLimit), _statementLimit(statementLimit),
              _owner(std::this_thread::get_id()), _dispatcherEpoch(dispatcherEpoch) {}

        TransactionDispatcher(TransactionDispatcher const&) = delete;
        TransactionDispatcher& operator=(TransactionDispatcher const&) = delete;

        // The lifecycle owner must CloseAdmission(), settle all durable
        // operations, and confirm Drained() before closing/destroying pool.
        // Never discard pending tasks as a successful shutdown.
        std::optional<Ticket> Admit(Keys keys, std::uint64_t operationId, Builder builder)
        {
            if (!OnOwner() || _pumping || !_dispatcherEpoch || !operationId || !builder)
                return std::nullopt;
            for (auto const& [id, entry] : _pending)
                if (entry.operationId == operationId)
                    return std::nullopt;
            auto ticket = _order.Admit(std::move(keys));
            if (!ticket)
                return std::nullopt;
            try
            {
                Entry entry;
                entry.operationId = operationId;
                entry.builder = std::move(builder);
                _pending.emplace(*ticket,std::move(entry));
            }
            catch (...)
            {
                _order.CancelQueued(*ticket);
                throw;
            }
            return ticket;
        }

        // Before preparing a live-state save, reserve all affected keys.
        // If blocked, return without invoking producer code. The producer
        // must defer at its actual owner context, NOT drop the save or
        // mutate/clear dirty state and retry later from an old SQL image.
        // Caller must also verify exact durable ownership and all keys.
        std::optional<PreparationPermit> TryReservePreparation(Keys keys, std::uint64_t operationId)
        {
            if (!OnOwner() || _pumping || !_dispatcherEpoch || !operationId)
                return std::nullopt;
            for (auto const& [id, entry] : _pending)
                if (entry.operationId == operationId)
                    return std::nullopt;
            auto ticket = _order.Admit(std::move(keys));
            if (!ticket)
                return std::nullopt;
            try
            {
                Entry entry;
                entry.operationId = operationId;
                entry.preparing = true;
                _pending.emplace(*ticket,std::move(entry));
            }
            catch (...)
            {
                _order.CancelQueued(*ticket);
                throw;
            }
            if (!_order.TryStart(*ticket))
            {
                _order.CancelQueued(*ticket);
                _pending.erase(*ticket);
                return std::nullopt;
            }
            return PreparationPermit{*ticket,_dispatcherEpoch,operationId};
        }

        // A compound purchase holds the same keys across all three SQL
        // submissions. Never use the ordinary delivery API for an intermediate phase.
        std::optional<PreparationPermit> TryReservePurchasePreparation(Keys keys, std::uint64_t operationId)
        {
            auto permit = TryReservePreparation(std::move(keys),operationId);
            if (!permit) return std::nullopt;
            _pending.at(permit->ticket).purchasePhase = PurchasePhase::Reservation;
            permit->purchasePhase = PurchasePhase::Reservation;
            return permit;
        }

        // One original lane for typed repair intent and effect. A repair
        // phase cannot use generic purchase cancellation or settlement.
        std::optional<PreparationPermit> TryReserveRepairPreparation(Key key,std::uint64_t operationId)
        {
            auto permit=TryReservePreparation({key},operationId);
            if (!permit) return std::nullopt;
            _pending.at(permit->ticket).purchasePhase=PurchasePhase::RepairReservation;
            permit->purchasePhase=PurchasePhase::RepairReservation;
            return permit;
        }

        std::optional<PreparationPermit> AdvanceRepairEffect(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return std::nullopt;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return std::nullopt;
            auto& entry=it->second;
            if (entry.snapshot || entry.purchasePhase!=PurchasePhase::RepairReservation ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairReservationVerified ||
                !entry.generation || entry.generation==std::numeric_limits<std::uint64_t>::max() ||
                !_order.ContinueUncertain(request.ticket)) return std::nullopt;
            entry.readbackVerified.reset();
            entry.purchasePhase=PurchasePhase::RepairEffect;
            ++entry.generation;
            entry.observation=Observation::Waiting;
            entry.preparing=true;
            return PreparationPermit{request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        // Positive original effect acknowledgement AND exact independent
        // proof. This permits a held local delivery, NOT writer release.
        bool AcceptVerifiedRepairHeld(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& entry=it->second;
            if (entry.snapshot || !entry.generation || entry.purchasePhase!=PurchasePhase::RepairEffect ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairEffectVerified ||
                !_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedCommit)) return false;
            entry.verified=ReconciledOutcome::VerifiedCommit;
            entry.deliveryTaken=false;
            return true;
        }

        // Evidence is a separate positively acknowledged phase. Keep the
        // delivery held; ordinary completion cannot release this phase.
        bool AcceptVerifiedRepairEvidenceHeld(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& entry=it->second;
            if (entry.snapshot || !entry.generation ||
                entry.purchasePhase!=PurchasePhase::RepairReconciliationEvidence ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairReconciliationEvidenceVerified ||
                !_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedCommit)) return false;
            entry.verified=ReconciledOutcome::VerifiedCommit;
            entry.deliveryTaken=false;
            return true;
        }

        // Dormant continuation: original held effect delivery only.
        // Caller must establish exact successful local reconciliation.
        std::optional<PreparationPermit> ContinueRepairEvidence(Delivery const& delivery)
        {
            if (!OnOwner() || _pumping) return std::nullopt;
            auto it=_pending.find(delivery.request.ticket);
            if (it==_pending.end() || !Matches(delivery.request,it->second)) return std::nullopt;
            auto& entry=it->second;
            if (entry.snapshot || entry.purchasePhase!=PurchasePhase::RepairEffect ||
                !entry.deliveryTaken || entry.verified!=ReconciledOutcome::VerifiedCommit ||
                delivery.outcome!=ReconciledOutcome::VerifiedCommit ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairEffectVerified ||
                !entry.generation || entry.generation==std::numeric_limits<std::uint64_t>::max() ||
                !_order.ContinueHeldDelivery(delivery.request.ticket)) return std::nullopt;
            entry.verified.reset();
            entry.readbackVerified.reset();
            entry.deliveryTaken=false;
            entry.purchasePhase=PurchasePhase::RepairReconciliationEvidence;
            ++entry.generation;
            entry.observation=Observation::Waiting;
            entry.preparing=true;
            return PreparationPermit{delivery.request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        bool AcceptVerifiedRepairTerminalHeld(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& entry=it->second;
            if (entry.snapshot || !entry.generation ||
                entry.purchasePhase!=PurchasePhase::RepairTerminal ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairTerminalVerified ||
                !_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedCommit)) return false;
            entry.verified=ReconciledOutcome::VerifiedCommit;
            entry.deliveryTaken=false;
            return true;
        }

        // Dormant continuation: original held reconciliation evidence delivery only.
        // Caller must establish exact durable reconciliation evidence.
        std::optional<PreparationPermit> ContinueRepairTerminal(Delivery const& delivery)
        {
            if (!OnOwner() || _pumping) return std::nullopt;
            auto it=_pending.find(delivery.request.ticket);
            if (it==_pending.end() || !Matches(delivery.request,it->second)) return std::nullopt;
            auto& entry=it->second;
            if (entry.snapshot || entry.purchasePhase!=PurchasePhase::RepairReconciliationEvidence ||
                !entry.deliveryTaken || entry.verified!=ReconciledOutcome::VerifiedCommit ||
                delivery.outcome!=ReconciledOutcome::VerifiedCommit ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairReconciliationEvidenceVerified ||
                !entry.generation || entry.generation==std::numeric_limits<std::uint64_t>::max() ||
                !_order.ContinueHeldDelivery(delivery.request.ticket)) return std::nullopt;
            entry.verified.reset();
            entry.readbackVerified.reset();
            entry.deliveryTaken=false;
            entry.purchasePhase=PurchasePhase::RepairTerminal;
            ++entry.generation;
            entry.observation=Observation::Waiting;
            entry.preparing=true;
            return PreparationPermit{delivery.request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        // Admission claims cannot use ordinary write delivery to release the
        // lane. They must continue into the exact login snapshot (or a
        // separately implemented durable cancellation/recovery path).
        std::optional<PreparationPermit> TryReserveAdmissionPreparation(Key key,std::uint64_t operationId)
        {
            auto permit=TryReservePreparation({key},operationId);
            if (!permit) return std::nullopt;
            _pending.at(permit->ticket).purchasePhase=PurchasePhase::AdmissionClaim;
            permit->purchasePhase=PurchasePhase::AdmissionClaim;
            return permit;
        }

        // Submit a fresh phase-bound proof read. Poller must be nonblocking,
        // own its result state, and capture no raw Player/session pointers.
        // SQL semantics remain the reviewed adapter's responsibility.
        bool StartPurchaseReadback(RecoveryRequest const& request, PurchasePhaseProof kind,
            ReadbackSubmitter submit)
        {
            if (!OnOwner() || _pumping || !submit || _order.State(request.ticket)!=Phase::Uncertain)
                return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second) || !it->second.generation ||
                it->second.readbackPoll || it->second.readbackVerified || !AllowsReadback(it->second,kind)) return false;
            _pumping=true;
            struct Reset { bool& flag; ~Reset() { flag=false; } } reset{_pumping};
            try
            {
                auto poll=submit();
                if (!poll) return false;
                it->second.readbackKind=kind;
                it->second.readbackPoll=std::move(poll);
                return true;
            }
            catch (...) { return false; }
        }

        bool HasVerifiedPurchaseReadback(RecoveryRequest const& request, PurchasePhaseProof kind) const
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            return it!=_pending.end() && Matches(request,it->second) &&
                it->second.readbackVerified==kind;
        }

        // Trusted adapter boundary. Each proof must be obtained from exact
        // durable readback; acknowledgement alone is not proof. For a
        // no-effect candidate, the next transaction MUST fence/resolve the
        // original reservation before any final outcome can be accepted.
        // No same-phase retry, no release, no implicit cancellation.
        std::optional<PreparationPermit> AdvancePurchasePhase(RecoveryRequest const& request,
            PurchasePhaseProof proof)
        {
            if (!OnOwner() || _pumping) return std::nullopt;
            auto it = _pending.find(request.ticket);
            if (it == _pending.end() || !Matches(request,it->second) || it->second.snapshot ||
                !it->second.generation || it->second.generation == std::numeric_limits<std::uint64_t>::max())
                return std::nullopt;
            auto& entry = it->second;
            bool const reserved = entry.purchasePhase == PurchasePhase::Reservation &&
                proof == PurchasePhaseProof::ReservationVerified && entry.observation != Observation::NeverSubmitted;
            bool const cancel = entry.purchasePhase == PurchasePhase::Reservation &&
                proof == PurchasePhaseProof::ReservationAbsentCandidate;
            // Cancellation may lose the CAS to the original reservation.
            // Preserve cancellation intent: positively verify the winning
            // reservation, then fence it without ever authorizing payment.
            bool const reservationWon = entry.purchasePhase == PurchasePhase::ReservationCancellation &&
                proof == PurchasePhaseProof::ReservationWonCancellationRace;
            bool const effect = entry.purchasePhase == PurchasePhase::Effect &&
                ((proof == PurchasePhaseProof::EffectObservedCommit && entry.observation != Observation::NeverSubmitted) ||
                 proof == PurchasePhaseProof::EffectNoEffectCandidate);
            // A genuinely attempted effect may win the original-revision
            // CAS before the rejection fence. Recover its exact committed
            // postimage, never replay payment. A cancellation-only route
            // must not authorize a payment that it never submitted.
            bool const effectWon = entry.purchasePhase == PurchasePhase::RejectionFence &&
                entry.effectAttempted && proof == PurchasePhaseProof::EffectWonRejectionRace;
            bool const rejected = entry.purchasePhase == PurchasePhase::RejectionFence &&
                proof == PurchasePhaseProof::RejectionFenced && entry.observation != Observation::NeverSubmitted;
            if ((!reserved && !cancel && !reservationWon && !effect && !rejected && !effectWon) || entry.readbackVerified!=proof ||
                !_order.ContinueUncertain(request.ticket)) return std::nullopt;
            entry.readbackVerified.reset();
            entry.purchasePhase = reserved ? PurchasePhase::Effect : cancel ? PurchasePhase::ReservationCancellation :
                (reservationWon || (effect && proof==PurchasePhaseProof::EffectNoEffectCandidate) ? PurchasePhase::RejectionFence : PurchasePhase::Settlement);
            if (reservationWon)
                entry.purchaseOutcome = ReconciledOutcome::VerifiedNoEffect;
            if (effect)
            {
                entry.effectAttempted = entry.observation != Observation::NeverSubmitted;
                entry.purchaseOutcome = proof == PurchasePhaseProof::EffectObservedCommit ?
                    ReconciledOutcome::VerifiedCommit : ReconciledOutcome::VerifiedNoEffect;
            }
            if (effectWon)
                entry.purchaseOutcome = ReconciledOutcome::VerifiedCommit;
            ++entry.generation;
            entry.observation = Observation::Waiting;
            entry.preparing = true;
            return PreparationPermit{request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        // Preserve the original key ticket between durable claim and
        // snapshot submission. Caller must bind the exact holder and
        // SessionLeases identity before invoking the submitter. No raw
        // Player/session pointers or blocking waits inside it.
        bool AdvanceAdmissionSnapshot(RecoveryRequest const& request,SnapshotSubmitter submitter)
        {
            if (!OnOwner() || _pumping || !submitter || _order.State(request.ticket)!=Phase::Uncertain)
                return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& entry=it->second;
            if (entry.snapshot || entry.purchasePhase!=PurchasePhase::AdmissionClaim ||
                entry.observation==Observation::NeverSubmitted ||
                entry.readbackVerified!=PurchasePhaseProof::AdmissionClaimVerified ||
                !entry.generation || entry.generation==std::numeric_limits<std::uint64_t>::max() ||
                !_order.ContinueUncertain(request.ticket)) return false;
            entry.readbackVerified.reset();
            ++entry.generation;
            entry.snapshot=true;
            entry.observation=Observation::Waiting;
            _pumping=true;
            struct Reset { bool& flag; ~Reset() { flag=false; } } reset{_pumping};
            try
            {
                entry.snapshotFuture=submitter(request.ticket);
                if (entry.snapshotFuture.valid()) return true;
            }
            catch (...) { /* uncertain submission; retain lane */ }
            HoldForRecovery(request.ticket,entry,Observation::MissingAcknowledgement);
            return false;
        }

        // Takes the prepared SQL exactly once. It must not be shared with
        // another producer or be submitted through the ordinary pool API.
        // False is not proof of no effect: the key remains held for
        // recovery, including owner dirty-state reconciliation.
        bool SubmitPrepared(PreparationPermit const& permit, Transaction tx,
            std::optional<std::uint64_t> expectedIdlePublication=std::nullopt)
        {
            return SubmitPreparedInternal(permit,std::move(tx),expectedIdlePublication,std::nullopt);
        }

    private:
        bool SubmitPreparedInternal(PreparationPermit const& permit,Transaction tx,
            std::optional<std::uint64_t> expectedIdlePublication,std::optional<Fence::Token> originalOwner)
        {
            Entry* entry = MatchPreparation(permit);
            if (!entry)
                return false;
            entry->preparing = false;
            bool attempted = false;
            try
            {
                if (!tx || tx.use_count() != 1 || !tx->GetSize() ||
                    tx->GetSize() > _statementLimit)
                {
                    HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                    return false;
                }
                if (originalOwner && (!originalOwner->epoch ||
                    !_order.MatchesRunningSingleKey(permit.ticket,originalOwner->guid)))
                {
                    HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                    return false;
                }
                attempted = true;
                if (originalOwner)
                {
                    if constexpr (requires { _pool.AsyncCommitNativeCharacterOnce(std::move(tx),*originalOwner,expectedIdlePublication); })
                    {
                        auto result=_pool.AsyncCommitNativeCharacterOnce(std::move(tx),*originalOwner,expectedIdlePublication);
                        entry->future=std::move(result.m_future);
                    }
                    else
                    {
                        HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                        return false;
                    }
                }
                else if (expectedIdlePublication)
                {
                    if constexpr (requires { _pool.AsyncCommitTransactionOnce(std::move(tx),expectedIdlePublication); })
                    {
                        auto result=_pool.AsyncCommitTransactionOnce(std::move(tx),expectedIdlePublication);
                        entry->future=std::move(result.m_future);
                    }
                    else
                    {
                        HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                        return false;
                    }
                }
                else
                {
                    auto result=_pool.AsyncCommitTransactionOnce(std::move(tx));
                    entry->future=std::move(result.m_future);
                }
                if (entry->future.valid())
                    return true;
            }
            catch (...) { /* preserve key until verified outcome */ }
            HoldForRecovery(permit.ticket,*entry,attempted ?
                Observation::MissingAcknowledgement : Observation::NeverSubmitted);
            return false;
        }

    public:
        // Preparation failed, deferred or threw before SQL submission.
        // Even a known no-submission requires explicit owner reconciliation.
        bool AbandonPreparation(PreparationPermit const& permit)
        {
            Entry* entry = MatchPreparation(permit);
            if (!entry)
                return false;
            entry->preparing = false;
            HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
            return true;
        }

        // Same queue as writes: a login snapshot waits for every earlier
        // overlapping operation, including its owner reconciliation. The
        // submitter must bind the exact ticket/lease/holder at dispatch,
        // submit only a read-only snapshot and return that holder's future.
        // No raw session pointers; no blocking DB wait in live submitters.
        std::optional<Ticket> AdmitSnapshot(Key key, std::uint64_t operationId,
            SnapshotSubmitter submitter)
        {
            if (!OnOwner() || _pumping || !_dispatcherEpoch || !operationId || !submitter)
                return std::nullopt;
            for (auto const& [id, entry] : _pending)
                if (entry.operationId == operationId)
                    return std::nullopt;
            auto ticket = _order.Admit({key});
            if (!ticket)
                return std::nullopt;
            try
            {
                Entry entry;
                entry.operationId = operationId;
                entry.snapshot = true;
                entry.submitSnapshot = std::move(submitter);
                _pending.emplace(*ticket,std::move(entry));
            }
            catch (...)
            {
                _order.CancelQueued(*ticket);
                throw;
            }
            return ticket;
        }

        // Call periodically on the lifecycle owner, never on a SQL worker.
        // Nonblocking future polling, bounded new dispatch per call.
        bool Pump(std::size_t dispatchBudget = 16)
        {
            if (!OnOwner() || _pumping)
                return false;
            _pumping = true;
            struct Reset { bool& flag; ~Reset() { flag = false; } } reset{_pumping};

            for (auto& [ticket, entry] : _pending)
            {
                if (entry.readbackPoll)
                {
                    try
                    {
                        auto result=entry.readbackPoll();
                        if (result)
                        {
                            if (*result) entry.readbackVerified=entry.readbackKind;
                            entry.readbackPoll={};
                        }
                    }
                    catch (...) { entry.readbackPoll={}; }
                }
                if (entry.snapshot)
                {
                    if (!entry.snapshotFuture.valid() ||
                        entry.snapshotFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                        continue;
                    Observation observed = Observation::MissingAcknowledgement;
                    try
                    {
                        entry.snapshotFuture.get();
                        // Future readiness alone does not attest holder
                        // success, current fence or Player attachment.
                        observed = Observation::SnapshotFutureReady;
                    }
                    catch (...) { /* require explicit drain proof */ }
                    HoldForRecovery(ticket,entry,observed);
                    continue;
                }
                if (!entry.future.valid())
                    continue;
                if (entry.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    continue;
                Observation observed = Observation::MissingAcknowledgement;
                try
                {
                    if (entry.future.get())
                        observed = Observation::Acknowledged;
                }
                catch (...) { /* broken future or worker error remains unknown */ }
                HoldForRecovery(ticket,entry,observed);
            }

            while (dispatchBudget--)
            {
                auto ticket = _order.TakeReady();
                if (!ticket)
                    break;
                auto& entry = _pending.at(*ticket);
                if (entry.snapshot)
                {
                    try
                    {
                        entry.snapshotFuture = entry.submitSnapshot(*ticket);
                        entry.submitSnapshot = {};
                        if (!entry.snapshotFuture.valid())
                            HoldForRecovery(*ticket,entry,Observation::MissingAcknowledgement);
                    }
                    catch (...)
                    {
                        entry.submitSnapshot = {};
                        HoldForRecovery(*ticket,entry,Observation::MissingAcknowledgement);
                    }
                    continue;
                }
                bool submissionAttempted = false;
                try
                {
                    auto tx = _pool.BeginTransaction();
                    bool const built = tx && entry.builder(tx);
                    entry.builder = {};
                    if (!built || !tx || tx->GetSize() == 0 ||
                        tx->GetSize() > _statementLimit)
                    {
                        HoldForRecovery(*ticket,entry,Observation::NeverSubmitted);
                        continue;
                    }

                    // Core owns the submitted SQL task. Only the move-only
                    // future is retained here; no raw SQLOperation pointer.
                    submissionAttempted = true;
                    auto result = _pool.AsyncCommitTransactionOnce(std::move(tx));
                    entry.future = std::move(result.m_future);
                    if (!entry.future.valid())
                        HoldForRecovery(*ticket,entry,Observation::MissingAcknowledgement);
                }
                catch (...)
                {
                    entry.builder = {};
                    HoldForRecovery(*ticket,entry,submissionAttempted ?
                        Observation::MissingAcknowledgement : Observation::NeverSubmitted);
                }
            }
            return true;
        }

        std::optional<RecoveryRequest> Recovery(Ticket ticket) const
        {
            if (!OnOwner() || _pumping || _order.State(ticket) != Phase::Uncertain)
                return std::nullopt;
            auto it = _pending.find(ticket);
            if (it == _pending.end())
                return std::nullopt;
            return Request(ticket,it->second);
        }

        // Trusted integration boundary only. The caller must first prove
        // durable reservation, exact write identity, all effects and a
        // current admission fence. This does NOT verify the database proof.
        // A generation prevents an earlier recovery result from releasing
        // a newer failed delivery of the same operation.
        bool AcceptVerifiedOutcome(RecoveryRequest const& request, ReconciledOutcome outcome)
        {
            if (!OnOwner() || _pumping)
                return false;
            auto it = _pending.find(request.ticket);
            if (it == _pending.end() || !Matches(request,it->second) ||
                it->second.generation == 0 || it->second.snapshot ||
                (it->second.purchasePhase == PurchasePhase::ReservationCancellation &&
                    (outcome != ReconciledOutcome::VerifiedNoEffect || it->second.observation == Observation::NeverSubmitted ||
                     it->second.readbackVerified != PurchasePhaseProof::ReservationCancelled)) ||
                (it->second.purchasePhase != PurchasePhase::Single && it->second.purchasePhase != PurchasePhase::ReservationCancellation &&
                    (it->second.purchasePhase != PurchasePhase::Settlement ||
                     it->second.purchaseOutcome != outcome || it->second.observation == Observation::NeverSubmitted ||
                     it->second.readbackVerified != (outcome==ReconciledOutcome::VerifiedCommit ?
                         PurchasePhaseProof::SettlementCommit : PurchasePhaseProof::SettlementNoEffect))) ||
                (outcome == ReconciledOutcome::VerifiedCommit &&
                    it->second.observation == Observation::NeverSubmitted))
                return false;
            if (!_order.Reconciled(request.ticket,outcome))
                return false;
            it->second.verified = outcome;
            it->second.deliveryTaken = false;
            return true;
        }

        // One delivery claim per recovery generation. Caller reconciles
        // live memory or a durable disconnected-session state before release.
        std::optional<Delivery> TakeDelivery(Ticket ticket)
        {
            if (!OnOwner() || _pumping || _order.State(ticket) != Phase::Delivering)
                return std::nullopt;
            auto it = _pending.find(ticket);
            if (it == _pending.end() || it->second.snapshot || !it->second.verified || it->second.deliveryTaken)
                return std::nullopt;
            it->second.deliveryTaken = true;
            return Delivery{Request(ticket,it->second),*it->second.verified};
        }

        bool CompleteDelivery(Delivery const& delivery, bool ownerStateReconciled)
        {
            if (!OnOwner() || _pumping)
                return false;
            auto it = _pending.find(delivery.request.ticket);
            if (it == _pending.end() || !Matches(delivery.request,it->second) ||
                it->second.snapshot || (it->second.purchasePhase==PurchasePhase::RepairEffect || it->second.purchasePhase==PurchasePhase::RepairReconciliationEvidence || it->second.purchasePhase==PurchasePhase::RepairTerminal || it->second.purchasePhase==PurchasePhase::RepairNoDebitFence || it->second.purchasePhase==PurchasePhase::RepairNoDebitTerminal || it->second.purchasePhase==PurchasePhase::ChallengeSemiIntent || it->second.purchasePhase==PurchasePhase::ChallengeSemiEffect) ||
                !it->second.deliveryTaken || it->second.verified != delivery.outcome)
                return false;
            return FinishDelivery(delivery.request.ticket,it->second,ownerStateReconciled);
        }

        // Only the adapter can verify that the exact read task has drained,
        // and that a successful holder is valid under the current durable
        // lease. For discarded reads require positive drain evidence too.
        // VerifiedNoEffect is internal queue bookkeeping for read-only work,
        // not a transaction result exposed to the caller.
        bool AcceptVerifiedSnapshot(RecoveryRequest const& request, SnapshotDisposition disposition,
            bool readTaskDrained, bool exactCurrentSnapshot)
        {
            if (!OnOwner() || _pumping || !readTaskDrained)
                return false;
            auto it = _pending.find(request.ticket);
            if (it == _pending.end() || !it->second.snapshot || !Matches(request,it->second) ||
                !it->second.generation ||
                (disposition != SnapshotDisposition::ReadyForOwner && disposition != SnapshotDisposition::Discarded) ||
                (disposition == SnapshotDisposition::ReadyForOwner &&
                    (request.observation != Observation::SnapshotFutureReady || !exactCurrentSnapshot ||
                        it->second.snapshotReadyTaken)))
                return false;
            if (!_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedNoEffect))
                return false;
            it->second.snapshotDisposition = disposition;
            it->second.deliveryTaken = false;
            return true;
        }

        std::optional<SnapshotDelivery> TakeSnapshotDelivery(Ticket ticket)
        {
            if (!OnOwner() || _pumping || _order.State(ticket) != Phase::Delivering)
                return std::nullopt;
            auto it = _pending.find(ticket);
            if (it == _pending.end() || !it->second.snapshot ||
                !it->second.snapshotDisposition || it->second.deliveryTaken)
                return std::nullopt;
            it->second.deliveryTaken = true;
            if (*it->second.snapshotDisposition == SnapshotDisposition::ReadyForOwner)
                it->second.snapshotReadyTaken = true;
            return SnapshotDelivery{Request(ticket,it->second),*it->second.snapshotDisposition};
        }

        // Keep the key held through Player attachment or authoritative
        // cancellation/cleanup. A failed delivery is explicitly recovered.
        bool CompleteSnapshotDelivery(SnapshotDelivery const& delivery, bool ownerStateReconciled)
        {
            if (!OnOwner() || _pumping)
                return false;
            auto it = _pending.find(delivery.request.ticket);
            if (it == _pending.end() || !it->second.snapshot || !Matches(delivery.request,it->second) ||
                !it->second.deliveryTaken || it->second.snapshotDisposition != delivery.disposition)
                return false;
            return FinishDelivery(delivery.request.ticket,it->second,ownerStateReconciled);
        }

        bool CloseAdmission()
        {
            if (!OnOwner() || _pumping) return false;
            _order.CloseAdmission();
            return true;
        }

        bool Drained() const
        {
            return OnOwner() && !_pumping && _pending.empty() && _order.Drained();
        }

    private:
        friend class ManagedCharacterCoordinator;

        // A penalty intent is never an ordinary terminal delivery.
        // Bind the existing original single-key reservation to its
        // explicit phase, before any SQL can be submitted.
        bool MarkChallengeSemiIntent(PreparationPermit& permit)
        {
            auto* e=MatchPreparation(permit);
            if (!e || e->snapshot || e->purchasePhase!=PurchasePhase::Single) return false;
            e->purchasePhase=permit.purchasePhase=PurchasePhase::ChallengeSemiIntent;
            return true;
        }

        bool AcceptVerifiedChallengeSemiIntent(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& e=it->second;
            if (e.snapshot || !e.generation || e.purchasePhase!=PurchasePhase::ChallengeSemiIntent ||
                e.observation!=Observation::Acknowledged || e.verified ||
                !_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedCommit)) return false;
            e.verified=ReconciledOutcome::VerifiedCommit;
            e.deliveryTaken=false;
            return true;
        }

        // One original ticket, same operation and held owner revision.
        // No ordinary delivery or successor reservation between intent
        // and effect. A second continuation is rejected.
        std::optional<PreparationPermit> ContinueChallengeSemiEffect(Delivery const& delivery)
        {
            if (!OnOwner() || _pumping) return std::nullopt;
            auto it=_pending.find(delivery.request.ticket);
            if (it==_pending.end() || !Matches(delivery.request,it->second)) return std::nullopt;
            auto& e=it->second;
            if (e.snapshot || e.purchasePhase!=PurchasePhase::ChallengeSemiIntent ||
                !e.deliveryTaken || e.verified!=ReconciledOutcome::VerifiedCommit ||
                delivery.outcome!=ReconciledOutcome::VerifiedCommit || e.observation!=Observation::Acknowledged ||
                !e.generation || e.generation==std::numeric_limits<std::uint64_t>::max() ||
                !_order.ContinueHeldDelivery(delivery.request.ticket)) return std::nullopt;
            e.verified.reset(); e.readbackVerified.reset(); e.deliveryTaken=false;
            e.purchasePhase=PurchasePhase::ChallengeSemiEffect;
            ++e.generation;
            e.observation=Observation::Waiting; e.preparing=true;
            return PreparationPermit{delivery.request.ticket,_dispatcherEpoch,e.operationId,e.generation,e.purchasePhase};
        }

        bool AcceptVerifiedChallengeSemiEffect(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return false;
            auto& e=it->second;
            if (e.snapshot || !e.generation || e.purchasePhase!=PurchasePhase::ChallengeSemiEffect ||
                e.observation!=Observation::Acknowledged || e.verified ||
                !_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedCommit)) return false;
            e.verified=ReconciledOutcome::VerifiedCommit; e.deliveryTaken=false;
            return true;
        }

        bool CompleteChallengeSemiEffect(Delivery const& delivery)
        {
            if (!OnOwner() || _pumping) return false;
            auto it=_pending.find(delivery.request.ticket);
            if (it==_pending.end() || !Matches(delivery.request,it->second)) return false;
            auto& e=it->second;
            if (e.snapshot || e.purchasePhase!=PurchasePhase::ChallengeSemiEffect ||
                !e.deliveryTaken || e.verified!=ReconciledOutcome::VerifiedCommit ||
                delivery.outcome!=ReconciledOutcome::VerifiedCommit || e.observation!=Observation::Acknowledged)
                return false;
            return FinishDelivery(delivery.request.ticket,e,true);
        }

        // Private continuation of the original frozen lane only. The
        // coordinator must have an exact positive historical reservation
        // observation and sticky pre-effect interruption. A failed live
        // quote may have a historical observation without verified proof.
        // Never accept a potentially submitted/uncertain effect here.
        std::optional<PreparationPermit> AdvanceRepairNoDebitFence(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return std::nullopt;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return std::nullopt;
            auto& entry=it->second;
            bool const reservation=entry.purchasePhase==PurchasePhase::RepairReservation &&
                entry.generation==1 && entry.observation==Observation::Acknowledged &&
                (!entry.readbackVerified || entry.readbackVerified==PurchasePhaseProof::RepairReservationVerified);
            bool const refusedEffect=entry.purchasePhase==PurchasePhase::RepairEffect &&
                entry.generation==2 && entry.observation==Observation::NeverSubmitted && !entry.readbackVerified;
            if ((!reservation && !refusedEffect) || entry.snapshot || entry.preparing ||
                entry.future.valid() || entry.readbackPoll || entry.verified || entry.deliveryTaken ||
                !_order.ContinueUncertain(request.ticket)) return std::nullopt;
            entry.readbackVerified.reset();
            entry.purchasePhase=PurchasePhase::RepairNoDebitFence;
            ++entry.generation;
            entry.observation=Observation::Waiting;
            entry.preparing=true;
            return PreparationPermit{request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        // Private same-ticket continuation only after exact local
        // metadata reconciliation and acknowledged fence readback.
        std::optional<PreparationPermit> AdvanceRepairNoDebitTerminal(RecoveryRequest const& request)
        {
            if (!OnOwner() || _pumping || _order.State(request.ticket)!=Phase::Uncertain) return std::nullopt;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end() || !Matches(request,it->second)) return std::nullopt;
            auto& entry=it->second;
            if (entry.purchasePhase!=PurchasePhase::RepairNoDebitFence ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairNoDebitFenceVerified ||
                !entry.generation || entry.generation==std::numeric_limits<std::uint64_t>::max() ||
                entry.snapshot || entry.preparing || entry.future.valid() || entry.readbackPoll ||
                entry.verified || entry.deliveryTaken || !_order.ContinueUncertain(request.ticket)) return std::nullopt;
            entry.readbackVerified.reset();
            entry.purchasePhase=PurchasePhase::RepairNoDebitTerminal;
            ++entry.generation;
            entry.observation=Observation::Waiting;
            entry.preparing=true;
            return PreparationPermit{request.ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.purchasePhase};
        }

        // Same short pool observation gate as native repair release,
        // but only for original verified no-debit metadata reconciliation.
        // No SQL, hook, allocation or pool call while the lock is held.
        std::unique_lock<std::mutex> TryAcquireNoDebitReconciliationGate(
            RecoveryRequest const& request,std::uint64_t stamp,bool& changed)
        {
            changed=true;
            if (request.purchasePhase!=PurchasePhase::RepairNoDebitFence ||
                request.observation!=Observation::Acknowledged ||
                !HasVerifiedPurchaseReadback(request,PurchasePhaseProof::RepairNoDebitFenceVerified))
                return {};
            return _pool.TryAcquireRepairReleasePoolGate(stamp,changed);
        }

        // Only the coordinator's fresh terminal proof may enter the
        // final no-debit release gate. No general delivery API.
        std::unique_lock<std::mutex> TryAcquireNoDebitTerminalReleaseGate(
            RecoveryRequest const& request,std::uint64_t stamp,bool& changed)
        {
            changed=true;
            if (request.purchasePhase!=PurchasePhase::RepairNoDebitTerminal ||
                request.observation!=Observation::Acknowledged ||
                !HasVerifiedPurchaseReadback(request,PurchasePhaseProof::RepairNoDebitTerminalVerified))
                return {};
            return _pool.TryAcquireRepairReleasePoolGate(stamp,changed);
        }

        // Caller holds that gate and has exact current owner evidence.
        // No new submission or delivery callback; the verified no-debit
        // business outcome completes the original ticket exactly once.
        bool CompleteNoDebitTerminalRelease(RecoveryRequest const& request)
        {
            if (request.purchasePhase!=PurchasePhase::RepairNoDebitTerminal ||
                request.observation!=Observation::Acknowledged ||
                !HasVerifiedPurchaseReadback(request,PurchasePhaseProof::RepairNoDebitTerminalVerified))
                return false;
            auto it=_pending.find(request.ticket);
            if (it==_pending.end()) return false;
            auto const& entry=it->second;
            if (entry.snapshot || entry.preparing || entry.future.valid() || entry.readbackPoll ||
                entry.verified || entry.deliveryTaken || entry.builder || entry.submitSnapshot ||
                entry.snapshotFuture.valid()) return false;
            if (!_order.Reconciled(request.ticket,ReconciledOutcome::VerifiedNoEffect) ||
                !_order.Delivered(request.ticket,true)) return false;
            _pending.erase(it);
            return true;
        }

        // Exact coordinator-owned frozen repair only. The permit phase
        // selects the claim; a caller cannot choose a different SQL phase.
        bool SubmitPreparedFrozenRepair(PreparationPermit const& permit,Transaction tx,
            RepairPublicationInterruption& token,std::uint64_t attachmentGeneration,
            std::optional<std::uint64_t> expectedIdlePublication,
            std::optional<Fence::Token> originalOwner=std::nullopt)
        {
            auto* entry=MatchPreparation(permit);
            if (!entry || !attachmentGeneration ||
                !((permit.purchasePhase==PurchasePhase::RepairReservation && permit.generation==1) ||
                  (permit.purchasePhase==PurchasePhase::RepairEffect && permit.generation==2)))
                return false;
            entry->preparing=false;
            bool attempted=false;
            try
            {
                if (!tx || tx.use_count()!=1 || !tx->GetSize() || tx->GetSize()>_statementLimit)
                {
                    HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                    return false;
                }
                if (originalOwner && (!originalOwner->epoch ||
                    !_order.MatchesRunningSingleKey(permit.ticket,originalOwner->guid)))
                {
                    HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                    return false;
                }
                typename Pool::RepairClaim claim{token,permit.operationId,attachmentGeneration,
                    permit.purchasePhase==PurchasePhase::RepairReservation
                        ?RepairPublicationInterruption::Phase::Reservation
                        :RepairPublicationInterruption::Phase::Effect};
                attempted=true;
                if (originalOwner)
                {
                    if constexpr (requires { _pool.AsyncCommitFrozenRepairOnce(std::move(tx),expectedIdlePublication,claim,originalOwner); })
                    {
                        auto result=_pool.AsyncCommitFrozenRepairOnce(std::move(tx),expectedIdlePublication,claim,originalOwner);
                        entry->future=std::move(result.m_future);
                    }
                    else
                    {
                        HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                        return false;
                    }
                }
                else
                {
                    auto result=_pool.AsyncCommitFrozenRepairOnce(std::move(tx),expectedIdlePublication,claim);
                    entry->future=std::move(result.m_future);
                }
                if (claim.refused)
                {
                    // The original claim refusal never submitted SQL.
                    // Discard its refusal future as in the legacy route.
                    entry->future={};
                    HoldForRecovery(permit.ticket,*entry,Observation::NeverSubmitted);
                    return false;
                }
                if (entry->future.valid()) return true;
            }
            catch (...) { /* claim or enqueue may have occurred; retain original lane */ }
            HoldForRecovery(permit.ticket,*entry,attempted?
                Observation::MissingAcknowledgement:Observation::NeverSubmitted);
            return false;
        }

        // Only the ORIGINAL repair preparation (before any publication
        // or phase transition). Never cancel a refused/uncertain future.
        bool MatchesUnpublishedRepairPreparation(PreparationPermit const& permit)
        {
            auto* entry=MatchPreparation(permit);
            return entry && permit.generation==1 && permit.purchasePhase==PurchasePhase::RepairReservation &&
                entry->observation==Observation::Waiting && !entry->future.valid() &&
                !entry->builder && !entry->readbackPoll && !entry->readbackVerified &&
                !entry->effectAttempted && !entry->verified && !entry->deliveryTaken;
        }
        bool CancelUnpublishedRepairPreparation(PreparationPermit const& permit)
        {
            if (!MatchesUnpublishedRepairPreparation(permit) ||
                !_order.CancelNeverSubmittedPreparation(permit.ticket)) return false;
            _pending.erase(permit.ticket);
            return true;
        }

        // Only the coordinator's exact, freshly verified terminal release
        // may consume this phase. Ordinary delivery remains forbidden.
        bool CompleteRepairTerminalDelivery(Delivery const& delivery)
        {
            if (!OnOwner() || _pumping || _order.State(delivery.request.ticket)!=Phase::Delivering)
                return false;
            auto it=_pending.find(delivery.request.ticket);
            if (it==_pending.end() || !Matches(delivery.request,it->second)) return false;
            auto& entry=it->second;
            if (entry.snapshot || entry.purchasePhase!=PurchasePhase::RepairTerminal ||
                entry.observation!=Observation::Acknowledged ||
                entry.readbackVerified!=PurchasePhaseProof::RepairTerminalVerified ||
                !entry.deliveryTaken || entry.verified!=ReconciledOutcome::VerifiedCommit ||
                delivery.outcome!=ReconciledOutcome::VerifiedCommit) return false;
            return FinishDelivery(delivery.request.ticket,entry,true);
        }

        struct Entry
        {
            std::uint64_t operationId = 0;
            std::uint64_t generation = 1;
            Builder builder;
            std::future<bool> future;
            bool preparing = false;
            PurchasePhase purchasePhase = PurchasePhase::Single;
            std::optional<ReconciledOutcome> purchaseOutcome;
            bool effectAttempted = false;
            ReadbackPoller readbackPoll;
            PurchasePhaseProof readbackKind = PurchasePhaseProof::ReservationVerified;
            std::optional<PurchasePhaseProof> readbackVerified;
            bool snapshot = false;
            bool snapshotReadyTaken = false; // no second construction after failed delivery
            SnapshotSubmitter submitSnapshot;
            std::future<void> snapshotFuture;
            std::optional<SnapshotDisposition> snapshotDisposition;
            Observation observation = Observation::Waiting;
            std::optional<ReconciledOutcome> verified;
            bool deliveryTaken = false;
        };

        static bool AllowsReadback(Entry const& entry, PurchasePhaseProof kind)
        {
            switch (entry.purchasePhase)
            {
                case PurchasePhase::AdmissionClaim: return !entry.snapshot && kind==PurchasePhaseProof::AdmissionClaimVerified;
                case PurchasePhase::RepairReservation: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairReservationVerified;
                case PurchasePhase::RepairEffect: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairEffectVerified;
                case PurchasePhase::RepairReconciliationEvidence: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairReconciliationEvidenceVerified;
                case PurchasePhase::RepairTerminal: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairTerminalVerified;
                case PurchasePhase::RepairNoDebitFence: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairNoDebitFenceVerified;
                case PurchasePhase::RepairNoDebitTerminal: return entry.observation==Observation::Acknowledged && kind==PurchasePhaseProof::RepairNoDebitTerminalVerified;
                case PurchasePhase::Reservation: return kind==PurchasePhaseProof::ReservationVerified || kind==PurchasePhaseProof::ReservationAbsentCandidate;
                case PurchasePhase::ReservationCancellation: return kind==PurchasePhaseProof::ReservationCancelled ||
                    kind==PurchasePhaseProof::ReservationWonCancellationRace;
                case PurchasePhase::Effect: return kind==PurchasePhaseProof::EffectObservedCommit || kind==PurchasePhaseProof::EffectNoEffectCandidate;
                case PurchasePhase::RejectionFence: return kind==PurchasePhaseProof::RejectionFenced ||
                    (entry.effectAttempted && kind==PurchasePhaseProof::EffectWonRejectionRace);
                case PurchasePhase::Settlement: return entry.purchaseOutcome && kind==(*entry.purchaseOutcome==ReconciledOutcome::VerifiedCommit ?
                    PurchasePhaseProof::SettlementCommit : PurchasePhaseProof::SettlementNoEffect);
                default: return false;
            }
        }

        bool OnOwner() const { return std::this_thread::get_id() == _owner; }

        Entry* MatchPreparation(PreparationPermit const& permit)
        {
            if (!OnOwner() || _pumping || permit.dispatcherEpoch != _dispatcherEpoch ||
                _order.State(permit.ticket) != Phase::Running)
                return nullptr;
            auto it = _pending.find(permit.ticket);
            if (it == _pending.end() || !it->second.preparing ||
                it->second.snapshot || it->second.operationId != permit.operationId ||
                it->second.generation != permit.generation || it->second.purchasePhase != permit.purchasePhase)
                return nullptr;
            return &it->second;
        }

        RecoveryRequest Request(Ticket ticket, Entry const& entry) const
        {
            return {ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.observation,entry.snapshot,entry.purchasePhase};
        }

        bool Matches(RecoveryRequest const& request, Entry const& entry) const
        {
            return request.dispatcherEpoch == _dispatcherEpoch && request.operationId == entry.operationId &&
                request.generation == entry.generation &&
                request.observation == entry.observation && request.snapshot == entry.snapshot &&
                request.purchasePhase == entry.purchasePhase;
        }

        bool FinishDelivery(Ticket ticket, Entry& entry, bool ownerStateReconciled)
        {
            if (!_order.Delivered(ticket,ownerStateReconciled))
                return false;
            if (ownerStateReconciled)
                _pending.erase(ticket);
            else
            {
                // Saturation fails permanently closed instead of wrapping.
                if (entry.generation == std::numeric_limits<std::uint64_t>::max())
                    entry.generation = 0;
                else
                    ++entry.generation;
                entry.verified.reset();
                entry.readbackVerified.reset();
                entry.snapshotDisposition.reset();
                entry.deliveryTaken = false;
            }
            return true;
        }

        void HoldForRecovery(Ticket ticket, Entry& entry, Observation observation)
        {
            entry.observation = observation;
            _order.DatabaseFinished(ticket,DatabaseOutcome::Unknown);
        }

        Pool& _pool;
        Queue _order;
        std::size_t const _statementLimit;
        std::thread::id const _owner;
        // Non-reused epoch from the future durable admission owner.
        std::uint64_t const _dispatcherEpoch;
        std::map<Ticket,Entry> _pending;
        bool _pumping = false;
    };
}
