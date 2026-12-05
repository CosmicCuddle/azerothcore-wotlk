#pragma once

#include "PB59ProtectedGrantWriter.h"
#include <bit>
#include <openssl/sha.h>
#include <type_traits>

namespace PB59::Custody
{
inline constexpr std::uint32_t LegacyGrantJournalFormat = 1;
inline constexpr std::uint32_t GrantJournalFormat = 2;
inline constexpr std::size_t GrantJournalMaximumPayload = 8192;
using GrantJournalDigest = std::array<std::uint8_t, 32>;

struct LockedGrantJournal
{
    struct Member
    {
        std::uint32_t item;
        std::string payload;
    };
    StoreScope scope;
    Attempt root;
    AllocatorIncarnation sealAllocator{};
    GrantJournalDigest digest{};
    std::vector<Member> members;
    std::uint32_t format = 0;
    std::uint64_t planSerial = 0;
};

namespace GrantJournalStatement
{
    inline constexpr std::string_view InsertSet =
        "INSERT INTO pb59_custody_grant_write_set (installation_id, realm_id, generation, ordinal, "
        "restore_epoch, allocator_incarnation, selection_digest, format_version, selected_count, plan_serial) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view InsertMember =
        "INSERT INTO pb59_custody_grant_write_member (installation_id, realm_id, generation, ordinal, "
        "`position`, item_guid, payload) VALUES (?, ?, ?, ?, ?, ?, ?)";
    inline constexpr std::string_view VerifyStoredSet =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_set "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? "
        "AND CAST(restore_epoch AS BINARY) = ? AND CAST(allocator_incarnation AS BINARY) = ? "
        "AND CAST(selection_digest AS BINARY) = ? AND format_version = ? AND selected_count = ? AND plan_serial = ?)";
    inline constexpr std::string_view CountStoredMembers =
        "SELECT COUNT(*) FROM (SELECT `position` FROM pb59_custody_grant_write_member "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? LIMIT ?) AS members";
    inline constexpr std::string_view VerifyStoredMember =
        "SELECT EXISTS (SELECT 1 FROM pb59_custody_grant_write_member "
        "WHERE installation_id = ? AND realm_id = ? AND generation = ? AND ordinal = ? "
        "AND `position` = ? AND item_guid = ? AND CAST(payload AS BINARY) = ?)";
}

namespace GrantJournalCodec
{
// Both formats use the same item payload: little-endian fixed-width integers
// and 16-bit byte lengths for the three non-null strings.
template<std::integral T>
void Append(std::string& bytes, T value)
{
    auto bits = static_cast<std::uint64_t>(std::bit_cast<std::make_unsigned_t<T>>(value));
    for (std::size_t index = 0; index < sizeof(T); ++index)
    {
        bytes.push_back(static_cast<char>(bits & 0xff));
        bits >>= 8;
    }
}

inline void AppendText(std::string& bytes, std::string_view value)
{
    Append(bytes, static_cast<std::uint16_t>(value.size()));
    bytes += value;
}

template<std::integral T>
bool Read(std::string_view& bytes, T& value) noexcept
{
    if (bytes.size() < sizeof(T))
        return false;
    std::uint64_t bits = 0;
    for (std::size_t index = 0; index < sizeof(T); ++index)
        bits |= std::uint64_t(static_cast<unsigned char>(bytes[index])) << (index * 8);
    value = std::bit_cast<T>(static_cast<std::make_unsigned_t<T>>(bits));
    bytes.remove_prefix(sizeof(T));
    return true;
}

inline bool ReadText(std::string_view& bytes, std::string& value)
{
    std::uint16_t length = 0;
    if (!Read(bytes, length) || length > bytes.size())
        return false;
    value = bytes.substr(0, length);
    bytes.remove_prefix(length);
    return true;
}

inline bool Valid(GrantStorageRow const& row) noexcept
{
    constexpr auto overhead = 9 * sizeof(std::uint32_t) + sizeof(std::uint8_t) + 5 * sizeof(std::uint16_t);
    return row.owner && row.item && row.entry && row.bag != row.item && row.duration >= 0 &&
        !row.charges.empty() && row.charges.size() <= 255 && row.text.size() <= 512 &&
        !row.enchantments.empty() && row.enchantments.size() <= GrantJournalMaximumPayload - overhead &&
        row.charges.size() + row.enchantments.size() + row.text.size() <= GrantJournalMaximumPayload - overhead;
}

[[nodiscard]] inline std::optional<std::string> Encode(GrantStorageRow const& row)
{
    if (!Valid(row))
        return std::nullopt;
    std::string bytes;
    Append(bytes, row.owner);
    Append(bytes, row.bag);
    Append(bytes, row.slot);
    Append(bytes, row.item);
    Append(bytes, row.entry);
    Append(bytes, row.creator);
    Append(bytes, row.giftCreator);
    Append(bytes, row.flags);
    Append(bytes, row.playedTime);
    Append(bytes, row.duration);
    Append(bytes, row.randomProperty);
    Append(bytes, row.durability);
    AppendText(bytes, row.charges);
    AppendText(bytes, row.enchantments);
    AppendText(bytes, row.text);
    return bytes;
}

[[nodiscard]] inline std::optional<GrantStorageRow> Decode(std::string_view bytes)
{
    GrantStorageRow row;
    if (bytes.size() > GrantJournalMaximumPayload ||
        !Read(bytes, row.owner) || !Read(bytes, row.bag) || !Read(bytes, row.slot) ||
        !Read(bytes, row.item) || !Read(bytes, row.entry) || !Read(bytes, row.creator) ||
        !Read(bytes, row.giftCreator) ||
        !Read(bytes, row.flags) || !Read(bytes, row.playedTime) || !Read(bytes, row.duration) ||
        !Read(bytes, row.randomProperty) || !Read(bytes, row.durability) || !ReadText(bytes, row.charges) ||
        !ReadText(bytes, row.enchantments) || !ReadText(bytes, row.text) || !bytes.empty() || !Valid(row))
        return std::nullopt;
    return row;
}

[[nodiscard]] inline std::optional<GrantJournalDigest> Digest(StoreScope const& scope, Attempt root,
    AllocatorIncarnation const& allocator, std::span<LockedGrantJournal::Member const> members,
    std::uint32_t format, std::uint64_t planSerial)
{
    if (!scope.Valid() || !root.generation || !root.ordinal || members.empty() ||
        members.size() > MaximumGrantCandidates || std::ranges::none_of(allocator, [](auto byte) { return byte != 0; }) ||
        (format != LegacyGrantJournalFormat && format != GrantJournalFormat) ||
        (format == GrantJournalFormat) != (planSerial != 0))
        return std::nullopt;

    std::string bytes = "PB59 selected grant journal";
    Append(bytes, format);
    Append(bytes, scope.installation);
    Append(bytes, scope.realm);
    bytes.append(reinterpret_cast<char const*>(scope.epoch.data()), scope.epoch.size());
    Append(bytes, root.generation);
    Append(bytes, root.ordinal);
    bytes.append(reinterpret_cast<char const*>(allocator.data()), allocator.size());
    if (format == GrantJournalFormat)
        Append(bytes, planSerial);
    Append(bytes, static_cast<std::uint32_t>(members.size()));
    std::uint32_t previous = 0;
    for (auto const& member : members)
    {
        if (member.item <= previous || member.payload.empty() || member.payload.size() > GrantJournalMaximumPayload)
            return std::nullopt;
        previous = member.item;
        Append(bytes, member.item);
        AppendText(bytes, member.payload);
    }
    GrantJournalDigest digest{};
    static_assert(GrantJournalDigest{}.size() == SHA256_DIGEST_LENGTH);
    if (!SHA256(reinterpret_cast<unsigned char const*>(bytes.data()), bytes.size(), digest.data()))
        return std::nullopt;
    return digest;
}
}
}
