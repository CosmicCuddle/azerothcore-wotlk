// CosmicCuddle: read-side interpretation of the reviewed IPB1 clean baseline.
// This is historical commission data, never an earned authority grant.
#pragma once
#include "IndividualProgressionReceiptPolicy.h"
#include <optional>

namespace IndividualProgressionForwardBaseline
{
    using U8=std::uint8_t;
    using U32=std::uint32_t;
    constexpr std::array<U32,22> TrackedRewards{
        66001,66002,66003,66004,66005,66006,66007,66008,66009,
        66010,66011,66012,66013,66014,66015,66016,66017,66018,
        8743,108743,108744,10259};
    struct Baseline
    {
        U32 guid=0,account=0,money=0;
        U8 race=0,playerClass=0,level=0;
        std::array<U8,TrackedRewards.size()> rewards{};
        std::string receipt;
    };
    // Matches DEV-01's Commission::Encode version 1 exactly. No repair,
    // normalization, unknown version, receipt inference or trailing bytes.
    // Stored baseline is immutable: compare owner, not current money/level/
    // rewards, which can legitimately change after commissioning.
    inline std::optional<Baseline> Decode(std::string_view bytes,U32 version,U32 guid,U32 account)
    {
        constexpr std::size_t fixed=4+12+3+TrackedRewards.size()+2+1;
        if (version!=1 || !guid || !account || bytes.size()<fixed+1 ||
            bytes.size()>fixed+128 || bytes.substr(0,4)!="IPB1") return std::nullopt;
        std::size_t pos=4;
        auto get=[&](unsigned n)
        {
            U32 value=0;
            for (;n;--n) value=(value<<8)|static_cast<unsigned char>(bytes[pos++]);
            return value;
        };
        Baseline b;
        b.guid=get(4); b.account=get(4); b.money=get(4);
        b.race=static_cast<U8>(get(1)); b.playerClass=static_cast<U8>(get(1)); b.level=static_cast<U8>(get(1));
        if (b.guid!=guid || b.account!=account || !b.race || !b.playerClass || !b.level) return std::nullopt;
        for (auto& reward:b.rewards)
        {
            reward=static_cast<U8>(get(1));
            if (reward>2) return std::nullopt;
        }
        auto size=get(2);
        if (!size || size>128 || bytes.size()!=pos+size+1 || bytes.back()!=0) return std::nullopt;
        b.receipt=std::string(bytes.substr(pos,size));
        if (!IndividualProgressionReceiptPolicy::DecodeRaw(b.receipt,true)) return std::nullopt;
        return b;
    }
    // A tracked quest already rewarded (even inactive) is not a clean
    // first-time acquisition candidate under this narrow route. The actual
    // fresh server-validated acquisition, active generation and mutation
    // exclusion still need independent positive proof. Unknown quest denies.
    inline bool NoPriorTrackedReward(Baseline const& b,U32 quest)
    {
        for (std::size_t i=18;i<TrackedRewards.size();++i)
            if (TrackedRewards[i]==quest) return b.rewards[i]==0;
        return false;
    }
}
