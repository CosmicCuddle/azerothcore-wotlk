// CosmicCuddle - bounded pricing arithmetic for the dormant managed repair.
// No item mutation, money debit, entitlement, or transaction authority.
#pragma once
#include <cmath>
#include <cstdint>
#include <optional>

namespace Acore::ManagedRepairQuotePrice
{
    inline std::optional<std::uint32_t> NativeCopper(std::uint32_t current,std::uint32_t maximum,
        std::uint32_t multiplier,double quality,float discount,float realmRate,std::uint32_t cap)
    {
        if (current>=maximum || !cap || !std::isfinite(quality) || quality<0 ||
            !std::isfinite(discount) || discount<0 || !std::isfinite(realmRate) || realmRate<0)
            return std::nullopt;
        // Preserve native truncation before discount/rate, widen the first
        // multiply to avoid unsigned wrap. Preserve the native float product.
        double const base=std::uint64_t(maximum-current)*multiplier*quality;
        if (!std::isfinite(base) || base>cap) return std::nullopt;
        auto const rounded=static_cast<std::uint32_t>(base);
        float const effective=rounded*discount*realmRate;
        if (!std::isfinite(effective) || double(effective)>cap) return std::nullopt;
        auto const copper=static_cast<std::uint32_t>(effective);
        return copper?copper:1u; // legacy positive damaged-item minimum
    }

    constexpr std::optional<std::uint32_t> NeutralProfileCopper(std::uint32_t nativeCopper,
        std::uint8_t quarters,std::uint32_t cap)
    {
        if (!nativeCopper || quarters<4 || quarters>20 || nativeCopper>cap)
            return std::nullopt;
        auto const scaled=std::uint64_t(nativeCopper)*quarters/4u;
        if (scaled>cap) return std::nullopt;
        return static_cast<std::uint32_t>(scaled);
    }

    constexpr bool Matches(std::uint32_t nativeCopper,std::uint8_t quarters,
        std::uint32_t hookCopper,std::uint32_t frozenCopper,std::uint32_t balance,std::uint32_t cap)
    {
        auto expected=NeutralProfileCopper(nativeCopper,quarters,cap);
        return expected && hookCopper==*expected && frozenCopper==*expected && balance>=*expected;
    }
}
