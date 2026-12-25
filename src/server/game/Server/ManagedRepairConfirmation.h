// CosmicCuddle - dormant, owner-context, value-only single repair offer.
// This is consent state, not a writer permit or a durable operation ID.
#pragma once
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    template<class Quote>
    class ManagedRepairConfirmation
    {
    public:
        using Clock=std::chrono::steady_clock;
        // Proposed bounded fixture expiry; no live UI/config activation.
        static constexpr auto Lifetime=std::chrono::seconds(30);
        struct Offer
        {
            std::shared_ptr<Quote const> quote;
            std::uint64_t operation;
            Clock::time_point expires;
        };

        void Clear() { _ready=false; _pending.reset(); } // never reset the request sequence

        std::uint64_t Stage(Quote quote,std::uint64_t operation,Clock::time_point now)
        {
            Clear();
            if (!operation || quote.request || !quote.attachmentGeneration ||
                !quote.preimage.npc || _sequence==std::numeric_limits<std::uint64_t>::max())
                return 0;
            quote.request=++_sequence;
            auto const request=quote.request;
            _pending=Offer{std::make_shared<Quote const>(std::move(quote)),operation,now+Lifetime};
            return request;
        }

        // Only expose the offer after all native stage checks succeed.
        bool Publish(std::uint64_t request,Clock::time_point now)
        {
            if (!_pending || _ready || _pending->quote->request!=request) return false;
            if (now>=_pending->expires) { Clear(); return false; }
            _ready=true;
            return true;
        }

        std::optional<Offer> Take(std::uint64_t request,std::uint64_t generation,
            std::uint64_t npc,Clock::time_point now)
        {
            if (!_pending || !_ready) return std::nullopt;
            if (now>=_pending->expires) { Clear(); return std::nullopt; }
            auto const& quote=*_pending->quote;
            if (!request || quote.request!=request || quote.attachmentGeneration!=generation ||
                quote.preimage.npc!=npc)
                return std::nullopt;
            auto result=std::move(_pending);
            Clear(); // consume BEFORE any native validation/SQL/callback
            return result;
        }

        // Owner-only preview for stage validation. NOT a display or
        // consumption authority; unpublished/expired data may exist here.
        std::shared_ptr<Quote const> Preview(std::uint64_t request) const
        {
            return _pending && _pending->quote->request==request?_pending->quote:nullptr;
        }

        // Display only the original published unexpired offer for this
        // attachment and NPC. This does not consume or authorize a debit.
        std::shared_ptr<Quote const> Published(std::uint64_t request,std::uint64_t generation,
            std::uint64_t npc,Clock::time_point now) const
        {
            if (!_ready || !_pending || now>=_pending->expires) return nullptr;
            auto const& q=*_pending->quote;
            return request && q.request==request && q.attachmentGeneration==generation &&
                q.preimage.npc==npc?_pending->quote:nullptr;
        }

    private:
        std::uint64_t _sequence=0;
        bool _ready=false;
        std::optional<Offer> _pending;
    };
}
