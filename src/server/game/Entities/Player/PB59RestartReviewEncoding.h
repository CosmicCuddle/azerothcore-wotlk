#pragma once

#include "PB59RecoveryProofPolicy.h"
#include "PB59WholeInventoryCollector.h"
#include <bit>
#include <type_traits>

namespace PB59::Custody::RecoveryProof
{
struct ReviewIssuer
{
    ClearanceDigest issuer;
    std::uint32_t keyVersion;
};

namespace ReviewEncoding
{
template<std::integral T>
void Append(std::string& output, T value)
{
    auto bits = std::bit_cast<std::make_unsigned_t<T>>(value);
    for (std::size_t byte = 0; byte < sizeof(T); ++byte)
    {
        output.push_back(static_cast<char>(bits & 0xff));
        bits >>= 8;
    }
}

template<std::size_t N>
void Append(std::string& output, std::array<std::uint8_t, N> const& bytes)
{
    output.append(reinterpret_cast<char const*>(bytes.data()), bytes.size());
}

inline void Append(std::string& output, std::string_view value)
{
    Append(output, static_cast<std::uint32_t>(value.size()));
    output += value;
}

template<class T>
void Append(std::string& output, std::optional<T> const& value)
{
    Append(output, static_cast<std::uint8_t>(value.has_value()));
    if (value)
        Append(output, *value);
}

inline void AppendScope(std::string& output, StoreScope const& scope, Attempt const& root)
{
    Append(output, scope.installation);
    Append(output, scope.realm);
    Append(output, scope.epoch);
    Append(output, root.generation);
    Append(output, root.ordinal);
}

inline void AppendItems(std::string& output, std::span<std::uint32_t const> items)
{
    Append(output, static_cast<std::uint32_t>(items.size()));
    for (auto item : items)
        Append(output, item);
}

inline void AppendOriginal(std::string& output, ReviewedItemWrite const& original)
{
    Append(output, original.owner);
    Append(output, original.ownerIncarnation);
    Append(output, original.sessionIncarnation);
    Append(output, original.ticket);
    Append(output, original.stampSession);
    Append(output, original.stampRevision);
    AppendItems(output, original.items);
}

template<class Rows, class Key>
bool AppendRows(std::string& output, Rows& rows, Key key)
{
    std::ranges::sort(rows, {}, key);
    if (std::ranges::adjacent_find(rows, {}, key) != rows.end())
        return false;
    Append(output, static_cast<std::uint32_t>(rows.size()));
    for (auto const& row : rows)
        std::apply([&](auto const&... columns) { (Append(output, columns), ...); }, WholeInventoryDetail::Columns(row));
    return true;
}

inline bool AppendInventory(std::string& output, Recovery::InventoryReadbackRows const& expected)
{
    using namespace Recovery;
    if (expected.links.size() > InventoryCollector::MaximumKeys ||
        expected.instances.size() != expected.links.size() || expected.gifts.size() > expected.links.size())
        return false;
    for (auto const& item : expected.instances)
        if ((item.charges && item.charges->size() > 255) || item.enchantments.size() > 65535 ||
            (item.text && item.text->size() > 512))
            return false;
    auto canonical = expected;
    return AppendRows(output, canonical.links, &InventoryReadbackLink::item) &&
        AppendRows(output, canonical.instances, &InventoryReadbackInstance::guid) &&
        AppendRows(output, canonical.gifts, &InventoryReadbackGift::item);
}
}

// Version 1 fixes the reference policy to complete scans with no external
// references allowed. The signature covers these bytes. The audit digest
// is SHA-256 of these bytes; the opaque approval identifier is a separate
// field. The independent verifier checks the digest and signature.
[[nodiscard]] inline std::optional<std::string> EncodeRestartReview(ApprovalBinding const& approval,
    ReviewedRestartGrant const& review, ReviewIssuer const& issuer)
{
    using namespace ReviewEncoding;
    using RestartGrantDetail::Nonzero;
    bool const marker = approval.purpose == Purpose::RecordRestartMarker;
    auto const& bound = review.binding;
    auto const& original = bound.original;
    if (!approval.Valid() || (!marker && approval.purpose != Purpose::ClearRestart) ||
        marker == approval.marker.has_value() || !Nonzero(issuer.issuer) || !issuer.keyVersion ||
        bound.scope != approval.target.scope || bound.root != approval.target.root ||
        bound.operatorId != approval.operatorId || bound.digest != approval.reviewDigest ||
        bound.recovery || bound.resolution != Resolution::VerifiedRecovered ||
        original.items.size() > MaximumMembers || review.sealedCandidates.size() > MaximumGrantCandidates)
        return std::nullopt;

    std::string bytes = "PB59 authenticated restart review";
    Append(bytes, std::uint32_t(1));
    Append(bytes, static_cast<std::uint8_t>(approval.purpose));
    Append(bytes, issuer.issuer);
    Append(bytes, issuer.keyVersion);
    Append(bytes, approval.approval);
    AppendScope(bytes, bound.scope, bound.root);
    Append(bytes, approval.operatorId);
    AppendOriginal(bytes, original);
    Append(bytes, review.sealAllocator);
    AppendItems(bytes, review.sealedCandidates);
    Append(bytes, review.planSerial);
    Append(bytes, review.selectionDigest);
    if (auto const& prior = approval.marker)
    {
        if (prior->operatorId.empty() || prior->operatorId.size() > 128)
            return std::nullopt;
        AppendScope(bytes, prior->scope, prior->root);
        Append(bytes, prior->sealAllocator);
        Append(bytes, prior->selectionDigest);
        Append(bytes, prior->markerApproval);
        Append(bytes, prior->operatorId);
    }
    if (!AppendInventory(bytes, review.expectedInventory))
        return std::nullopt;
    return bytes;
}
}
