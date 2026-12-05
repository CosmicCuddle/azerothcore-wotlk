#pragma once

#include "PB59RestartGrantMarker.h"

namespace PB59::Custody
{
struct RestartGrantClearanceRequest
{
    StoreScope scope;
    Attempt root;
    ClearanceDigest approval;
};

struct RecordedRestartGrantMarker
{
    StoreScope scope;
    Attempt root;
    AllocatorIncarnation sealAllocator;
    ClearanceDigest selectionDigest, markerApproval;
    std::string operatorId;

    bool operator==(RecordedRestartGrantMarker const&) const = default;
};

struct ReviewedRestartGrantClearance
{
    ReviewedRestartGrant inventory;
    RecordedRestartGrantMarker marker;
    std::uint64_t planSerial;
};

// This is a fresh clearance lease with its own purpose-bound, durable
// one-use approval. The source authenticates the full new review, prior
// marker identity and independently authorized materialization plan.
// Journal reads must verify immutable writer and plan provenance on this
// lease. A format without a durable plan cannot satisfy this operation.
template<class Transport>
concept RestartGrantClearanceTransport = requires(Transport& transport, RestartGrantClearanceRequest const& request,
    ClearanceTransaction const& transaction, std::uint32_t owner, std::span<std::uint32_t const> keys,
    std::string_view sql, std::span<ClearanceParameter const> parameters)
{
    { transport.Open(request.scope) } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.CurrentTransaction() } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.CurrentClearanceOperator(transaction) } noexcept -> std::same_as<std::optional<std::string_view>>;
    { transport.ReadAuthenticatedRestartClearance(transaction, request) }
        -> std::same_as<std::optional<ReviewedRestartGrantClearance>>;
    { transport.ReadLockedRestartMarker(transaction, request.scope, request.root) }
        -> std::same_as<std::optional<RecordedRestartGrantMarker>>;
    { transport.ReadLockedGrantSelection(transaction, request.scope, request.root) }
        -> std::same_as<std::optional<CommittedGrantSelection>>;
    { transport.ReadInventory(transaction, owner, keys) } -> std::same_as<std::optional<WholeInventoryObservation>>;
    { transport.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.Execute(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { transport.Abandon() } noexcept -> std::same_as<void>;
};

// Dormant restart-specific clearance. The existing whole-inventory adapter
// keeps its independent absent and mixed-grant rules.
template<RestartGrantClearanceTransport Transport>
class RestartGrantClearance final
{
public:
    explicit RestartGrantClearance(Transport& transport) noexcept : _transport(transport) {}
    RestartGrantClearance(RestartGrantClearance const&) = delete;
    RestartGrantClearance& operator=(RestartGrantClearance const&) = delete;

    [[nodiscard]] ClearanceStatus Clear(RestartGrantClearanceRequest request) noexcept
    {
        using Status = ClearanceStatus;
        if (std::exchange(_attempted, true) || !request.scope.Valid() || !request.root.generation ||
            !request.root.ordinal || !RestartGrantDetail::Nonzero(request.approval))
            return Status::Refused;

        Completion completion{_transport};
        _transaction = _transport.Open(request.scope);
        if (!_transaction || !_transaction->Valid() ||
            Read(Statement::LockStore, request.scope.installation, request.scope.realm, Format, request.scope.epoch)
                != request.root.generation)
            return Status::Unconfirmed;

        try
        {
            auto review = _transport.ReadAuthenticatedRestartClearance(*_transaction, request);
            RestartGrantMarkerRequest const evidence{request.scope, request.root, request.approval};
            if (!review || !ValidReview(evidence, *review))
                return Status::Unconfirmed;
            _operator = review->inventory.binding.operatorId;

            auto const& original = review->inventory.binding.original;
            ItemWriteEvidence const writes{original.owner, original.ownerIncarnation, original.sessionIncarnation,
                original.ticket, original.stampSession, original.stampRevision, original.items};
            auto readRoot = [&](std::string_view sql, auto const&... tail)
            {
                return Read(sql, request.scope.installation, request.scope.realm,
                    request.root.generation, request.root.ordinal, tail...);
            };
            if (readRoot(ClearanceStatement::LockRoot, writes.ownerGuid, writes.ownerIncarnation,
                    writes.sessionIncarnation, writes.operationTicket, writes.stampSession, writes.stampRevision,
                    writes.items.size()) != 1 ||
                !LockGrantOriginals(readRoot, request.root, writes) ||
                readRoot(ClearanceStatement::CountChildren) != 0)
                return Status::Unconfirmed;

            auto const marker = _transport.ReadLockedRestartMarker(*_transaction, request.scope, request.root);
            if (!Current() || !marker || *marker != review->marker ||
                !RestartGrantDetail::VerifyLockedContents(_transport, *_transaction, evidence, review->inventory,
                    readRoot, [&] { return Current(); },
                    [&](CommittedGrantSelection const& selection) { return selection.planSerial == review->planSerial; }))
                return Status::Unconfirmed;

            ClearanceRequest const apply{request.scope, request.root, writes, {},
                _operator, Resolution::VerifiedRestartRecovered, request.approval};
            if (!ClearanceStatement::RecordAndRelease(apply,
                    [&](std::uint64_t count, std::string_view sql, auto const&... args)
                    {
                        return ExecuteCount(count, sql, args...);
                    }) || !Current() || !_transport.CommitDurably(*_transaction))
                return Status::Unconfirmed;
            completion.committed = true;
            return Status::ClearedDurably;
        }
        catch (...)
        {
            return Status::Unconfirmed;
        }
    }

private:
    struct Completion
    {
        Transport& transport;
        bool committed = false;
        ~Completion()
        {
            if (!committed)
                transport.Abandon();
        }
    };

    [[nodiscard]] static bool ValidReview(RestartGrantMarkerRequest const& request,
        ReviewedRestartGrantClearance const& review) noexcept
    {
        auto const& marker = review.marker;
        return RestartGrantDetail::ValidReview(request, review.inventory) && review.planSerial &&
            marker.scope == request.scope &&
            marker.root == request.root && marker.sealAllocator == review.inventory.sealAllocator &&
            marker.selectionDigest == review.inventory.selectionDigest &&
            RestartGrantDetail::Nonzero(marker.markerApproval) &&
            marker.markerApproval != request.approval && !marker.operatorId.empty() && marker.operatorId.size() <= 128 &&
            marker.operatorId.find('\0') == std::string::npos;
    }

    [[nodiscard]] bool Current() noexcept
    {
        return _transaction && _transport.CurrentTransaction() == _transaction &&
            (_operator.empty() || _transport.CurrentClearanceOperator(*_transaction) == std::string_view(_operator));
    }

    template<class... Args>
    [[nodiscard]] std::optional<std::uint64_t> Read(std::string_view sql, Args const&... args) noexcept
    {
        if (!Current())
            return std::nullopt;
        std::array const parameters{ClearanceParameter(args)...};
        auto const result = _transport.ReadInteger(*_transaction, sql, parameters);
        return Current() ? result : std::nullopt;
    }

    template<class... Args>
    [[nodiscard]] bool ExecuteCount(std::uint64_t expected, std::string_view sql, Args const&... args) noexcept
    {
        if (!Current())
            return false;
        std::array const parameters{ClearanceParameter(args)...};
        return _transport.Execute(*_transaction, sql, parameters) == expected && Current();
    }

    Transport& _transport;
    std::optional<ClearanceTransaction> _transaction;
    std::string _operator;
    bool _attempted = false;
};
}
