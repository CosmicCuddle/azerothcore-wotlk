/*
 * CosmicCuddle — owner-thread character admission lifecycle candidate.
 * No WorldSession or database caller yet. The durable adapter must establish
 * the proof inputs under its real database fence; they are not attestations
 * produced by this class. Never use local absence as proof of safe login.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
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

    struct PurchaseEvidence
    {
        SessionIdentity identity;
        std::uint64_t fence;
        std::uint64_t operationId;
        bool exactDurableOutcome;
        bool ownerStateRecovered;
        bool durableSlotReleased;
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
            return _leases.emplace(id.guid, Entry{id,0,0,0,LeaseState::Loading,false}).second;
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
                fence && entry->fence == fence && !entry->operation;
        }

        // Before any live purchase-owned mutation or submission, prevent new
        // ordinary work under this lease. Caller must drain existing writers
        // and create the durable slot before attempting a purchase.
        bool HoldPurchase(SessionIdentity id, std::uint64_t fence, std::uint64_t operationId)
        {
            if (!operationId || !MayAdmitOrdinaryWork(id,fence))
                return false;
            Match(id)->operation = operationId;
            return true;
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
                !proof.durableSlotReleased)
                return false;
            entry->operation = 0;
            return true;
        }

        // Separate final-save lane. Caller must arrange ordered admission and
        // exactly-once submission; this predicate alone is not a save token.
        bool MayPrepareFinalSave(SessionIdentity id, std::uint64_t fence) const
        {
            auto const* entry = Match(id);
            return entry && entry->state == LeaseState::Closing && fence &&
                entry->fence == fence && entry->playerAttached && !entry->operation && !entry->queryTicket;
        }

        // Even canceled loading must have authoritative release evidence.
        // Pending holders must be drained/canceled before retirement, with
        // the recorded fence. If authorization never completed, use fence
        // zero locally only after proving that exact owner's claim is gone.
        bool Retire(CloseEvidence const& proof)
        {
            Entry* entry = Match(proof.identity);
            if (!entry || entry->state != LeaseState::Closing ||
                entry->fence != proof.fence || entry->operation ||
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
        struct Entry
        {
            SessionIdentity identity;
            std::uint64_t fence;
            std::uint64_t operation;
            std::uint64_t queryTicket;
            LeaseState state;
            bool playerAttached;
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
