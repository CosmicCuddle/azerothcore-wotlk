#pragma once

#include "PB59CustodyWriter.h"
#include <vector>

namespace PB59::Custody
{
struct InventoryWriterTransaction
{
    std::array<std::uint8_t, 16> incarnation{};
    std::uint64_t connection = 0;
    std::uint64_t sequence = 0;
    std::uint64_t generation = 0;

    bool operator==(InventoryWriterTransaction const&) const = default;

    [[nodiscard]] bool Valid() const noexcept
    {
        return connection && sequence && generation &&
            std::ranges::any_of(incarnation, [](auto byte) { return byte != 0; });
    }
};

struct InventoryWriteFootprint
{
    std::vector<std::uint32_t> owners;
    std::vector<std::uint32_t> items;
};

enum class InventoryWriteStatus { Refused, OwnerHeld, OriginalHeld, CandidateHeld, Unconfirmed, Committed };

namespace InventoryWriterStatement
{
    // Ordinary writers can share this lock. The marker writer, grant seal
    // and operator clearance take an exclusive lock on the same store row.
    inline constexpr std::string_view LockGeneration =
        "SELECT last_generation FROM pb59_custody_store WHERE installation_id = ? AND realm_id = ? "
        "AND format_version = ? AND restore_epoch = ? FOR SHARE NOWAIT";
    inline constexpr std::string_view OwnerHeld =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_active_owner WHERE installation_id = ? AND realm_id = ? "
        "AND owner_guid = ? LIMIT 1 FOR SHARE NOWAIT) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt WHERE installation_id = ? AND realm_id = ? "
        "AND owner_guid = ? AND kind = 1 AND cleared_at IS NULL LIMIT 1 FOR SHARE NOWAIT)";
    inline constexpr std::string_view OriginalHeld =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_active_item WHERE installation_id = ? AND realm_id = ? "
        "AND item_guid = ? LIMIT 1 FOR SHARE NOWAIT) "
        "OR EXISTS (SELECT 1 FROM pb59_custody_attempt AS r INNER JOIN pb59_custody_member AS m "
        "ON m.installation_id = r.installation_id AND m.realm_id = r.realm_id AND m.generation = r.generation "
        "AND m.ordinal = r.ordinal WHERE r.installation_id = ? AND r.realm_id = ? AND m.item_guid = ? "
        "AND r.kind = 1 AND r.cleared_at IS NULL LIMIT 1 FOR SHARE NOWAIT)";
    inline constexpr std::string_view CandidateHeld =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_attempt AS r INNER JOIN pb59_custody_grant_candidate AS g "
        "ON g.installation_id = r.installation_id AND g.realm_id = r.realm_id AND g.generation = r.generation "
        "AND g.ordinal = r.ordinal WHERE r.installation_id = ? AND r.realm_id = ? AND g.item_guid = ? "
        "AND r.kind = 1 AND r.cleared_at IS NULL LIMIT 1 FOR SHARE NOWAIT)";
}

// OpenInventoryWrite attests the scope, authoritative primary, inventory and
// ledger schema, and exclusion of nonparticipating writers. All operations
// must check the supplied identity on that one active transaction and never
// reconnect. The incarnation and sequence together must never be reused.
//
// Mutation owns the exact write intent. InspectFootprint derives and locks the
// complete before-and-after owner/item footprint for that intent, including
// offline owners, containers, displaced slots and implicit deletes. An
// unreadable owner or incomplete footprint returns nullopt. An empty item
// set is valid only when that read proves there is no affected instance GUID.
//
// StageInventoryWrite may execute only that mutation within that footprint
// and transaction. It must keep the checked predicates true through commit.
// Native adapters publish no effects or acknowledgements before durable
// commit. Abandon closes the attempted transaction without retry or commit.
template<class Session>
concept InventoryWriterSession = requires(Session& session, StoreScope const& scope,
    InventoryWriterTransaction const& transaction, typename Session::Mutation const& mutation,
    InventoryWriteFootprint const& footprint, std::string_view sql, std::span<Parameter const> parameters)
{
    { session.OpenInventoryWrite(scope) } noexcept -> std::same_as<std::optional<InventoryWriterTransaction>>;
    { session.CurrentInventoryWrite() } noexcept -> std::same_as<std::optional<InventoryWriterTransaction>>;
    { session.InspectFootprint(transaction, mutation) } noexcept
        -> std::same_as<std::optional<InventoryWriteFootprint>>;
    { session.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.StageInventoryWrite(transaction, mutation, footprint) } noexcept -> std::same_as<bool>;
    { session.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { session.Abandon() } noexcept -> std::same_as<void>;
};

// Dormant one-shot adapter. Durable absence never escapes as a reusable
// admission result. Existing runtime quarantine and owner/lifetime gates
// must stay held independently through the native operation.
template<InventoryWriterSession Session>
class DurableInventoryWriter final
{
public:
    DurableInventoryWriter(Session& session, StoreScope scope) noexcept : _session(session), _scope(scope) {}
    DurableInventoryWriter(DurableInventoryWriter const&) = delete;
    DurableInventoryWriter& operator=(DurableInventoryWriter const&) = delete;

    [[nodiscard]] InventoryWriteStatus Run(typename Session::Mutation mutation) noexcept
    {
        if (std::exchange(_attempted, true) || !_scope.Valid())
            return InventoryWriteStatus::Refused;

        // Every exit after opening the transaction must roll back or observe
        // a verified durable commit, including unknown acknowledgements.
        Completion completion{_session};
        _transaction = _session.OpenInventoryWrite(_scope);
        if (!_transaction || !_transaction->Valid() ||
            Read(InventoryWriterStatement::LockGeneration, _scope.installation, _scope.realm, Format, _scope.epoch)
                != _transaction->generation)
            return InventoryWriteStatus::Refused;

        auto footprint = _session.InspectFootprint(*_transaction, mutation);
        if (!Current() || !footprint || footprint->owners.empty() ||
            !Canonicalize(footprint->owners) || !Canonicalize(footprint->items))
            return InventoryWriteStatus::Refused;

        auto const held = CheckCustody(*footprint);
        if (held || !Current())
            return held.value_or(InventoryWriteStatus::Refused);

        if (!_session.StageInventoryWrite(*_transaction, mutation, *footprint) || !Current() ||
            !_session.CommitDurably(*_transaction))
            return InventoryWriteStatus::Unconfirmed;

        completion.committed = true;
        return InventoryWriteStatus::Committed;
    }

private:
    struct Completion
    {
        Session& session;
        bool committed = false;

        ~Completion()
        {
            if (!committed)
                session.Abandon();
        }
    };

    [[nodiscard]] bool Current() const noexcept
    {
        return _transaction && _session.CurrentInventoryWrite() == _transaction;
    }

    [[nodiscard]] static bool Canonicalize(std::vector<std::uint32_t>& keys) noexcept
    {
        std::ranges::sort(keys);
        if (!keys.empty() && !keys.front())
            return false;

        keys.erase(std::ranges::unique(keys).begin(), keys.end());
        return true;
    }

    template<class... Args>
    [[nodiscard]] std::optional<std::uint64_t> Read(std::string_view sql, Args const&... args) noexcept
    {
        if (!Current())
            return std::nullopt;

        std::array const parameters{Parameter(args)...};
        auto result = _session.ReadInteger(*_transaction, sql, parameters);
        if (!Current())
            return std::nullopt;
        return result;
    }

    [[nodiscard]] static std::optional<InventoryWriteStatus> Blocked(
        std::optional<std::uint64_t> result, InventoryWriteStatus reason) noexcept
    {
        if (!result || *result > 1)
            return InventoryWriteStatus::Refused;
        if (*result)
            return reason;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<InventoryWriteStatus> CheckCustody(InventoryWriteFootprint const& footprint) noexcept
    {
        using namespace InventoryWriterStatement;
        for (auto owner : footprint.owners)
            if (auto held = Blocked(Read(OwnerHeld, _scope.installation, _scope.realm, owner,
                    _scope.installation, _scope.realm, owner), InventoryWriteStatus::OwnerHeld))
                return held;

        for (auto item : footprint.items)
        {
            if (auto held = Blocked(Read(OriginalHeld, _scope.installation, _scope.realm, item,
                    _scope.installation, _scope.realm, item), InventoryWriteStatus::OriginalHeld))
                return held;
            if (auto held = Blocked(Read(CandidateHeld, _scope.installation, _scope.realm, item),
                    InventoryWriteStatus::CandidateHeld))
                return held;
        }
        return std::nullopt;
    }

    Session& _session;
    StoreScope const _scope;
    std::optional<InventoryWriterTransaction> _transaction;
    bool _attempted = false;
};
}
