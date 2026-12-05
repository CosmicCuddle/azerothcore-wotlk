#pragma once

#include "PB59MySqlCustodyConnection.h"
#include "PB59GrantJournalCodec.h"
#include <string>

namespace PB59::Custody
{
// Owns the dedicated writer connection and verifies its actual session before
// locking evidence and before commit. Both inserts name the approved Characters
// schema. The provider attests the endpoint, exact grants, schema/triggers,
// durability and exclusion of nonparticipating writers.
class MySqlGrantTransaction final
{
public:
    using Connection = MySqlCustodyConnection::Connection;

    explicit MySqlGrantTransaction(Connection connection) noexcept : _connection(std::move(connection)) {}
    MySqlGrantTransaction(MySqlGrantTransaction const&) = delete;
    MySqlGrantTransaction& operator=(MySqlGrantTransaction const&) = delete;

    [[nodiscard]] bool Begin(InventoryWriterTransaction const& transaction,
        MySqlCustodySessionSettings settings) noexcept
    {
        if (!_connection.Begin(transaction.Valid() && settings.Valid() ? transaction.connection : 0))
            return false;
        if (!settings.Verify(_connection))
        {
            Abandon();
            return false;
        }

        _transaction = transaction;
        _settings = std::move(settings);
        return true;
    }

    [[nodiscard]] std::optional<InventoryWriterTransaction> CurrentInventoryWrite() const noexcept
    {
        if (!_connection.Current())
            return std::nullopt;
        return _transaction;
    }

    [[nodiscard]] std::optional<std::uint64_t> ReadInteger(InventoryWriterTransaction const& transaction,
        std::string_view sql, std::span<Parameter const> parameters) noexcept
    {
        constexpr std::array allowed{InventoryWriterStatement::LockGeneration,
            GrantStatement::LockRoot, GrantStatement::CountOriginals, GrantStatement::CountActiveOriginals,
            GrantStatement::LockOriginalAt, GrantStatement::LockSet, GrantStatement::CountCandidates,
            GrantStatement::LockCandidateAt, GrantStatement::IsActiveOriginal};
        if (CurrentInventoryWrite() != transaction || std::ranges::find(allowed, sql) == allowed.end())
            return FailRead();

        return _connection.Read(sql, parameters);
    }

    // No REPLACE and no upsert. A collision on the instance GUID or on the
    // inventory owner/bag/slot causes the entire transaction to be discarded.
    [[nodiscard]] bool InsertGrant(InventoryWriterTransaction const& transaction, GrantSavePermit& permit,
        GrantStorageRow const& row) noexcept
    {
        if (CurrentInventoryWrite() != transaction || _journalStaged || _selected.size() == MaximumGrantCandidates ||
            (_journalAuthority && *_journalAuthority != permit._authority) ||
            !permit.Consume(transaction, row.owner, row.item))
            return FailWrite();

        try
        {
            auto payload = GrantJournalCodec::Encode(row);
            if (!payload)
                return FailWrite();
            std::string const prefix = "INSERT INTO `" + _settings.charactersSchema + "`.";
            auto instance = InstanceBindings(row);
            auto link = MySqlCustodyConnection::Bind(row.owner, row.bag, row.slot, row.item);
            if (!_connection.Insert(prefix + "item_instance "
                    "(itemEntry, owner_guid, creatorGuid, giftCreatorGuid, count, duration, charges, flags, "
                    "enchantments, randomPropertyId, durability, playedTime, text, guid) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", instance) ||
                !_connection.Insert(prefix + "character_inventory (guid, bag, slot, item) VALUES (?, ?, ?, ?)", link))
                return FailWrite();
            _selected.push_back({row.item, std::move(*payload)});
            _journalAuthority = permit._authority;
            return true;
        }
        catch (...)
        {
            return FailWrite();
        }
    }

    [[nodiscard]] bool StageSelectedGrantJournal(InventoryWriterTransaction const& transaction,
        GrantMaterializationAuthority const& authority, std::span<std::uint32_t const> selected) noexcept
    {
        if (CurrentInventoryWrite() != transaction || _journalStaged || _journalAuthority != authority ||
            authority.root.generation != transaction.generation ||
            selected.size() != _selected.size() ||
            !std::ranges::equal(selected, _selected, {}, {}, &LockedGrantJournal::Member::item))
            return FailWrite();

        try
        {
            std::ranges::sort(_selected, {}, &LockedGrantJournal::Member::item);
            auto const& scope = authority.scope;
            auto const& root = authority.root;
            auto const digest = GrantJournalCodec::Digest(scope, root, authority.allocator, _selected,
                GrantJournalFormat, authority.planSerial);
            if (!digest)
                return FailWrite();
            auto const count = static_cast<std::uint32_t>(_selected.size());
            auto set = MySqlCustodyConnection::Bind(scope.installation, scope.realm, root.generation, root.ordinal,
                scope.epoch, authority.allocator, *digest, GrantJournalFormat, count, authority.planSerial);
            if (!_connection.Insert(GrantJournalStatement::InsertSet, set))
                return FailWrite();
            for (std::uint32_t index = 0; index < count; ++index)
            {
                auto member = JournalMemberBindings(scope, root, index, _selected[index]);
                if (!_connection.Insert(GrantJournalStatement::InsertMember, member))
                    return FailWrite();
            }

            // These reads see our staged rows. A mismatch aborts both the
            // journal and inventory writes before the transaction can commit.
            auto const limit = count + 1;
            auto memberCount = MySqlCustodyConnection::Bind(scope.installation, scope.realm, root.generation,
                root.ordinal, limit);
            if (_connection.ReadBound(GrantJournalStatement::VerifyStoredSet, set) != 1 ||
                _connection.ReadBound(GrantJournalStatement::CountStoredMembers, memberCount) != count)
                return FailWrite();

            auto const schema = "`" + _settings.charactersSchema + "`.";
            for (std::uint32_t index = 0; index < count; ++index)
            {
                auto const& member = _selected[index];
                auto bindings = JournalMemberBindings(scope, root, index, member);
                if (_connection.ReadBound(GrantJournalStatement::VerifyStoredMember, bindings) != 1)
                    return FailWrite();
                auto const row = GrantJournalCodec::Decode(member.payload);
                if (!row || !VerifyStoredGrant(schema, *row))
                    return FailWrite();
            }
            _journalStaged = true;
            return true;
        }
        catch (...)
        {
            return FailWrite();
        }
    }

    [[nodiscard]] bool CommitDurably(InventoryWriterTransaction const& transaction) noexcept
    {
        if (_journalStaged && CurrentInventoryWrite() == transaction && _settings.Verify(_connection))
            return _connection.Commit();
        Abandon();
        return false;
    }

    void Abandon() noexcept { _connection.Close(); }

private:
    [[nodiscard]] static auto JournalMemberBindings(StoreScope const& scope, Attempt const& root,
        std::uint32_t const& position, LockedGrantJournal::Member const& member) noexcept
        -> std::array<MYSQL_BIND, 7>
    {
        auto const key = MySqlCustodyConnection::Bind(scope.installation, scope.realm,
            root.generation, root.ordinal, position, member.item);
        std::array<MYSQL_BIND, 7> bindings{};
        std::ranges::copy(key, bindings.begin());
        bindings.back() = MySqlCustodyConnection::Bytes(member.payload.data(), member.payload.size());
        return bindings;
    }

    [[nodiscard]] static auto InstanceBindings(GrantStorageRow const& row) noexcept
        -> std::array<MYSQL_BIND, 14>
    {
        static constexpr std::uint32_t singleItem = 1;
        std::string_view const charges = row.charges, enchantments = row.enchantments, itemText = row.text;
        return MySqlCustodyConnection::Bind(row.entry, row.owner, row.creator, row.giftCreator, singleItem,
            row.duration, charges, row.flags, enchantments, row.randomProperty,
            row.durability, row.playedTime, itemText, row.item);
    }

    [[nodiscard]] bool VerifyStoredGrant(std::string const& schema, GrantStorageRow const& row)
    {
        auto instance = InstanceBindings(row);
        instance[6] = MySqlCustodyConnection::Bytes(row.charges.data(), row.charges.size());
        instance[8] = MySqlCustodyConnection::Bytes(row.enchantments.data(), row.enchantments.size());
        instance[12] = MySqlCustodyConnection::Bytes(row.text.data(), row.text.size());
        if (_connection.ReadBound("SELECT EXISTS (SELECT 1 FROM " + schema + "item_instance "
                "WHERE itemEntry = ? AND owner_guid = ? AND creatorGuid = ? AND giftCreatorGuid = ? AND count = ? "
                "AND duration = ? AND CAST(charges AS BINARY) = ? AND flags = ? AND CAST(enchantments AS BINARY) = ? "
                "AND randomPropertyId = ? AND durability = ? AND playedTime = ? AND CAST(text AS BINARY) = ? "
                "AND guid = ?)", instance) != 1)
            return false;

        auto link = MySqlCustodyConnection::Bind(row.owner, row.bag, row.slot, row.item);
        return _connection.ReadBound("SELECT EXISTS (SELECT 1 FROM " + schema + "character_inventory "
            "WHERE guid = ? AND bag = ? AND slot = ? AND item = ?)", link) == 1;
    }

    [[nodiscard]] bool FailWrite() noexcept
    {
        _connection.Invalidate();
        return false;
    }

    [[nodiscard]] std::nullopt_t FailRead() noexcept
    {
        _connection.Invalidate();
        return std::nullopt;
    }

    MySqlCustodyConnection _connection;
    InventoryWriterTransaction _transaction;
    MySqlCustodySessionSettings _settings;
    std::vector<LockedGrantJournal::Member> _selected;
    std::optional<GrantMaterializationAuthority> _journalAuthority;
    bool _journalStaged = false;
};
}
