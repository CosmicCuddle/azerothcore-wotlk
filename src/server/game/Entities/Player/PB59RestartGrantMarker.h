#pragma once

#include "PB59WholeInventoryClearance.h"

namespace PB59::Custody
{
struct RestartGrantMarkerRequest
{
    StoreScope scope;
    Attempt root;
    ClearanceDigest approval;
};

struct ReviewedRestartGrant
{
    InventoryReviewBinding binding;
    AllocatorIncarnation sealAllocator;
    std::vector<std::uint32_t> sealedCandidates;
    ClearanceDigest selectionDigest;
    Recovery::InventoryReadbackRows expectedInventory;
    std::uint64_t planSerial = 0;
};

struct CommittedGrantSelection
{
    StoreScope scope;
    Attempt root;
    AllocatorIncarnation sealAllocator;
    ClearanceDigest digest;
    Recovery::InventoryReadbackRows rows;
    std::uint64_t planSerial = 0;
};

enum class RestartGrantMarkerStatus { Refused, Unconfirmed, RecordedDurably };

namespace RestartGrantMarkerStatement
{
    inline constexpr std::string_view IsRecorded =
        "SELECT EXISTS (SELECT ordinal FROM pb59_custody_restart_marker WHERE installation_id = ? AND realm_id = ? "
        "AND generation = ? AND ordinal = ? LIMIT 1 FOR UPDATE)";
    inline constexpr std::string_view Insert =
        "INSERT INTO pb59_custody_restart_marker (installation_id, realm_id, generation, ordinal, restore_epoch, "
        "seal_allocator, selection_digest, review_digest, operator_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)";
}

// The provider attests and exclusively owns one primary transaction. It loads
// approval from an authenticated source and consumes its one-use authority
// independently of marker commit. The approval is bound to this lease.
// The selection read locks and decodes the complete committed journal,
// checks its canonical digest, and pins the same scope, receipt and plan.
// The source attests the dedicated INSERT-only materialization principal
// and its exclusive journal write authority through the physical lease.
// The existing whole-inventory collector contract applies to ReadInventory.
// CurrentTransaction and CurrentRecoveryOperator reflect continuity of the
// physical lease, principal and authority. Calls consume bindings in place.
// Abandon closes this lease without retry or an implicit commit.
template<class Transport>
concept RestartGrantMarkerTransport = requires(Transport& transport, RestartGrantMarkerRequest const& request,
    ClearanceTransaction const& transaction, std::uint32_t owner, std::span<std::uint32_t const> keys,
    std::string_view sql, std::span<ClearanceParameter const> parameters)
{
    { transport.Open(request.scope) } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.CurrentTransaction() } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.CurrentRecoveryOperator(transaction) } noexcept -> std::same_as<std::optional<std::string_view>>;
    { transport.ReadAuthenticatedRestartReview(transaction, request) }
        -> std::same_as<std::optional<ReviewedRestartGrant>>;
    { transport.ReadLockedGrantSelection(transaction, request.scope, request.root) }
        -> std::same_as<std::optional<CommittedGrantSelection>>;
    { transport.ReadInventory(transaction, owner, keys) } -> std::same_as<std::optional<WholeInventoryObservation>>;
    { transport.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.Execute(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { transport.Abandon() } noexcept -> std::same_as<void>;
};

namespace RestartGrantDetail
{
template<class Bytes>
[[nodiscard]] inline bool Nonzero(Bytes const& bytes) noexcept
{
    return std::ranges::any_of(bytes, [](auto byte) { return byte != 0; });
}

[[nodiscard]] inline bool ValidReview(RestartGrantMarkerRequest const& request,
    ReviewedRestartGrant const& review) noexcept
{
    auto const& binding = review.binding;
    auto const& original = binding.original;
    ItemWriteEvidence const writes{original.owner, original.ownerIncarnation, original.sessionIncarnation,
        original.ticket, original.stampSession, original.stampRevision, original.items};
    return binding.scope == request.scope && binding.root == request.root && binding.digest == request.approval &&
        binding.resolution == Resolution::VerifiedRecovered && !binding.recovery && writes.Valid() &&
        !binding.operatorId.empty() && binding.operatorId.size() <= 128 &&
        binding.operatorId.find('\0') == std::string::npos && Nonzero(review.sealAllocator) &&
        !review.sealedCandidates.empty() && review.sealedCandidates.size() <= MaximumGrantCandidates &&
        Nonzero(review.selectionDigest) && review.planSerial;
}

[[nodiscard]] inline bool VerifySelection(RestartGrantMarkerRequest const& request,
    ReviewedRestartGrant const& review, CommittedGrantSelection& selection,
    std::span<std::uint32_t const> candidates)
{
    using namespace Recovery;
    auto& rows = selection.rows;
    if (selection.scope != request.scope || selection.root != request.root ||
        selection.sealAllocator != review.sealAllocator || selection.digest != review.selectionDigest ||
        selection.planSerial != review.planSerial ||
        rows.links.empty() || rows.links.size() > candidates.size() || rows.instances.size() != rows.links.size() ||
        !rows.gifts.empty())
        return false;

    std::ranges::sort(rows.links, {}, &InventoryReadbackLink::item);
    std::ranges::sort(rows.instances, {}, &InventoryReadbackInstance::guid);
    return std::ranges::adjacent_find(rows.links, {}, &InventoryReadbackLink::item) == rows.links.end() &&
        std::ranges::includes(candidates, rows.links, {}, {}, &InventoryReadbackLink::item) &&
        WholeInventoryDetail::ValidInventory(rows, review.binding.original.owner) &&
        std::ranges::all_of(rows.instances, [](auto const& item) { return item.count == 1; });
}

template<class ReadInventory>
[[nodiscard]] bool VerifyInventory(ReviewedRestartGrant& review, CommittedGrantSelection const& selection,
    std::span<std::uint32_t const> candidates, ReadInventory const& readInventory)
{
    using namespace Recovery;
    auto const& original = review.binding.original;
    std::set<std::uint32_t> keys(original.items.begin(), original.items.end());
    for (auto item : candidates)
        if (!keys.insert(item).second)
            return false;
    for (auto const& row : review.expectedInventory.links)
        keys.insert(row.item);
    std::vector<std::uint32_t> lookup(keys.begin(), keys.end());

    WholeInventoryReview inventory{review.binding, review.sealAllocator, std::move(review.expectedInventory), {}};
    for (auto const& row : selection.rows.links)
        inventory.grants.push_back({row.item, GrantDisposition::InInventory});

    auto observed = readInventory(original.owner, lookup);
    if (!observed || !WholeInventoryDetail::VerifyRows(inventory, *observed))
        return false;

    // VerifyRows has compared every owner row and sorted them by key.
    // Require the independently recorded selected rows byte for byte.
    auto const& rows = observed->rows;
    for (auto const& selected : selection.rows.links)
    {
        auto const link = std::ranges::lower_bound(rows.links, selected.item, {}, &InventoryReadbackLink::item);
        if (link == rows.links.end() ||
            WholeInventoryDetail::Columns(*link) != WholeInventoryDetail::Columns(selected))
            return false;
    }
    for (auto const& selected : selection.rows.instances)
    {
        auto const instance = std::ranges::lower_bound(rows.instances, selected.guid, {},
            &InventoryReadbackInstance::guid);
        if (instance == rows.instances.end() ||
            WholeInventoryDetail::Columns(*instance) != WholeInventoryDetail::Columns(selected) ||
            std::ranges::binary_search(rows.gifts, selected.guid, {}, &InventoryReadbackGift::item))
            return false;
    }
    for (auto item : candidates)
        if (!std::ranges::binary_search(selection.rows.links, item, {}, &InventoryReadbackLink::item) &&
            std::ranges::binary_search(rows.links, item, {}, &InventoryReadbackLink::item))
            return false;
    return true;
}

template<class Transport, class ReadRoot, class Current>
[[nodiscard]] bool VerifyLockedContents(Transport& transport, ClearanceTransaction const& transaction,
    RestartGrantMarkerRequest const& request, ReviewedRestartGrant& review, ReadRoot const& readRoot,
    Current const& current)
{
    auto const seal = ReadSealedGrantItems(readRoot, review.sealAllocator);
    if (!seal || !std::ranges::equal(seal->Items(), review.sealedCandidates) || !current())
        return false;

    auto selection = transport.ReadLockedGrantSelection(transaction, request.scope, request.root);
    if (!current() || !selection || !VerifySelection(request, review, *selection, seal->Items()))
        return false;

    for (auto const& item : selection->rows.links)
    {
        std::array const parameters{ClearanceParameter(request.scope.installation),
            ClearanceParameter(request.scope.realm), ClearanceParameter(item.item)};
        if (!current() || transport.ReadInteger(transaction, GrantStatement::IsActiveOriginal, parameters) != 0)
            return false;
    }

    auto readInventory = [&](std::uint32_t owner, std::span<std::uint32_t const> keys)
        -> std::optional<WholeInventoryObservation>
    {
        if (!current())
            return std::nullopt;
        auto result = transport.ReadInventory(transaction, owner, keys);
        return current() ? std::move(result) : std::nullopt;
    };
    return VerifyInventory(review, *selection, seal->Items(), readInventory) && current();
}

}

// Records immutable audit evidence. Only a subsequent separately verified
// clearance transaction can release any of the original custody keys.
template<RestartGrantMarkerTransport Transport>
class RestartGrantMarker final
{
public:
    explicit RestartGrantMarker(Transport& transport) noexcept : _transport(transport) {}
    RestartGrantMarker(RestartGrantMarker const&) = delete;
    RestartGrantMarker& operator=(RestartGrantMarker const&) = delete;

    [[nodiscard]] RestartGrantMarkerStatus Record(RestartGrantMarkerRequest request) noexcept
    {
        using Status = RestartGrantMarkerStatus;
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
            auto review = _transport.ReadAuthenticatedRestartReview(*_transaction, request);
            if (!review || !RestartGrantDetail::ValidReview(request, *review))
                return Status::Unconfirmed;
            _operator = review->binding.operatorId;
            auto const& original = review->binding.original;
            ItemWriteEvidence const writes{original.owner, original.ownerIncarnation, original.sessionIncarnation,
                original.ticket, original.stampSession, original.stampRevision, original.items};

            auto readRoot = [&](std::string_view sql, auto const&... tail)
            {
                return Read(sql, request.scope.installation, request.scope.realm,
                    request.root.generation, request.root.ordinal, tail...);
            };
            if (!LockGrantOriginals(readRoot, request.root, writes) ||
                readRoot(ClearanceStatement::CountChildren) != 0 ||
                readRoot(RestartGrantMarkerStatement::IsRecorded) != 0)
                return Status::Unconfirmed;

            if (!RestartGrantDetail::VerifyLockedContents(_transport, *_transaction, request, *review, readRoot,
                    [&] { return Current(); }) ||
                !InsertMarker(request, *review) || !_transport.CommitDurably(*_transaction))
                return Status::Unconfirmed;
            completion.recorded = true;
            return Status::RecordedDurably;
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
        bool recorded = false;

        ~Completion()
        {
            if (!recorded)
                transport.Abandon();
        }
    };

    [[nodiscard]] bool Current() noexcept
    {
        return _transaction && _transport.CurrentTransaction() == _transaction &&
            (_operator.empty() ||
                _transport.CurrentRecoveryOperator(*_transaction) == std::string_view(_operator));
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

    [[nodiscard]] bool InsertMarker(RestartGrantMarkerRequest const& request,
        ReviewedRestartGrant const& review) noexcept
    {
        std::array const parameters{ClearanceParameter(request.scope.installation),
            ClearanceParameter(request.scope.realm),
            ClearanceParameter(request.root.generation), ClearanceParameter(request.root.ordinal),
            ClearanceParameter(request.scope.epoch), ClearanceParameter(review.sealAllocator),
            ClearanceParameter(review.selectionDigest), ClearanceParameter(request.approval),
            ClearanceParameter(std::string_view(_operator))};
        return Current() && _transport.Execute(*_transaction, RestartGrantMarkerStatement::Insert, parameters) == 1 &&
            Current();
    }

    Transport& _transport;
    std::optional<ClearanceTransaction> _transaction;
    std::string _operator;
    bool _attempted = false;
};
}
