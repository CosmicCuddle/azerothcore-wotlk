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

    enum class LeaseState : std::uint8_t { Loading, Active, Closing };

    struct AdmissionEvidence
    {
        SessionIdentity identity;
        std::uint64_t fence;
        bool ownershipVerified;
        bool earlierWritersDrained;
        bool unresolvedSlotClear;
        bool orderedLoginSnapshot;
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
            return _leases.emplace(id.guid, Entry{id,0,0,LeaseState::Loading}).second;
        }

        // Only the current loading attempt can become active. A fresh process
        // must still check the durable unresolved slot and acquire a new fence.
        bool Admit(AdmissionEvidence const& proof)
        {
            Entry* entry = Match(proof.identity);
            if (_closed || !entry || entry->state != LeaseState::Loading ||
                !proof.fence || !proof.ownershipVerified ||
                !proof.earlierWritersDrained || !proof.unresolvedSlotClear ||
                !proof.orderedLoginSnapshot)
                return false;
            entry->fence = proof.fence;
            entry->state = LeaseState::Active;
            return true;
        }

        bool MayAdmitOrdinaryWork(SessionIdentity id, std::uint64_t fence) const
        {
            auto const* entry = Match(id);
            return !_closed && entry && entry->state == LeaseState::Active &&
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
                entry->fence == fence && !entry->operation;
        }

        // Even canceled loading must have authoritative release evidence.
        // For a loading attempt without an admitted fence, the durable adapter
        // must prove its claim is gone and use fence zero for this local entry.
        bool Retire(CloseEvidence const& proof)
        {
            Entry* entry = Match(proof.identity);
            if (!entry || entry->state != LeaseState::Closing ||
                entry->fence != proof.fence || entry->operation ||
                !proof.finalSaveSettled || !proof.noEarlierOrPendingWriters ||
                !proof.durableAdmissionReleased)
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
            LeaseState state;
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
