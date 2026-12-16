/*
 * CosmicCuddle — exact one-shot binding for a managed login query holder.
 * No live callers until durable ownership and writer coverage are installed.
 * The lifecycle owner supplies evidence from the actual durable adapter.
 */
#pragma once

#include "CharacterSessionLeases.h"
#include "QueryHolder.h"
#include <memory>

namespace Acore::CharacterWriteOrdering
{
    class BoundLoginSnapshot
    {
    public:
        BoundLoginSnapshot() = default;
        BoundLoginSnapshot(BoundLoginSnapshot const&) = delete;
        BoundLoginSnapshot& operator=(BoundLoginSnapshot const&) = delete;

        // Bind the exact fresh holder before submission. Only a successfully
        // authorized binding may submit the holder, once, via snapshot mode.
        bool Authorize(SessionLeases& leases, AdmissionEvidence const& proof,
            std::shared_ptr<SQLQueryHolderBase const> holder)
        {
            if (_holder || !holder ||
                holder->GetBufferStatus() != QueryHolderBufferStatus::NotChecked ||
                holder->HasCompletedReadOnlySnapshot() ||
                !leases.AuthorizeSnapshot(proof))
                return false;
            _identity = proof.snapshot;
            _holder = std::move(holder);
            return true;
        }

        // Called only after the exact holder's future has been observed.
        // Wrong holder does not consume the intended delivery; exact failed
        // delivery is consumed and requires explicit lifecycle retirement.
        bool Complete(SessionLeases& leases, SQLQueryHolderBase const& delivered,
            bool durableFenceStillCurrent)
        {
            if (!_holder || _holder.get() != &delivered || _consumed)
                return false;
            _consumed = true;
            return leases.Admit({_identity,
                delivered.HasCompletedReadOnlySnapshot() &&
                    delivered.GetBufferStatus() == QueryHolderBufferStatus::Complete,
                durableFenceStillCurrent});
        }

    private:
        std::shared_ptr<SQLQueryHolderBase const> _holder;
        SnapshotIdentity _identity{};
        bool _consumed = false;
    };
}
