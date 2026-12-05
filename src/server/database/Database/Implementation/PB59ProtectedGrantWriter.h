#pragma once

#include "PB59DurableInventoryWriter.h"
#include "PB59SealedGrantRead.h"
#include <string>

class Item;
class Player;

namespace PB59::Custody
{
enum class GrantActorKind { Unknown, Human, Altbot, RandomBot };

struct GrantActorIdentity
{
    std::uint32_t owner = 0;
    std::uint64_t ownerIncarnation = 0, sessionIncarnation = 0, ticket = 0, stampSession = 0, stampRevision = 0;

    bool operator==(GrantActorIdentity const&) const = default;

    [[nodiscard]] static GrantActorIdentity From(ItemWriteEvidence const& evidence) noexcept
    {
        return {evidence.ownerGuid, evidence.ownerIncarnation, evidence.sessionIncarnation, evidence.operationTicket,
            evidence.stampSession, evidence.stampRevision};
    }
};

struct GrantMaterializationRequest
{
    StoreScope scope;
    Attempt root;
    AllocatorIncarnation allocator{};
    ItemWriteEvidence original;
};

struct GrantMaterializationAuthority
{
    StoreScope scope;
    Attempt root;
    AllocatorIncarnation allocator{};
    GrantActorIdentity actor;
    GrantActorKind kind = GrantActorKind::Unknown;
    std::uint64_t planSerial = 0;

    bool operator==(GrantMaterializationAuthority const&) const = default;
};

struct DetachedGrantPlan
{
    std::uint64_t serial = 0;
    std::vector<std::uint32_t> items;
};

struct GrantStorageRow
{
    std::uint32_t owner = 0, bag = 0, item = 0, entry = 0;
    std::uint16_t position = 0;
    std::uint8_t slot = 0;
    std::uint32_t creator = 0, giftCreator = 0, flags = 0, playedTime = 0;
    std::int32_t duration = 0;
    std::int16_t randomProperty = 0;
    std::uint16_t durability = 0;
    std::string charges, enchantments, text;

    bool operator==(GrantStorageRow const&) const = default;
};

enum class GrantMaterializationStatus { Refused, Unconfirmed, Committed };

class GrantCreationPermit;
class GrantSavePermit;
class GrantPublishPermit;
class MySqlGrantTransaction;

// The session owns the detached Item objects and the exact destination/save
// plan across all calls. Its identity, ledger attestation, serialized owner
// lifetime and exclusion of nonparticipating writers must remain current.
// Authority carries the immutable admission stamp. The native session must
// account for its own expected revisions and refuse unrelated state changes.
// InspectDetachedGrants verifies exact objects, absence of durable item
// conflicts, destinations and affected originals without callbacks or writes.
// StageGrantSave revalidates the destination while the item remains detached.
// CheckStagedGrant revalidates every staged row after all creation callbacks.
// PublishGrant is the first step allowed to link the object and apply effects.
// CurrentGrantOwner independently verifies the retained serialized owner and
// plan after the physical transaction has closed.
// RetainGrantCustody uses the session's retained plan even if the native
// owner has vanished. It relinquishes neither original nor attached objects.
template<class Session>
concept ProtectedGrantSession = requires(Session& session, StoreScope const& scope,
    InventoryWriterTransaction const& transaction, std::string_view sql, std::span<Parameter const> parameters,
    std::uint64_t plan, std::size_t position, std::uint32_t item, GrantCreationPermit& creation,
    GrantSavePermit& save, GrantPublishPermit& publish, GrantStorageRow const& staged)
{
    { session.OpenGrantMaterialization(scope) } noexcept -> std::same_as<std::optional<InventoryWriterTransaction>>;
    { session.CurrentInventoryWrite() } noexcept -> std::same_as<std::optional<InventoryWriterTransaction>>;
    { session.CurrentGrantAuthority(transaction) } noexcept
        -> std::same_as<std::optional<GrantMaterializationAuthority>>;
    { session.ReadInteger(transaction, sql, parameters) } noexcept -> std::same_as<std::optional<std::uint64_t>>;
    { session.InspectDetachedGrants(transaction, plan) } noexcept -> std::same_as<std::optional<DetachedGrantPlan>>;
    { session.NotifyGrantCreation(transaction, plan, position, item, creation) } noexcept -> std::same_as<bool>;
    { session.StageGrantSave(transaction, plan, position, item, save) } noexcept -> std::same_as<bool>;
    { session.CheckStagedGrant(transaction, plan, position, staged) } noexcept -> std::same_as<bool>;
    { session.CommitDurably(transaction) } noexcept -> std::same_as<bool>;
    { session.CurrentGrantOwner(plan) } noexcept -> std::same_as<std::optional<GrantMaterializationAuthority>>;
    { session.PublishGrant(plan, position, item, publish) } noexcept -> std::same_as<bool>;
    { session.RetainGrantCustody(plan) } noexcept -> std::same_as<void>;
    { session.Abandon() } noexcept -> std::same_as<void>;
};

// Borrowed only during the synchronous native creation call. Only the
// exact claimed pair and its current owner authority can spend this permit.
class GrantCreationPermit final
{
public:
    GrantCreationPermit(GrantCreationPermit const&) = delete;
    GrantCreationPermit& operator=(GrantCreationPermit const&) = delete;

private:
    friend class ::Item;
    template<ProtectedGrantSession>
    friend class ProtectedGrantWriter;

    using Verify = bool(*)(void const*) noexcept;
    GrantCreationPermit(GrantActorIdentity actor, std::uint32_t item, void const* context, Verify verify) noexcept
        : _actor(actor), _item(item), _context(context), _verify(verify) {}

    [[nodiscard]] bool Current() const noexcept { return _verify(_context); }

    [[nodiscard]] bool Consume(std::uint32_t item, std::uint32_t owner, std::uint64_t ownerIncarnation,
        std::uint64_t sessionIncarnation) noexcept
    {
        if (_consumed || _item != item || _actor.owner != owner || _actor.ownerIncarnation != ownerIncarnation ||
            _actor.sessionIncarnation != sessionIncarnation || !Current())
            return false;
        _consumed = true;
        return true;
    }

    GrantActorIdentity _actor;
    std::uint32_t _item;
    void const* _context;
    Verify _verify;
    bool _consumed = false;
};

// The physical writer spends this permit on the rows for an exact detached
// item and records the successfully staged values for post-commit handoff.
class GrantSavePermit final
{
public:
    GrantSavePermit(GrantSavePermit const&) = delete;
    GrantSavePermit& operator=(GrantSavePermit const&) = delete;

private:
    friend class MySqlGrantTransaction;
    template<ProtectedGrantSession>
    friend class ProtectedGrantWriter;

    using Verify = bool(*)(void const*) noexcept;
    GrantSavePermit(InventoryWriterTransaction const& transaction, std::uint32_t owner, std::uint32_t item,
        void const* context, Verify verify) noexcept
        : _transaction(transaction), _owner(owner), _item(item), _context(context), _verify(verify) {}

    [[nodiscard]] bool Consume(InventoryWriterTransaction const& transaction, std::uint32_t owner,
        std::uint32_t item) noexcept
    {
        if (_consumed || transaction != _transaction || owner != _owner || item != _item || !_verify(_context))
            return false;
        _consumed = true;
        return true;
    }

    InventoryWriterTransaction const _transaction;
    std::uint32_t const _owner;
    std::uint32_t const _item;
    void const* const _context;
    Verify const _verify;
    bool _consumed = false;
    std::optional<GrantStorageRow> _staged;
};

class GrantPublishPermit final
{
public:
    GrantPublishPermit(GrantPublishPermit const&) = delete;
    GrantPublishPermit& operator=(GrantPublishPermit const&) = delete;

private:
    friend class ::Player;
    template<ProtectedGrantSession>
    friend class ProtectedGrantWriter;

    using Verify = bool(*)(void const*) noexcept;
    GrantPublishPermit(GrantActorIdentity actor, GrantStorageRow const& row, void const* context,
        Verify verify) noexcept : _actor(actor), _row(row), _context(context), _verify(verify) {}

    [[nodiscard]] bool Consume(GrantStorageRow const& row, std::uint64_t ownerIncarnation,
        std::uint64_t sessionIncarnation, std::uint64_t ticket) noexcept
    {
        if (_consumed || row != _row || ownerIncarnation != _actor.ownerIncarnation ||
            sessionIncarnation != _actor.sessionIncarnation || ticket != _actor.ticket || !_verify(_context))
            return false;
        _consumed = true;
        return true;
    }

    GrantActorIdentity const _actor;
    GrantStorageRow const& _row;
    void const* const _context;
    Verify const _verify;
    bool _consumed = false;
};

// No admission result escapes the transaction. Every selected GUID is
// checked and consumed before the first creation callback. A failure after
// that boundary keeps the native plan in custody and withholds success.
template<ProtectedGrantSession Session>
class ProtectedGrantWriter final
{
public:
    explicit ProtectedGrantWriter(Session& session) noexcept : _session(session) {}
    ProtectedGrantWriter(ProtectedGrantWriter const&) = delete;
    ProtectedGrantWriter& operator=(ProtectedGrantWriter const&) = delete;

    [[nodiscard]] GrantMaterializationStatus Run(GrantMaterializationRequest request, GrantSealReceipt receipt) noexcept
    {
        if (std::exchange(_attempted, true) || !request.scope.Valid() ||
            !request.root.generation || !request.root.ordinal || !request.original.Valid())
            return GrantMaterializationStatus::Refused;

        std::array<std::uint32_t, MaximumMembers> originals{};
        std::ranges::copy(request.original.items, originals.begin());
        request.original.items = std::span(originals).first(request.original.items.size());

        Completion completion{_session};
        _transaction = _session.OpenGrantMaterialization(request.scope);
        if (!_transaction || !_transaction->Valid() || _transaction->generation != request.root.generation ||
            _session.CurrentInventoryWrite() != _transaction)
            return GrantMaterializationStatus::Refused;

        _authority = _session.CurrentGrantAuthority(*_transaction);
        if (!_authority || !_authority->planSerial ||
            *_authority != GrantMaterializationAuthority{request.scope, request.root, request.allocator,
                GrantActorIdentity::From(request.original), GrantActorKind::RandomBot, _authority->planSerial} ||
            Read(InventoryWriterStatement::LockGeneration, request.scope.installation, request.scope.realm,
                Format, request.scope.epoch) != request.root.generation)
            return GrantMaterializationStatus::Refused;

        auto readRoot = [&](std::string_view sql, auto const&... tail)
        {
            return Read(sql, request.scope.installation, request.scope.realm,
                request.root.generation, request.root.ordinal, tail...);
        };
        if (!LockGrantOriginals(readRoot, request.root, request.original))
            return GrantMaterializationStatus::Refused;

        auto const sealed = ReadSealedGrantItems(readRoot, request.allocator);
        if (!sealed || !receipt.MatchesSealedItems(sealed->Items()) || !Current())
            return GrantMaterializationStatus::Refused;

        auto const serial = _authority->planSerial;
        auto const plan = _session.InspectDetachedGrants(*_transaction, serial);
        if (!Current() || !plan || plan->serial != serial || plan->items.empty() ||
            plan->items.size() > sealed->count)
            return GrantMaterializationStatus::Refused;

        for (auto item : plan->items)
            if (Read(GrantStatement::IsActiveOriginal, request.scope.installation, request.scope.realm, item) != 0 ||
                !receipt.Claim(request.scope, request.root, request.allocator, request.original, item))
                return GrantMaterializationStatus::Refused;

        if (!Current())
            return GrantMaterializationStatus::Refused;

        std::vector<GrantStorageRow> staged;
        try
        {
            staged.reserve(plan->items.size());
        }
        catch (...)
        {
            return GrantMaterializationStatus::Refused;
        }

        completion.startedPlan = serial;
        for (std::size_t position = 0; position < plan->items.size(); ++position)
        {
            auto const item = plan->items[position];
            auto const verify = [](void const* writer) noexcept
            {
                return static_cast<ProtectedGrantWriter const*>(writer)->Current();
            };
            GrantCreationPermit creation(_authority->actor, item, this, verify);
            if (!_session.NotifyGrantCreation(*_transaction, serial, position, item, creation) ||
                !creation._consumed || !Current())
                return GrantMaterializationStatus::Unconfirmed;

            GrantSavePermit save(*_transaction, _authority->actor.owner, item, this, verify);
            if (!_session.StageGrantSave(*_transaction, serial, position, item, save) ||
                !save._staged || !Current())
                return GrantMaterializationStatus::Unconfirmed;
            staged.push_back(std::move(*save._staged));
        }

        // A later creation callback may have changed an earlier detached item.
        for (std::size_t position = 0; position < staged.size(); ++position)
            if (!_session.CheckStagedGrant(*_transaction, serial, position, staged[position]) || !Current())
                return GrantMaterializationStatus::Unconfirmed;

        if (!_session.CommitDurably(*_transaction))
            return GrantMaterializationStatus::Unconfirmed;

        for (std::size_t position = 0; position < staged.size(); ++position)
        {
            if (!CurrentForPublication())
                return GrantMaterializationStatus::Unconfirmed;
            GrantPublishPermit permit(_authority->actor, staged[position], this, [](void const* writer) noexcept
            {
                return static_cast<ProtectedGrantWriter const*>(writer)->CurrentForPublication();
            });
            if (!_session.PublishGrant(serial, position, staged[position].item, permit) || !permit._consumed ||
                !CurrentForPublication())
                return GrantMaterializationStatus::Unconfirmed;
        }

        completion.finished = true;
        return GrantMaterializationStatus::Committed;
    }

private:
    struct Completion
    {
        Session& session;
        std::uint64_t startedPlan = 0;
        bool finished = false;

        ~Completion()
        {
            if (finished)
                return;
            if (startedPlan)
                session.RetainGrantCustody(startedPlan);
            session.Abandon();
        }
    };

    [[nodiscard]] bool Current() const noexcept
    {
        return _transaction && _authority && _session.CurrentInventoryWrite() == _transaction &&
            _session.CurrentGrantAuthority(*_transaction) == _authority;
    }

    [[nodiscard]] bool CurrentForPublication() const noexcept
    {
        return _authority && !_session.CurrentInventoryWrite() &&
            _session.CurrentGrantOwner(_authority->planSerial) == _authority;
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

    Session& _session;
    std::optional<InventoryWriterTransaction> _transaction;
    std::optional<GrantMaterializationAuthority> _authority;
    bool _attempted = false;
};
}
