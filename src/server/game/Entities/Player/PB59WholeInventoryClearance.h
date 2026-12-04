#pragma once

#include "PB59CustodyClearance.h"
#include "PB59InventoryReadbackComparison.h"

namespace PB59::Custody
{
struct ClearanceTransaction
{
    AllocatorIncarnation allocator{};
    std::uint64_t connection = 0;
    std::uint64_t serial = 0;

    bool operator==(ClearanceTransaction const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return connection && serial && std::ranges::any_of(allocator, [](auto byte) { return byte != 0; });
    }
};

struct ReviewedItemWrite
{
    std::uint32_t owner;
    std::uint64_t ownerIncarnation, sessionIncarnation, ticket, stampSession, stampRevision;
    std::vector<std::uint32_t> items;

    bool operator==(ReviewedItemWrite const&) const = default;

    static ReviewedItemWrite Capture(ItemWriteEvidence const& writes)
    {
        return {writes.ownerGuid, writes.ownerIncarnation, writes.sessionIncarnation, writes.operationTicket,
            writes.stampSession, writes.stampRevision, {writes.items.begin(), writes.items.end()}};
    }
};

// An owned copy of the reviewed audit identity, including the original order
// of both durable memberships. It contains no request-buffer views.
struct InventoryReviewBinding
{
    struct Child
    {
        Attempt attempt, root;
        ReviewedItemWrite writes;
        std::uint16_t receiptSlot;
        std::uint64_t receiptSerial, saveSequence;

        bool operator==(Child const&) const = default;
    };

    StoreScope scope;
    Attempt root;
    ReviewedItemWrite original;
    std::optional<Child> recovery;
    std::string operatorId;
    Resolution resolution;
    ClearanceDigest digest;

    bool operator==(InventoryReviewBinding const&) const = default;

    static InventoryReviewBinding Capture(ClearanceRequest const& request)
    {
        InventoryReviewBinding result{request.scope, request.root, ReviewedItemWrite::Capture(request.original),
            {}, std::string(request.operatorId), request.resolution, request.evidenceDigest};
        if (request.recovery)
        {
            auto const& child = *request.recovery;
            auto const& evidence = child.evidence;
            result.recovery.emplace(Child{child.attempt, evidence.root, ReviewedItemWrite::Capture(evidence.writes),
                evidence.receiptSlot, evidence.receiptSerial, evidence.saveSequence});
        }
        return result;
    }
};

enum class GrantDisposition : std::uint8_t { Unresolved, Absent, InInventory };

struct ReviewedGrant
{
    std::uint32_t item;
    GrantDisposition disposition;
};

struct WholeInventoryReview
{
    InventoryReviewBinding binding;
    AllocatorIncarnation allocator;
    Recovery::InventoryReadbackRows expected;
    std::vector<ReviewedGrant> grants;
};

struct WholeInventoryObservation
{
    Recovery::InventoryReadbackRows rows;
    // Durable references for the scanned keys on non-inventory paths, such as mail or auctions.
    std::vector<std::uint32_t> externalReferences;
};

// Each operation must check the key on the same authenticated primary session,
// with exclusive writer admission held through commit. A reconnect, allocator
// restart, truncated read or unclear commit is a failure. Abandon must close
// only the operator attempt without retrying or committing.
//
// ReadAuthenticatedReview loads independently approved evidence bound to the
// actual operator, including the rows and dispositions covered by the digest.
// The comparison reads the sealed grant ledger through the same locked
// transaction. A missing seal refuses clearance even when the review is empty.
//
// ReadInventory collects every owner inventory/bank link, then full link,
// instance and gift rows by exact GUID for the union of owner links and lookup
// keys. It also checks durable references outside inventory for that union.
// Owner predicates, joins or DISTINCT must not hide orphan or foreign rows
// for any lookup key. Only a complete, losslessly decoded snapshot may return.
template<class Transport>
concept WholeInventoryTransport = requires(Transport& transport, StoreScope const& scope,
    ClearanceTransaction const& transaction, InventoryReviewBinding const& binding,
    std::uint32_t owner, std::span<std::uint32_t const> keys, std::string_view sql,
    std::span<ClearanceParameter const> parameters)
{
    { transport.Open(scope) } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.CurrentTransaction() } noexcept -> std::same_as<std::optional<ClearanceTransaction>>;
    { transport.ReadAuthenticatedReview(transaction, binding) } -> std::same_as<std::optional<WholeInventoryReview>>;
    { transport.ReadInventory(transaction, owner, keys) } -> std::same_as<std::optional<WholeInventoryObservation>>;
    { transport.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.Execute(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { transport.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { transport.Abandon() } noexcept -> std::same_as<void>;
};

namespace WholeInventoryDetail
{
inline auto Columns(Recovery::InventoryReadbackLink const& row)
{
    return std::tie(row.owner, row.bag, row.slot, row.item);
}

inline auto Columns(Recovery::InventoryReadbackInstance const& row)
{
    return std::tie(row.guid, row.entry, row.owner, row.creator, row.giftCreator, row.count, row.duration,
        row.charges, row.flags, row.enchantments, row.randomProperty, row.durability, row.playedTime, row.text);
}

inline auto Columns(Recovery::InventoryReadbackGift const& row)
{
    return std::tie(row.item, row.owner, row.entry, row.flags);
}

template<class Rows, class Key>
bool MatchRows(Rows& expected, Rows& observed, Key key)
{
    std::ranges::sort(expected, {}, key);
    std::ranges::sort(observed, {}, key);
    return std::ranges::adjacent_find(expected, {}, key) == expected.end() &&
        std::ranges::equal(expected, observed, [](auto const& want, auto const& actual)
        {
            return Columns(want) == Columns(actual);
        });
}

inline bool ValidInventory(Recovery::InventoryReadbackRows const& rows, std::uint32_t owner)
{
    // Rows are sorted by item key and have no duplicate keys at this point.
    std::set<std::pair<std::uint32_t, std::uint8_t>> slots;
    return std::ranges::equal(rows.links, rows.instances, [&](auto const& link, auto const& instance)
    {
        return link.item && link.item == instance.guid && link.owner == owner && instance.owner == owner &&
            instance.entry.value_or(0) && instance.count && slots.emplace(link.bag, link.slot).second;
    }) && std::ranges::all_of(rows.gifts, [&](auto const& gift)
    {
        return gift.owner == owner &&
            std::ranges::binary_search(rows.links, gift.item, {}, &Recovery::InventoryReadbackLink::item);
    });
}

inline bool VerifyRows(WholeInventoryReview& review, WholeInventoryObservation& observation)
{
    using namespace Recovery;
    auto& expected = review.expected;
    auto& actual = observation.rows;
    if (!observation.externalReferences.empty() ||
        !MatchRows(expected.links, actual.links, &InventoryReadbackLink::item) ||
        !MatchRows(expected.instances, actual.instances, &InventoryReadbackInstance::guid) ||
        !MatchRows(expected.gifts, actual.gifts, &InventoryReadbackGift::item) ||
        !ValidInventory(expected, review.binding.original.owner))
        return false;

    auto present = [&](std::uint32_t item)
    {
        return std::ranges::binary_search(expected.links, item, {}, &InventoryReadbackLink::item);
    };
    return std::ranges::all_of(review.binding.original.items, present) &&
        std::ranges::all_of(review.grants, [&](auto const& grant)
        {
            if (grant.disposition == GrantDisposition::Absent)
                return !present(grant.item);
            return grant.disposition == GrantDisposition::InInventory &&
                review.binding.resolution == Resolution::VerifiedRecovered && present(grant.item);
        });
}
}

// Owns the proof session and exposes only the scoped, one-shot operation.
template<WholeInventoryTransport Transport>
class WholeInventoryClearance final
{
public:
    WholeInventoryClearance(Transport& transport, StoreScope scope) noexcept
        : _session(transport), _clearance(_session, scope) {}

    [[nodiscard]] ClearanceStatus Clear(ClearanceRequest request) noexcept
    {
        return _clearance.Clear(request);
    }

private:
    class Session final
    {
    public:
        explicit Session(Transport& transport) noexcept : _transport(transport) {}

        bool BeginOperatorReconciliation(StoreScope const& scope) noexcept
        {
            _transaction = _transport.Open(scope);
            return _transaction && _transaction->Valid() && Current();
        }

        std::optional<std::uint64_t> ReadInteger(std::string_view sql,
            std::span<ClearanceParameter const> parameters) noexcept
        {
            if (!Current())
                return std::nullopt;
            return _transport.ReadInteger(*_transaction, sql, parameters);
        }

        bool VerifyWholeInventory(ClearanceRequest const& request) noexcept
        {
            if (!Current())
                return false;

            try
            {
                auto const binding = InventoryReviewBinding::Capture(request);
                auto review = _transport.ReadAuthenticatedReview(*_transaction, binding);
                if (!Current() || !review || review->binding != binding || review->allocator != _transaction->allocator)
                    return false;

                auto candidates = ReadCandidates(request.scope, request.root);
                if (!Current() || !candidates)
                    return false;

                std::ranges::sort(review->grants, {}, &ReviewedGrant::item);
                if (!std::ranges::equal(*candidates, review->grants, {}, {}, &ReviewedGrant::item))
                    return false;

                std::set<std::uint32_t> keys(request.original.items.begin(), request.original.items.end());
                for (auto item : *candidates)
                    if (!keys.insert(item).second)
                        return false;

                for (auto const& row : review->expected.links)
                    keys.insert(row.item);

                std::vector<std::uint32_t> lookup(keys.begin(), keys.end());
                auto observation = _transport.ReadInventory(*_transaction, request.original.ownerGuid, lookup);
                _verified = Current() && observation && WholeInventoryDetail::VerifyRows(*review, *observation);
                return _verified;
            }
            catch (...)
            {
                return false;
            }
        }

        std::optional<std::uint64_t> Execute(std::string_view sql,
            std::span<ClearanceParameter const> parameters) noexcept
        {
            if (!_verified || !Current())
                return std::nullopt;
            return _transport.Execute(*_transaction, sql, parameters);
        }

        bool CommitDurably() noexcept
        {
            if (!_verified || !Current())
                return false;
            _verified = false;
            return _transport.CommitDurably(*_transaction);
        }

        void Abandon() noexcept
        {
            _verified = false;
            _transaction.reset();
            _transport.Abandon();
        }

    private:
        [[nodiscard]] std::optional<std::vector<std::uint32_t>> ReadCandidates(StoreScope const& scope, Attempt root)
        {
            auto read = [&](std::string_view sql, auto const&... tail)
            {
                std::array const parameters{ClearanceParameter(scope.installation), ClearanceParameter(scope.realm),
                    ClearanceParameter(root.generation), ClearanceParameter(root.ordinal), ClearanceParameter(tail)...};
                return ReadInteger(sql, parameters);
            };
            auto const count = read(GrantStatement::LockSet, _transaction->allocator);
            if (!count || *count > MaximumGrantCandidates || read(GrantStatement::CountCandidates) != *count)
                return std::nullopt;

            std::vector<std::uint32_t> candidates;
            candidates.reserve(*count);
            std::uint32_t previous = 0;
            for (std::size_t position = 0; position < *count; ++position)
            {
                auto const item = read(GrantStatement::LockCandidateAt, position);
                if (!item || *item <= previous || *item > std::numeric_limits<std::uint32_t>::max())
                    return std::nullopt;

                previous = static_cast<std::uint32_t>(*item);
                candidates.push_back(previous);
            }
            return candidates;
        }

        [[nodiscard]] bool Current() const noexcept
        {
            return _transaction && _transport.CurrentTransaction() == _transaction;
        }

        Transport& _transport;
        std::optional<ClearanceTransaction> _transaction;
        bool _verified = false;
    };

    Session _session;
    OperatorClearance<Session> _clearance;
};
}
