/*
 * CosmicCuddle — owner-thread character admission lifecycle candidate.
 * No WorldSession or database caller yet. The durable adapter must establish
 * the proof inputs under its real database fence; they are not attestations
 * produced by this class. Never use local absence as proof of safe login.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <vector>
#include <utility>

#define COSMIC_PURCHASE_RECONCILIATION_COMPLETION_API_VERSION 1
#include <thread>

namespace Acore::CharacterWriteOrdering
{
    struct SessionIdentity
    {
        std::uint32_t guid;
        std::uint32_t account;
        std::uint64_t epoch; // globally non-reused durable admission epoch
    };

    enum class LeaseState : std::uint8_t { Loading, SnapshotPending, ConstructingPlayer, Active, Closing };

    // A process-local ordered query ticket is not a durable lease fence.
    // The adapter must bind it to exactly one submitted holder.
    struct SnapshotIdentity
    {
        SessionIdentity owner;
        std::uint64_t fence;
        std::uint64_t queryTicket;
    };

    struct AdmissionEvidence
    {
        SnapshotIdentity snapshot;
        bool ownershipVerified;
        bool earlierWritersDrained;
        bool unresolvedSlotClear;
    };

    struct SnapshotEvidence
    {
        SnapshotIdentity snapshot;
        bool orderedLoginSnapshot;
        bool durableFenceStillCurrent;
    };

    enum class MutationOutcome : std::uint8_t { VerifiedCommit, VerifiedNoEffect };

    struct PurchaseEvidence
    {
        SessionIdentity identity;
        std::uint64_t fence; // original revision before reservation
        std::uint64_t operationId;
        std::uint64_t settledRevision;
        MutationOutcome outcome;
        bool exactDurableOutcome;
        bool ownerStateRecovered;
        bool durableSlotReleased;
    };

    struct SaveEvidence
    {
        SessionIdentity identity;
        std::uint64_t fence;
        std::uint64_t saveId;
        std::uint64_t settledRevision;
        MutationOutcome outcome;
        bool exactDurableOutcome;
        bool ownerStateRecovered;
        bool currentDurableOwner;
    };

    struct CloseEvidence
    {
        SessionIdentity identity;
        std::uint64_t fence;
        bool finalSaveSettled;
        bool noEarlierOrPendingWriters;
        bool durableAdmissionReleased;
        bool ownerDetached; // positive evidence: no Player remains attached
    };

    class SessionLeases
    {
    public:
        explicit SessionLeases(std::size_t limit = 2048)
            : _limit(limit), _owner(std::this_thread::get_id()) {}

        SessionLeases(SessionLeases const&) = delete;
        SessionLeases& operator=(SessionLeases const&) = delete;

        // Reserve local loading state before any holder is submitted.
        // Never replace an old lease just because a new socket appeared.
        bool BeginLoad(SessionIdentity id)
        {
            if (!OnOwner() || _closed || !id.guid || !id.account || !id.epoch ||
                _leases.size() >= _limit || _leases.count(id.guid))
                return false;
            return _leases.emplace(id.guid, Entry{id,0,0,0,LeaseState::Loading,false,0,false,false,false}).second;
        }

        // Before submitting a login query holder, the durable adapter must
        // establish admission and reserve the exact ordered query ticket.
        // The caller may submit only on this one-shot transition succeeding.
        bool AuthorizeSnapshot(AdmissionEvidence const& proof)
        {
            Entry* entry = Match(proof.snapshot.owner);
            if (!entry || _closed || entry->state != LeaseState::Loading ||
                !proof.snapshot.fence || !proof.snapshot.queryTicket ||
                !proof.ownershipVerified || !proof.earlierWritersDrained ||
                !proof.unresolvedSlotClear)
                return false;
            entry->fence = proof.snapshot.fence;
            entry->queryTicket = proof.snapshot.queryTicket;
            entry->state = LeaseState::SnapshotPending;
            return true;
        }

        // At completion, before Player construction or script effects.
        // A canceled, replayed, wrong-owner or stale-fence holder cannot
        // activate the lease. Failure retains it for explicit retirement.
        bool Admit(SnapshotEvidence const& proof)
        {
            Entry* entry = Match(proof.snapshot.owner);
            if (!entry || _closed || entry->state != LeaseState::SnapshotPending ||
                entry->fence != proof.snapshot.fence ||
                entry->queryTicket != proof.snapshot.queryTicket ||
                !proof.orderedLoginSnapshot || !proof.durableFenceStillCurrent)
                return false;
            // Successful snapshot authorizes construction, not an active
            // Player. LoadFromDB may still fail or be canceled.
            entry->state = LeaseState::ConstructingPlayer;
            return true;
        }

        // Only after successful construction on the owning context. The
        // adapter must also account for any initialization writers before
        // admission or cleanup. A canceled construction cannot activate.
        bool ConfirmPlayerAttached(SnapshotIdentity const& snapshot,
            bool exactPlayerAttached, bool durableFenceStillCurrent)
        {
            Entry* entry = Match(snapshot.owner);
            if (!entry || _closed || entry->state != LeaseState::ConstructingPlayer ||
                entry->fence != snapshot.fence || entry->queryTicket != snapshot.queryTicket ||
                !exactPlayerAttached || !durableFenceStillCurrent)
                return false;
            entry->queryTicket = 0;
            entry->playerAttached = true;
            entry->state = LeaseState::Active;
            return true;
        }

        bool MayAdmitOrdinaryWork(SessionIdentity id, std::uint64_t fence) const
        {
            auto const* entry = Match(id);
            return entry && !_closed && entry->state == LeaseState::Active &&
                fence && entry->fence == fence && !entry->operation && !entry->saveId;
        }

        // Before any live purchase-owned mutation or submission, prevent new
        // ordinary work under this lease. Caller must drain existing writers
        // and create the durable slot before attempting a purchase.
        bool HoldPurchase(SessionIdentity id, std::uint64_t fence, std::uint64_t operationId)
        {
            if (!operationId || fence > std::numeric_limits<std::uint64_t>::max()-4 ||
                !MayAdmitOrdinaryWork(id,fence))
                return false;
            auto* entry = Match(id);
            entry->operation = operationId;
            entry->reconciliationStarted = false;
            return true;
        }

        // Claim exactly one attempt to apply a verified purchase result to
        // the attached owner. Failed/partial application retains the hold;
        // do not retry this mutation. Detached recovery is a separate path.
        // Caller still must verify durable proof and actual Player context.
        bool ClaimPurchaseReconciliation(SessionIdentity id, std::uint64_t fence,
            std::uint64_t operationId)
        {
            auto* entry = Match(id);
            if (!entry || !fence || entry->fence != fence || !operationId ||
                entry->operation != operationId || !entry->playerAttached ||
                (entry->state != LeaseState::Active && entry->state != LeaseState::Closing) ||
                entry->reconciliationStarted)
                return false;
            entry->reconciliationStarted = true;
            return true;
        }

        // Record the verified result of the one-shot owner application.
        // A started but failed/partial application must NOT reach this call.
        // The adapter still owns the actual Player postimage and writer proof.
        bool CompletePurchaseReconciliation(SessionIdentity id, std::uint64_t fence,
            std::uint64_t operationId, MutationOutcome outcome)
        {
            auto* entry = Match(id);
            if (!entry || !fence || entry->fence != fence || !operationId ||
                entry->operation != operationId || !entry->playerAttached ||
                !entry->reconciliationStarted || entry->reconciliationCompleted ||
                (entry->state != LeaseState::Active && entry->state != LeaseState::Closing) ||
                (outcome != MutationOutcome::VerifiedCommit && outcome != MutationOutcome::VerifiedNoEffect))
                return false;
            entry->reconciliationCompleted = outcome;
            return true;
        }

        bool HasCompletedPurchaseReconciliation(SessionIdentity id,std::uint64_t fence,
            std::uint64_t operationId,MutationOutcome outcome) const
        {
            auto const* entry=Match(id);
            return entry && fence && entry->fence==fence && operationId && entry->operation==operationId &&
                entry->playerAttached && entry->reconciliationStarted && entry->reconciliationCompleted==outcome;
        }

        // On disconnect/close, retain the lease and outstanding operation.
        // No ordinary or new purchase work is admitted while closing.
        bool BeginClose(SessionIdentity id)
        {
            Entry* entry = Match(id);
            if (!entry || entry->state == LeaseState::Closing)
                return false;
            entry->state = LeaseState::Closing;
            return true;
        }

        // Requires the exact durable operation and owner-thread state proof,
        // including safe disconnected-session reconciliation. No timeout or
        // failed callback can clear a hold.
        bool ResolvePurchase(PurchaseEvidence const& proof)
        {
            Entry* entry = Match(proof.identity);
            if (!entry || !proof.fence || entry->fence != proof.fence ||
                !proof.operationId || entry->operation != proof.operationId ||
                !proof.exactDurableOutcome || !proof.ownerStateRecovered ||
                !proof.durableSlotReleased || !entry->playerAttached || !entry->reconciliationStarted ||
                entry->reconciliationCompleted != proof.outcome)
                return false;
            // The attached owner must have claimed its exact one-shot
            // reconciliation first, even for a verified no-effect outcome.
            // Detached recovery requires a separate authoritative path;
            // a proof flag cannot substitute for local reconciliation.
            // The matched purchase protocol reserves at +1, applies at
            // +2 and resolves at +3, or resolves a reserved rejection at +2.
            // A merely unsubmitted reservation needs separate positive
            // cancellation evidence; never infer it from missing rows.
            if (proof.outcome != MutationOutcome::VerifiedCommit &&
                proof.outcome != MutationOutcome::VerifiedNoEffect)
                return false;
            auto const advance = proof.outcome == MutationOutcome::VerifiedCommit ? 3u : 2u;
            if (proof.fence > std::numeric_limits<std::uint64_t>::max()-advance ||
                proof.settledRevision != proof.fence+advance)
                return false;
            entry->fence = proof.settledRevision;
            entry->operation = 0;
            entry->reconciliationStarted = false;
            entry->reconciliationCompleted.reset();
            return true;
        }

        // Separate from a reserved purchase: the exact original revision
        // was fenced by an immutable cancellation record. No effects were
        // reserved or applied. Adapter must verify unchanged owner state.
        bool ResolveUnreservedCancellation(PurchaseEvidence const& proof)
        {
            auto* entry=Match(proof.identity);
            if (!entry || !proof.fence || entry->fence!=proof.fence ||
                !proof.operationId || entry->operation!=proof.operationId ||
                proof.fence==std::numeric_limits<std::uint64_t>::max() ||
                proof.settledRevision!=proof.fence+1 || proof.outcome!=MutationOutcome::VerifiedNoEffect ||
                !proof.exactDurableOutcome || !proof.ownerStateRecovered || !proof.durableSlotReleased ||
                !entry->playerAttached || entry->reconciliationStarted || entry->reconciliationCompleted)
                return false;
            entry->fence=proof.settledRevision;
            entry->operation=0;
            return true;
        }

        // Hold ordinary/final save before preparing any owner state.
        // Caller also needs the matching dispatcher permit and durable
        // claim; this local hold alone cannot authorize a SQL writer.
        bool HoldSave(SessionIdentity id, std::uint64_t fence, std::uint64_t saveId, bool finalSave)
        {
            if (!saveId || fence == std::numeric_limits<std::uint64_t>::max() ||
                !(finalSave ? MayPrepareFinalSave(id,fence) : MayAdmitOrdinaryWork(id,fence)))
                return false;
            auto* entry = Match(id);
            entry->saveId = saveId;
            entry->finalSaveInFlight = finalSave;
            return true;
        }

        // All-or-none owner-thread hold. Validate every lease before
        // mutating any; no callback or allocation between validation and
        // application. The dispatcher must already reserve the same keys.
        bool HoldSaveGroup(std::vector<std::pair<SessionIdentity,std::uint64_t>> const& owners,
            std::uint64_t saveId)
        {
            if (!OnOwner() || !saveId || owners.empty() || owners.size()>32) return false;
            for (std::size_t i=0;i<owners.size();++i)
            {
                auto const& [id,fence]=owners[i];
                if (fence==std::numeric_limits<std::uint64_t>::max() ||
                    !MayAdmitOrdinaryWork(id,fence)) return false;
                for (std::size_t j=0;j<i;++j)
                    if (owners[j].first.guid==id.guid) return false;
            }
            for (auto const& [id,fence]:owners)
            {
                auto* entry=Match(id);
                entry->saveId=saveId;
                entry->finalSaveInFlight=false;
            }
            return true;
        }

        // A money-only capture must not masquerade as a full final save.
        bool HasOrdinarySaveHold(SessionIdentity id,std::uint64_t fence,std::uint64_t saveId) const
        {
            auto const* entry=Match(id);
            return entry && entry->state==LeaseState::Active && entry->playerAttached &&
                !entry->operation && fence && entry->fence==fence && saveId &&
                entry->saveId==saveId && !entry->finalSaveInFlight && !entry->fencedRepairHold;
        }

        // The closing lane never becomes available to ordinary work
        // after a final save is prepared or committed.
        bool HasFinalSaveHold(SessionIdentity id,std::uint64_t fence,std::uint64_t saveId) const
        {
            auto const* entry=Match(id);
            return entry && entry->state==LeaseState::Closing && entry->playerAttached &&
                !entry->operation && !entry->queryTicket && fence && entry->fence==fence &&
                saveId && entry->saveId==saveId && entry->finalSaveInFlight &&
                !entry->finalSaveCommitted && !entry->fencedRepairHold;
        }

        bool HasCommittedFinalSave(SessionIdentity id,std::uint64_t fence) const
        {
            auto const* entry=Match(id);
            return entry && entry->state==LeaseState::Closing && entry->playerAttached &&
                !entry->operation && !entry->queryTicket && !entry->saveId &&
                fence && entry->fence==fence && !entry->finalSaveInFlight &&
                entry->finalSaveCommitted && !entry->fencedRepairHold;
        }

        // A verified no-debit fence has advanced the durable revision,
        // but the original service and all ordinary work remain held.
        // Observation only; not mutation, terminal settlement or release.
        bool HasFencedRepairHold(SessionIdentity id,std::uint64_t fence,std::uint64_t operation) const
        {
            auto const* entry=Match(id);
            return entry && entry->state==LeaseState::Active && entry->playerAttached &&
                !entry->operation && fence && entry->fence==fence && operation &&
                entry->saveId==operation && !entry->finalSaveInFlight && entry->fencedRepairHold;
        }

        // Retain the original revision until exact journal, new revision
        // and owner-state recovery have ALL been verified. No ack alone,
        // no replay, no arbitrary jump and no implicit save retry.
        bool ResolveSave(SaveEvidence const& proof)
        {
            auto* entry = Match(proof.identity);
            if (!entry || !proof.fence || entry->fence != proof.fence ||
                !proof.saveId || entry->saveId != proof.saveId || entry->fencedRepairHold ||
                proof.fence == std::numeric_limits<std::uint64_t>::max() ||
                proof.settledRevision != proof.fence+1 ||
                (proof.outcome != MutationOutcome::VerifiedCommit &&
                    proof.outcome != MutationOutcome::VerifiedNoEffect) ||
                !proof.exactDurableOutcome || !proof.ownerStateRecovered || !proof.currentDurableOwner)
                return false;
            entry->fence = proof.settledRevision;
            if (entry->finalSaveInFlight && proof.outcome == MutationOutcome::VerifiedCommit)
                entry->finalSaveCommitted = true;
            entry->saveId = 0;
            entry->finalSaveInFlight = false;
            return true;
        }

        // Separate final-save lane. Caller must arrange ordered admission and
        // exactly-once submission; this predicate alone is not a save token.
        bool MayPrepareFinalSave(SessionIdentity id, std::uint64_t fence) const
        {
            auto const* entry = Match(id);
            return entry && entry->state == LeaseState::Closing && fence &&
                entry->fence == fence && entry->playerAttached && !entry->operation && !entry->queryTicket &&
                !entry->saveId && !entry->finalSaveCommitted;
        }

        // Even canceled loading must have authoritative release evidence.
        // Pending holders must be drained/canceled before retirement, with
        // the recorded fence. If authorization never completed, use fence
        // zero locally only after proving that exact owner's claim is gone.
        bool Retire(CloseEvidence const& proof)
        {
            Entry* entry = Match(proof.identity);
            if (!entry || entry->state != LeaseState::Closing ||
                entry->fence != proof.fence || entry->operation || entry->saveId ||
                !proof.finalSaveSettled || !proof.noEarlierOrPendingWriters ||
                !proof.durableAdmissionReleased || !proof.ownerDetached)
                return false;
            _leases.erase(proof.identity.guid);
            return true;
        }

        bool CloseAdmission()
        {
            if (!OnOwner()) return false;
            _closed = true;
            return true;
        }

        bool Drained() const { return OnOwner() && _leases.empty(); }

    private:
        friend class ManagedCharacterCoordinator;
        // Exact one-step metadata transition, retaining the original
        // saveId. Only the coordinator may call under fresh durable proof,
        // owner preimage and the existing pool observation gate.
        bool AdvanceHeldRepairFence(SessionIdentity id,std::uint64_t fence,
            std::uint64_t operation,std::uint64_t next)
        {
            if (fence==std::numeric_limits<std::uint64_t>::max() ||
                next!=fence+1 || !HasOrdinarySaveHold(id,fence,operation)) return false;
            auto* entry=Match(id);
            entry->fence=next;
            entry->fencedRepairHold=true;
            return true;
        }

        // Only the exact verified no-debit terminal release. The
        // revision was already advanced while held; never advance twice.
        bool ReleaseFencedRepairHold(SessionIdentity id,std::uint64_t fence,std::uint64_t operation)
        {
            if (!HasFencedRepairHold(id,fence,operation)) return false;
            auto* entry=Match(id);
            entry->saveId=0;
            entry->fencedRepairHold=false;
            return true;
        }

        // The coordinator alone proves the original dispatcher permit was
        // never submitted, the durable owner/preimage is unchanged and no
        // local mutation occurred. This is NOT a durable no-effect result.
        // The original revision stays unchanged.
        bool CancelUnpublishedRepairHold(SessionIdentity id,std::uint64_t fence,std::uint64_t operation)
        {
            if (!HasOrdinarySaveHold(id,fence,operation)) return false;
            auto* entry=Match(id);
            entry->saveId=0;
            return true;
        }

        struct Entry
        {
            SessionIdentity identity;
            std::uint64_t fence;
            std::uint64_t operation;
            std::uint64_t queryTicket;
            LeaseState state;
            bool playerAttached;
            std::uint64_t saveId;
            bool finalSaveInFlight;
            bool finalSaveCommitted;
            bool reconciliationStarted;
            std::optional<MutationOutcome> reconciliationCompleted = std::nullopt;
            bool fencedRepairHold = false;
        };

        bool OnOwner() const { return std::this_thread::get_id() == _owner; }

        Entry const* Match(SessionIdentity id) const
        {
            if (!OnOwner()) return nullptr;
            auto it = _leases.find(id.guid);
            if (it == _leases.end() || it->second.identity.account != id.account ||
                it->second.identity.epoch != id.epoch)
                return nullptr;
            return &it->second;
        }

        Entry* Match(SessionIdentity id)
        {
            return const_cast<Entry*>(static_cast<SessionLeases const&>(*this).Match(id));
        }

        std::size_t const _limit;
        std::thread::id const _owner;
        std::map<std::uint32_t,Entry> _leases;
        bool _closed = false;
    };
}
