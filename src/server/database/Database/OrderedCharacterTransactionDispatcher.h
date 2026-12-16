/*
 * CosmicCuddle — explicit, owner-thread transaction dispatcher candidate.
 * Uses a DatabaseWorkerPool's existing async transaction API. Not installed
 * globally; no legacy writer is routed here yet. No durability API version
 * is advertised. Only use with reviewed durable reservation and writer fence.
 */
#pragma once

#include "CharacterWriteOrdering.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <optional>
#include <thread>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    enum class Observation : std::uint8_t
    {
        Waiting, NeverSubmitted, Acknowledged, MissingAcknowledgement
    };

    struct RecoveryRequest
    {
        Ticket ticket;
        std::uint64_t dispatcherEpoch;
        std::uint64_t operationId;
        std::uint64_t generation;
        Observation observation;
    };

    struct Delivery
    {
        RecoveryRequest request;
        ReconciledOutcome outcome;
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
                it->second.generation == 0 ||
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
            if (it == _pending.end() || !it->second.verified || it->second.deliveryTaken)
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
                !it->second.deliveryTaken || it->second.verified != delivery.outcome)
                return false;
            if (!_order.Delivered(delivery.request.ticket,ownerStateReconciled))
                return false;
            if (ownerStateReconciled)
                _pending.erase(it);
            else
            {
                // Saturation fails permanently closed instead of wrapping.
                if (it->second.generation == std::numeric_limits<std::uint64_t>::max())
                    it->second.generation = 0;
                else
                    ++it->second.generation;
                it->second.verified.reset();
                it->second.deliveryTaken = false;
            }
            return true;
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
        struct Entry
        {
            std::uint64_t operationId = 0;
            std::uint64_t generation = 1;
            Builder builder;
            std::future<bool> future;
            Observation observation = Observation::Waiting;
            std::optional<ReconciledOutcome> verified;
            bool deliveryTaken = false;
        };

        bool OnOwner() const { return std::this_thread::get_id() == _owner; }

        RecoveryRequest Request(Ticket ticket, Entry const& entry) const
        {
            return {ticket,_dispatcherEpoch,entry.operationId,entry.generation,entry.observation};
        }

        bool Matches(RecoveryRequest const& request, Entry const& entry) const
        {
            return request.dispatcherEpoch == _dispatcherEpoch && request.operationId == entry.operationId &&
                request.generation == entry.generation &&
                request.observation == entry.observation;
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
