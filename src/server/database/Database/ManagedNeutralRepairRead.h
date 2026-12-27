// CosmicCuddle - fixed read-only profile observation for the first managed repair.
// No owner, schema, historical-completeness, entitlement or payment authority.
#pragma once
#include "FrozenRepairQuoteFixtureSql.h"

namespace Acore::CharacterWriteOrdering
{
    class ManagedNeutralRepairRead
    {
    public:
        struct Expected
        {
            uint32 guid=0,account=0;
            uint64 activatedAt=0;
            uint32 schema=0,handler=0,classificationRevision=0;
            uint32 xpMultiplierBits=0,itemRewardAmount=0;
            std::array<uint8,7> quarters{};
            std::vector<FrozenRepairOverride> overrides;
        };

        // The owning module must still verify exact owner context, stable
        // schema and complete original run/Soul history independently.
        // Missing optional tables, malformed values and failed queries
        // refuse. Never infer entitlement or neutral history from absence.
        // No SQL string, table name or caller-chosen exemption accepted.
        [[nodiscard]] static bool Matches(Expected const& e)
        {
            if (!Valid(e)) return false;
            auto const sql=Build(e);
            // Exact fixed SELECT plus validated numbers and ASCII reasons.
            // Only this typed reader is exempt from the publication stamp;
            // synchronous outstanding accounting remains in the pool.
            auto row=CharacterDatabase.QueryRawInternal(sql,true);
            return row && row->GetRowCount()==1 && row->GetFieldCount()==1 &&
                !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint64>()==1;
        }

    private:
        static bool Valid(Expected const& e)
        {
            if (!e.guid || !e.account || !e.activatedAt || !e.handler ||
                e.overrides.size()>128 || ((e.classificationRevision==0)!=e.overrides.empty()) ||
                e.schema!=(e.classificationRevision?3u:2u)) return false;
            for (auto rate:e.quarters) if (rate<4 || rate>20) return false;
            for (std::size_t i=0;i<e.overrides.size();++i)
                if (!e.overrides[i].Valid() || (i && !(e.overrides[i-1].Key()<e.overrides[i].Key())))
                    return false;
            return true;
        }

        static std::string Build(Expected const& e)
        {
            auto const& q=e.quarters;
            auto sql=StringFormat(
                "SELECT COUNT(*) FROM characters c JOIN naxx_challenge_run h ON h.guid=c.guid"
                " JOIN naxx_challenge_rule r ON r.guid=h.guid"
                " JOIN naxx_challenge_cost_profile p ON p.guid=h.guid AND p.rule_id=r.rule_id"
                " WHERE c.guid={} AND c.account={} AND h.activated_at={} AND h.schema_version={}"
                " AND BINARY r.rule_id=BINARY 'cost-of-living' AND r.handler_version={}"
                " AND BINARY r.status=BINARY 'active' AND r.ended_at IS NULL AND r.xp_multiplier_bits={}"
                " AND r.disable_level=0 AND r.item_reward_amount={}"
                " AND p.riding_quarters={} AND p.mount_quarters={} AND p.class_quarters={}"
                " AND p.profession_quarters={} AND p.vendor_quarters={} AND p.flight_quarters={} AND p.repair_quarters={}"
                " AND (SELECT COUNT(*) FROM naxx_challenge_rule WHERE guid=c.guid)=1"
                " AND (SELECT COUNT(*) FROM character_settings WHERE guid=c.guid"
                " AND BINARY source=BINARY 'naxx-challenge-enrolled' AND BINARY data=BINARY '1')=1"
                " AND (SELECT COUNT(*) FROM character_settings WHERE guid=c.guid"
                " AND LOWER(source)='naxx-challenge-enrolled')=1"
                " AND (SELECT COUNT(*) FROM naxx_challenge_cost_override WHERE guid=c.guid)={}",
                e.guid,e.account,e.activatedAt,e.schema,e.handler,e.xpMultiplierBits,e.itemRewardAmount,
                unsigned(q[0]),unsigned(q[1]),unsigned(q[2]),unsigned(q[3]),unsigned(q[4]),unsigned(q[5]),unsigned(q[6]),
                e.overrides.size());
            for (auto const& o:e.overrides)
                sql+=StringFormat(
                    " AND EXISTS (SELECT 1 FROM naxx_challenge_cost_override WHERE guid=c.guid"
                    " AND revision={} AND entry_count={} AND offer_kind={} AND npc_entry={}"
                    " AND offer_id={} AND category={} AND BINARY reason=BINARY '{}')",
                    e.classificationRevision,e.overrides.size(),unsigned(o.kind),o.npcEntry,o.offer,unsigned(o.category),o.reason);
            // Fixed reviewed identifiers, never supplied by the caller.
            for (auto table:{"naxx_challenge_milestone","naxx_challenge_reward_claim",
                "naxx_challenge_hardcore_death","naxx_challenge_hardcore_recovery",
                "naxx_challenge_level_evidence","naxx_challenge_raid_evidence",
                "naxx_challenge_semi_pending","naxx_challenge_semi_pending_item"})
                sql+=StringFormat(" AND NOT EXISTS (SELECT 1 FROM {} WHERE guid=c.guid)",table);
            return sql;
        }
    };
}
