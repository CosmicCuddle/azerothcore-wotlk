// CosmicCuddle: exact read-only prerequisite input adapter for quest 108744.
// Shared finite read/encode implementation, moved from Individual Progression.
// Does not certify acquisition, native route revision, ownership or eligibility.
// Reviewed source: Coordination #61 7878646689; character schema as pinned.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace Acore::AltProgressionTrustedSave
{
    // Durable history cursor captured at the original native accept boundary.
    // No sequence is allocated or authority granted by this read.
    struct NokhorRetryCursor
    {
        std::uint64_t domain=0,generation=0,count=0,lastSequence=0,lastTerminal=0;
        std::uint32_t guid=0,account=0;
    };
}

namespace IndividualProgressionNokhorRouteRead
{
    using U32=std::uint32_t;
    using U64=std::uint64_t;
    inline constexpr std::array<U32,8> Quests{8743,108743,108744,108745,108746,108747,108850,108855};
    // Narrow administrative exclusion for the representative route only.
    // Protected writer mode is latched at startup; do not infer that
    // switching it off suspends/revokes previously commissioned evidence.
    // No mutation, certification or authority change is performed here.
    constexpr bool BlocksAdministrativeQuestMutation(bool protectedMode,U32 quest)
    {
        if (!protectedMode) return false;
        for (auto routeQuest:Quests)
            if (routeQuest==quest) return true;
        return false;
    }
    inline constexpr std::array<char const*,14> ObjectiveColumns{
        "status","explored","timer","mobcount1","mobcount2","mobcount3","mobcount4",
        "itemcount1","itemcount2","itemcount3","itemcount4","itemcount5","itemcount6","playercount"};
    struct QuestState
    {
        // 0 absent, 1 inactive reward, 2 active reward.
        U32 reward=0;
        // Absence is distinct from an existing row with zero counters.
        std::optional<std::array<U32,ObjectiveColumns.size()>> objective;
    };
    struct Preimage
    {
        U32 guid=0,account=0;
        U64 generation=0;
        std::array<QuestState,Quests.size()> quests{};
    };
    inline bool Valid(Preimage const& p)
    {
        if (!p.guid || !p.account || !p.generation) return false;
        for (auto const& q:p.quests)
        {
            if (q.reward>2) return false;
            if (!q.objective) continue;
            auto const& o=*q.objective;
            if (o[0]>255 || o[1]>255) return false;
            for (std::size_t i=3;i<o.size();++i)
                if (o[i]>65535) return false;
        }
        return true;
    }
    // Exact persisted pre-accept record, not proof of how prerequisites
    // were earned or how the native quest was accepted.
    inline bool ReadyForFreshAcceptance(Preimage const& p)
    {
        if (!Valid(p)) return false;
        // The original gong (8743) is a separate route. The alternative
        // gong (108743) requires either war effort reward (108850/108855)
        // in the reviewed IP aq_gate_quest.sql. Missing recorded evidence
        // cannot support a fresh candidate. This is not acquisition proof.
        bool const gong = p.quests[0].reward==2 ||
            (p.quests[1].reward==2 && (p.quests[6].reward==2 || p.quests[7].reward==2));
        return gong &&
            p.quests[2].reward==0 && !p.quests[2].objective &&
            p.quests[3].reward==2 && p.quests[4].reward==2 && p.quests[5].reward==2;
    }
    inline std::optional<std::string> Encode(Preimage const& p)
    {
        if (!ReadyForFreshAcceptance(p)) return std::nullopt;
        std::string out="IPNKR1";
        auto field=[&](U64 value){out+='|';out+=std::to_string(value);};
        field(p.guid);field(p.account);field(p.generation);
        for (auto const& q:p.quests)
        {
            field(q.reward);field(q.objective?1:0);
            if (q.objective)
                for (auto v:*q.objective) field(v);
        }
        return out;
    }
    inline std::string Owner(U32 guid,U32 account,U64 generation)
    {
        auto const g=std::to_string(guid),a=std::to_string(account),n=std::to_string(generation);
        return "EXISTS (SELECT 1 FROM characters WHERE guid="+g+" AND account="+a+
            " AND deleteDate IS NULL) AND EXISTS (SELECT 1 FROM ip_alt_trust_generation WHERE generation="+n+
            " AND character_guid="+g+" AND account_id="+a+" AND state=1)";
    }
    inline std::string Select(U32 guid,U32 account,U64 generation)
    {
        if (!guid || !account || !generation) return {};
        auto const g=std::to_string(guid);
        std::string sql="WITH route AS (";
        for (std::size_t i=0;i<Quests.size();++i)
            sql+=(i?" UNION ALL SELECT ":"SELECT ")+std::to_string(Quests[i])+(i?"":" AS quest");
        sql+=") SELECT r.quest,w.active,o.guid";
        for (auto column:ObjectiveColumns) sql+=",o."+std::string(column);
        return sql+" FROM route r LEFT JOIN character_queststatus_rewarded w ON w.guid="+g+
            " AND w.quest=r.quest LEFT JOIN character_queststatus o ON o.guid="+g+
            " AND o.quest=r.quest WHERE "+Owner(guid,account,generation)+" ORDER BY r.quest";
    }
    template<class Query> std::optional<Preimage> Capture(Query&& query,U32 guid,U32 account,U64 generation)
    {
        if (!guid || !account || !generation) return std::nullopt;
        auto rows=query(Select(guid,account,generation));
        if (!rows || rows->GetFieldCount()!=3+ObjectiveColumns.size() ||
            rows->GetRowCount()!=Quests.size()) return std::nullopt;
        Preimage p{guid,account,generation,{}};
        for (std::size_t i=0;i<Quests.size();++i)
        {
            auto* f=rows->Fetch();
            if (!f || f[0].IsNull() || f[0].template Get<U32>()!=Quests[i]) return std::nullopt;
            auto& q=p.quests[i];
            if (!f[1].IsNull())
            {
                auto active=f[1].template Get<U32>();
                if (active>1) return std::nullopt;
                q.reward=active+1;
            }
            if (!f[2].IsNull())
            {
                if (f[2].template Get<U32>()!=guid) return std::nullopt;
                q.objective.emplace();
                for (std::size_t j=0;j<ObjectiveColumns.size();++j)
                {
                    if (f[3+j].IsNull()) return std::nullopt;
                    (*q.objective)[j]=f[3+j].template Get<U32>();
                }
            }
            else
                for (std::size_t j=0;j<ObjectiveColumns.size();++j)
                    if (!f[3+j].IsNull()) return std::nullopt;
            if (rows->NextRow()!=(i+1<Quests.size())) return std::nullopt;
        }
        return Valid(p)?std::optional<Preimage>{p}:std::nullopt;
    }
    // Raw active commission inputs captured before native acceptance.
    // The IPB1 decoder and native provenance checks remain separate;
    // this is not an authorized allocation or an authority decision.
    // Raw original server-side quest-giver identity. Source template and
    // zone are reviewed; a matching runtime DB spawn alone does not attest
    // installed-world integrity or absence of administrative intervention.
    struct GiverBinding
    {
        U64 runtimeGuid=0,spawn=0;
        U32 entry=0,originalEntry=0,dataEntry=0,map=0,zone=0,phase=0,spawnMask=0;
        bool dbData=false,summoned=false;
        bool operator==(GiverBinding const& o) const
        {
            return runtimeGuid==o.runtimeGuid && spawn==o.spawn && entry==o.entry &&
                originalEntry==o.originalEntry && dataEntry==o.dataEntry &&
                map==o.map && zone==o.zone && phase==o.phase && spawnMask==o.spawnMask &&
                dbData==o.dbData && summoned==o.summoned;
        }
    };
    inline bool ValidGiver(GiverBinding const& g)
    {
        return g.runtimeGuid && g.spawn && g.entry==15693 && g.originalEntry==15693 &&
            g.dataEntry==15693 && g.map==1 && g.zone==1377 && g.phase && g.spawnMask==1 &&
            g.dbData && !g.summoned;
    }
    struct PreAccept
    {
        U64 domain=0,realmRevision=0,accountRevision=0,characterRevision=0;
        U64 generationRevision=0,commissionedAt=0,epoch=0;
        U32 policy=0,baselineVersion=0;
        std::string baseline,commissionAudit;
        Preimage route;
        std::optional<Acore::AltProgressionTrustedSave::NokhorRetryCursor> retryCursor;
        std::optional<GiverBinding> giver;
        U64 acceptedAt=0;
    };
    template<class Query> std::optional<PreAccept> CapturePreAccept(
        Query&& query,U32 guid,U32 account,U64 epoch)
    {
        if (!guid || !account || !epoch) return std::nullopt;
        auto const g=std::to_string(guid),a=std::to_string(account);
        auto rows=query("SELECT r.allocation_domain,r.revision,ac.revision,ch.revision,"
            "gen.generation,gen.revision,gen.commissioned_at,gen.policy_version,gen.baseline_version,"
            "gen.baseline,gen.commission_audit FROM characters c"
            " JOIN ip_alt_trust_scope r ON r.scope_kind=0 AND r.scope_id=1 AND r.account_id=0"
            " AND r.state=1 AND r.allocation_domain>0"
            " JOIN ip_alt_trust_scope ac ON ac.scope_kind=1 AND ac.scope_id=c.account AND ac.account_id=c.account AND ac.state=1"
            " JOIN ip_alt_trust_scope ch ON ch.scope_kind=2 AND ch.scope_id=c.guid AND ch.account_id=c.account AND ch.state=1"
            " JOIN ip_alt_trust_generation gen ON gen.character_guid=c.guid AND gen.account_id=c.account"
            " AND gen.scope_kind=2 AND gen.state=1 AND gen.suspended_at IS NULL AND gen.suspend_audit IS NULL"
            " AND gen.closed_at IS NULL AND gen.close_audit IS NULL"
            " WHERE c.guid="+g+" AND c.account="+a+" AND c.deleteDate IS NULL"
            " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=c.guid)");
        if (!rows || rows->GetRowCount()!=1 || rows->GetFieldCount()!=11) return std::nullopt;
        auto* f=rows->Fetch();
        if (!f) return std::nullopt;
        for (unsigned i=0;i<11;++i) if (f[i].IsNull()) return std::nullopt;
        PreAccept out;
        out.domain=f[0].template Get<U64>();
        out.realmRevision=f[1].template Get<U64>();
        out.accountRevision=f[2].template Get<U64>();
        out.characterRevision=f[3].template Get<U64>();
        auto generation=f[4].template Get<U64>();
        out.generationRevision=f[5].template Get<U64>();
        out.commissionedAt=f[6].template Get<U64>();
        out.policy=f[7].template Get<U32>();
        out.baselineVersion=f[8].template Get<U32>();
        out.baseline=f[9].template Get<std::string>();
        out.commissionAudit=f[10].template Get<std::string>();
        if (!out.domain || !out.realmRevision || !out.accountRevision || !out.characterRevision ||
            !generation || !out.generationRevision || !out.commissionedAt || !out.policy ||
            !out.baselineVersion || out.baseline.empty() || out.baseline.size()>2048 ||
            out.commissionAudit.empty() || out.commissionAudit.size()>128)
            return std::nullopt;
        auto route=Capture(query,guid,account,generation);
        if (!route || !ReadyForFreshAcceptance(*route)) return std::nullopt;
        out.epoch=epoch;
        out.route=std::move(*route);
        return out;
    }

    // Recheck the captured persisted inputs without a replacement snapshot.
    // A caller still needs the reviewed owner/generation/gate, live/world
    // route and canonical proof checks under the protected write boundary.
    inline std::optional<std::string> Exact(Preimage const& p)
    {
        if (!Valid(p)) return std::nullopt;
        auto sql=Owner(p.guid,p.account,p.generation);
        for (std::size_t i=0;i<Quests.size();++i)
        {
            auto const& q=p.quests[i];
            auto where="guid="+std::to_string(p.guid)+" AND quest="+std::to_string(Quests[i]);
            if (q.reward)
                sql+=" AND EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE "+where+
                    " AND active="+std::to_string(q.reward-1)+")";
            else
                sql+=" AND NOT EXISTS (SELECT 1 FROM character_queststatus_rewarded WHERE "+where+")";
            if (q.objective)
            {
                auto exact=where;
                for (std::size_t j=0;j<ObjectiveColumns.size();++j)
                    exact+=" AND "+std::string(ObjectiveColumns[j])+"="+std::to_string((*q.objective)[j]);
                sql+=" AND EXISTS (SELECT 1 FROM character_queststatus WHERE "+exact+")";
            }
            else
                sql+=" AND NOT EXISTS (SELECT 1 FROM character_queststatus WHERE "+where+")";
        }
        return sql;
    }
}
