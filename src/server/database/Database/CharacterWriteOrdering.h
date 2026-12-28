/*
 * CosmicCuddle — isolated multi-character database ordering candidate.
 * No callers in DatabaseWorkerPool until ownership, recovery and writer
 * coverage are reviewed. This class does not execute SQL or prove durability.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace Acore::CharacterWriteOrdering
{
    using Key = std::uint32_t;
    using Ticket = std::uint64_t;
    using Keys = std::vector<Key>;

    enum class Phase : std::uint8_t { Queued, Running, Uncertain, Delivering };
    enum class DatabaseOutcome : std::uint8_t { Committed, NotCommitted, Unknown };
    enum class ReconciledOutcome : std::uint8_t { VerifiedCommit, VerifiedNoEffect };

    // The mutex covers admission, dispatch and completion. SQL and callbacks
    // must execute outside it. A ticket is a process-local ordering identity,
    // NOT an operation ID or a durable write fence.
    class Queue
    {
    public:
        explicit Queue(std::size_t maxOutstanding = 256, std::size_t maxKeys = 32)
            : _maxOutstanding(maxOutstanding), _maxKeys(maxKeys) {}

        std::optional<Ticket> Admit(Keys keys)
        {
            if (keys.empty() || keys.size() > _maxKeys ||
                std::find(keys.begin(), keys.end(), Key(0)) != keys.end())
                return std::nullopt;
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

            std::lock_guard<std::mutex> lock(_mutex);
            if (_closed || _entries.size() >= _maxOutstanding ||
                _last == std::numeric_limits<Ticket>::max())
                return std::nullopt;
            Ticket const ticket = _last + 1;
            _entries.emplace(ticket, Entry{std::move(keys), Phase::Queued, {}});
            _last = ticket;
            return ticket;
        }

        // Admission bookkeeping failed before the ticket was published to
        // the dispatcher. No SQL task or owner callback may exist yet.
        bool CancelQueued(Ticket ticket)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Queued)
                return false;
            _entries.erase(it);
            return true;
        }

        // Select a specific queued ticket before a producer is allowed to
        // mutate owner state or build a save. Never bypass an older
        // overlapping operation, including uncertain owner delivery.
        bool TryStart(Ticket ticket)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto current = _entries.find(ticket);
            if (current == _entries.end() || current->second.phase != Phase::Queued)
                return false;
            for (auto prior = _entries.begin(); prior != current; ++prior)
                if (Overlap(prior->second.keys,current->second.keys))
                    return false;
            current->second.phase = Phase::Running;
            return true;
        }

        // Atomically take one ready operation. Every earlier overlapping
        // ticket (including queued multi-key and uncertain tickets) blocks it.
        // Independent keys can run even while an earlier key is uncertain.
        std::optional<Ticket> TakeReady()
        {
            std::lock_guard<std::mutex> lock(_mutex);
            for (auto current = _entries.begin(); current != _entries.end(); ++current)
            {
                if (current->second.phase != Phase::Queued)
                    continue;
                bool blocked = false;
                for (auto prior = _entries.begin(); prior != current; ++prior)
                    if (Overlap(prior->second.keys, current->second.keys))
                    {
                        blocked = true;
                        break;
                    }
                if (!blocked)
                {
                    current->second.phase = Phase::Running;
                    return current->first;
                }
            }
            return std::nullopt;
        }

        // Do not translate a legacy false callback to NotCommitted; that
        // callback can mean lost acknowledgement. Only a verified rollback
        // can be classified NotCommitted by the future adapter.
        bool DatabaseFinished(Ticket ticket, DatabaseOutcome outcome)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Running)
                return false;
            if (outcome == DatabaseOutcome::Unknown)
                it->second.phase = Phase::Uncertain;
            else if (outcome == DatabaseOutcome::Committed ||
                     outcome == DatabaseOutcome::NotCommitted)
            {
                it->second.outcome = outcome;
                it->second.phase = Phase::Delivering;
            }
            else
                return false;
            return true;
        }

        // Only an authoritative, exact durable proof can call this API.
        // Caller must retain the same key fence and verify operation identity,
        // journal and effects; a newer seq or timeout is not proof.
        bool Reconciled(Ticket ticket, ReconciledOutcome outcome)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Uncertain)
                return false;
            if (outcome != ReconciledOutcome::VerifiedCommit &&
                outcome != ReconciledOutcome::VerifiedNoEffect)
                return false;
            it->second.outcome = outcome == ReconciledOutcome::VerifiedCommit ?
                DatabaseOutcome::Committed : DatabaseOutcome::NotCommitted;
            it->second.phase = Phase::Delivering;
            return true;
        }

        // Continue a verified compound operation without releasing its
        // earlier ticket. Caller verifies the phase-specific durable proof.
        bool ContinueUncertain(Ticket ticket)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Uncertain)
                return false;
            it->second.outcome.reset();
            it->second.phase = Phase::Running;
            return true;
        }

        // Continue a held delivery without erasing its ticket or keys.
        // The dispatcher must independently authorize the exact phase,
        // original delivery and owner reconciliation before calling this.
        bool ContinueHeldDelivery(Ticket ticket)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Delivering ||
                it->second.outcome != DatabaseOutcome::Committed)
                return false;
            it->second.outcome.reset();
            it->second.phase = Phase::Running;
            return true;
        }

        // Still hold all keys while the owner-thread callback reconciles
        // Player state. A callback failure holds them for explicit recovery.
        // The future integration must provide exactly-once callback ownership.
        bool Delivered(Ticket ticket, bool ownerStateReconciled)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            if (it == _entries.end() || it->second.phase != Phase::Delivering)
                return false;
            if (ownerStateReconciled)
                _entries.erase(it);
            else
            {
                it->second.outcome.reset();
                it->second.phase = Phase::Uncertain;
            }
            return true;
        }

        std::optional<Phase> State(Ticket ticket) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _entries.find(ticket);
            return it == _entries.end() ? std::nullopt : std::optional<Phase>(it->second.phase);
        }

        void CloseAdmission()
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _closed = true;
        }

        bool Drained() const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            return _entries.empty();
        }

    private:
        template<class Pool> friend class TransactionDispatcher;
        // A private native one-owner publication cannot borrow a
        // multi-key permit or another character's running ticket.
        bool MatchesRunningSingleKey(Ticket ticket,Key key) const
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it=_entries.find(ticket);
            return key && it!=_entries.end() && it->second.phase==Phase::Running &&
                it->second.keys.size()==1 && it->second.keys.front()==key;
        }

        // Running means reserved by the dispatcher, not necessarily SQL
        // submitted. Only its exact never-submitted preparation check may
        // use this path. No recovery/uncertain/delivering ticket is erased.
        bool CancelNeverSubmittedPreparation(Ticket ticket)
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it=_entries.find(ticket);
            if (it==_entries.end() || it->second.phase!=Phase::Running || it->second.outcome)
                return false;
            _entries.erase(it);
            return true;
        }

        struct Entry
        {
            Keys keys;
            Phase phase;
            std::optional<DatabaseOutcome> outcome;
        };

        static bool Overlap(Keys const& a, Keys const& b)
        {
            auto i = a.begin(), j = b.begin();
            while (i != a.end() && j != b.end())
            {
                if (*i == *j) return true;
                if (*i < *j) ++i;
                else ++j;
            }
            return false;
        }

        std::size_t const _maxOutstanding;
        std::size_t const _maxKeys;
        mutable std::mutex _mutex;
        std::map<Ticket, Entry> _entries;
        Ticket _last = 0;
        bool _closed = false;
    };
}
