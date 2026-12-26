// CosmicCuddle - frozen quote evidence, disposable fixture only.
// No production quote capture, runtime caller, updater or release.
#pragma once
#include "GeneratedRepairReservationFixtureSql.h"
#include <array>
#include <tuple>

namespace Acore::CharacterWriteOrdering
{
    struct FrozenRepairOverride
    {
        uint8 kind;
        uint32 npcEntry,offer;
        uint8 category;
        std::string reason;
        auto Key() const { return std::make_tuple(kind,npcEntry,offer); }
        bool Valid() const
        {
            if (!npcEntry || !offer || reason.empty() || reason.size()>96) return false;
            bool hasText=false;
            for (char c:reason)
            {
                bool alnum=(c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9');
                if (!alnum && c!=' ' && c!='-' && c!='_' && c!='.') return false;
                hasText|=alnum;
            }
            if (!hasText) return false;
            if (kind==1) return !(npcEntry==3690 && offer==90068) && (category==0 || category==2 || category==3);
            return kind==2 && (category==1 || category==4);
        }
    };

    struct FrozenRepairQuoteFixture
    {
        ManagedRepairFixture preimage; // generated ID not yet allocated
        uint64 request,attachmentGeneration,activatedAt;
        uint32 npcEntry,map,instance,schema,handler,classificationRevision;
        std::array<uint8,7> quarters;
        std::vector<FrozenRepairOverride> overrides;
        // Fixed scope: personal funding, one item, neutral Soul tier.
        // No client price or persisted process pointer/steady-clock value.
    };

    class FrozenRepairQuoteFixtureSql
    {
    public:
        static bool Valid(FrozenRepairQuoteFixture const& q)
        {
            if (!GeneratedRepairReservationFixtureSql::Valid(q.preimage) || !q.request ||
                !q.attachmentGeneration || !q.activatedAt || !q.npcEntry ||
                !q.handler || q.overrides.size()>128 ||
                ((q.classificationRevision==0)!=q.overrides.empty()) ||
                q.schema!=(q.classificationRevision?3u:2u)) return false;
            for (auto v:q.quarters) if (v<4 || v>20) return false;
            for (std::size_t i=0;i<q.overrides.size();++i)
                if (!q.overrides[i].Valid() || (i && !(q.overrides[i-1].Key()<q.overrides[i].Key()))) return false;
            return true;
        }

        // Exact lossless canonical bytes, not a caller-chosen hash.
        // Delimiters cannot occur in validated ASCII reason strings.
        static std::string ProfileImage(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            auto result=StringFormat("{}:{}:{}",q.schema,q.handler,q.classificationRevision);
            for (auto rate:q.quarters) result+=StringFormat(":{}",static_cast<unsigned>(rate));
            for (auto const& o:q.overrides)
                result+=StringFormat("|{},{},{},{},{}",static_cast<unsigned>(o.kind),o.npcEntry,o.offer,
                    static_cast<unsigned>(o.category),o.reason);
            return result;
        }

        static bool Same(FrozenRepairQuoteFixture const& a,FrozenRepairQuoteFixture const& b)
        {
            return Valid(a) && Valid(b) &&
                ManagedRepairFixtureSql::Same(a.preimage,b.preimage) &&
                a.request==b.request && a.attachmentGeneration==b.attachmentGeneration &&
                a.activatedAt==b.activatedAt && a.npcEntry==b.npcEntry &&
                a.map==b.map && a.instance==b.instance && ProfileImage(a)==ProfileImage(b);
        }

        // Compare all original persisted pricing rows, not only revision.
        // Explicit stable-schema/exclusive writer prerequisite; no general
        // protection against external DDL or uncoordinated profile writes.
        static std::string ExactProfile(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            auto guid=q.preimage.fence.key.guid;
            auto result=StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_run r"
                " JOIN naxx_challenge_rule s ON s.guid=r.guid"
                " JOIN naxx_challenge_cost_profile p ON p.guid=r.guid AND p.rule_id=s.rule_id"
                " WHERE r.guid={} AND r.activated_at={} AND r.schema_version={}"
                " AND s.rule_id='cost-of-living' AND s.handler_version={} AND s.status='active' AND s.ended_at IS NULL"
                " AND p.riding_quarters={} AND p.mount_quarters={} AND p.class_quarters={}"
                " AND p.profession_quarters={} AND p.vendor_quarters={} AND p.flight_quarters={} AND p.repair_quarters={})"
                " AND (SELECT COUNT(*) FROM naxx_challenge_cost_override WHERE guid={})={}",
                guid,q.activatedAt,q.schema,q.handler,static_cast<unsigned>(q.quarters[0]),static_cast<unsigned>(q.quarters[1]),
                static_cast<unsigned>(q.quarters[2]),static_cast<unsigned>(q.quarters[3]),static_cast<unsigned>(q.quarters[4]),
                static_cast<unsigned>(q.quarters[5]),static_cast<unsigned>(q.quarters[6]),guid,q.overrides.size());
            for (auto const& o:q.overrides)
                result+=StringFormat(" AND EXISTS (SELECT 1 FROM naxx_challenge_cost_override WHERE guid={}"
                    " AND revision={} AND entry_count={} AND offer_kind={} AND npc_entry={} AND offer_id={}"
                    " AND category={} AND BINARY reason=BINARY '{}')",guid,q.classificationRevision,q.overrides.size(),
                    static_cast<unsigned>(o.kind),o.npcEntry,o.offer,static_cast<unsigned>(o.category),o.reason);
            return result;
        }

        static CharacterDatabaseTransaction Build(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            auto tx=GeneratedRepairReservationFixtureSql::Build(q.preimage);
            // This is in the SAME original transaction as auto allocation
            // and typed preimage. A stale profile causes NOT NULL failure,
            // rolls back every original insert, and retains the owner.
            tx->Append(StringFormat("INSERT INTO repair_fixture_quote"
                " (attempt_id,request_id,attachment_generation,activated_at,npc_entry,map_id,instance_id,profile_image)"
                " VALUES (IF(({}),({}),NULL),{},{},{},{},{},{},'{}')",
                ExactProfile(q),GeneratedRepairReservationFixtureSql::BoundAttemptQuery(q.preimage),
                q.request,q.attachmentGeneration,q.activatedAt,q.npcEntry,q.map,q.instance,ProfileImage(q)));
            return tx;
        }

        static std::string BoundQuery(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            return GeneratedRepairReservationFixtureSql::BoundAttemptQuery(q.preimage)+
                " AND "+ExactProfile(q)+StoredQuotePredicate(q);
        }

        // Recovery discovery only: the exact historical open journal
        // may survive a changed profile, owner/image or committed effect.
        // This is NOT an acknowledgement, no-debit proof, current quote,
        // cancellation authority or permission to release/charge again.
        static std::optional<uint64> ReadHistoricalOpenAttempt(FrozenRepairQuoteFixture const& q)
        {
            if (!Valid(q)) return std::nullopt;
            return GeneratedRepairReservationFixtureSql::DecodeBoundAttempt(CharacterDatabase.Query(
                GeneratedRepairReservationFixtureSql::HistoricalOpenAttemptQuery(q.preimage)+StoredQuotePredicate(q)));
        }

        static std::optional<uint64> ReadBound(FrozenRepairQuoteFixture const& q,bool originalAcknowledged)
        {
            if (!originalAcknowledged || !Valid(q)) return std::nullopt;
            return GeneratedRepairReservationFixtureSql::DecodeBoundAttempt(CharacterDatabase.Query(BoundQuery(q)));
        }

        static QueryCallback ReadBoundAsync(FrozenRepairQuoteFixture const& q)
        { return CharacterDatabase.AsyncQuery(BoundQuery(q)); }

        struct ReservationObservation
        {
            uint64 historicalAttempt;
            bool liveQuoteVerified;
        };

        // One statement/snapshot for both historical identity and the
        // unchanged live guard. A stale live quote must NOT erase an
        // observed original attempt. Neither value alone grants payment.
        static std::string ReservationObservationQuery(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            return StringFormat("SELECT h.attempt_id,IF(h.attempt_id IN ({}),1,0) FROM ({}) h",
                BoundQuery(q),GeneratedRepairReservationFixtureSql::HistoricalOpenAttemptQuery(q.preimage)+
                StoredQuotePredicate(q));
        }

        static std::optional<ReservationObservation> DecodeReservationObservation(QueryResult row)
        {
            if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=2) return std::nullopt;
            auto* fields=row->Fetch();
            if (fields[0].IsNull() || fields[1].IsNull()) return std::nullopt;
            auto id=fields[0].Get<uint64>();
            auto live=fields[1].Get<uint32>();
            if (!id || live>1) return std::nullopt;
            return ReservationObservation{id,live==1};
        }

        static QueryCallback ReadReservationObservationAsync(FrozenRepairQuoteFixture const& q)
        { return CharacterDatabase.AsyncQuery(ReservationObservationQuery(q)); }

        // The canonical effect uses the original generated attempt, never
        // the process-local operation or legacy synthetic offer=item.
        static CharacterDatabaseTransaction BuildEffect(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            auto p=BoundPlan(q,attempt);
            return ManagedRepairFixtureSql::BuildChecked(p,CanonicalOpen(p),EffectGuard(q,p));
        }

        static std::string EffectProof(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            using S=ManagedRepairFixtureSql;
            auto p=BoundPlan(q,attempt);
            return ManagedCharacterAdmissionSql::Current(S::Next(p))+" AND "+CanonicalOpen(p)+" AND "+
                S::ClearPurchase(p)+" AND "+S::ExactImage(p,true)+" AND "+S::Receipt(p)+" AND "+EffectGuard(q,p);
        }

        // Terminal proof uses the same exact effect, but requires the
        // machine outcome instead of the original open journal predicate.
        static std::string TerminalEffectProof(FrozenRepairQuoteFixture const& q,uint64 attempt,uint64 resolvedAt)
        {
            using S=ManagedRepairFixtureSql;
            auto p=BoundPlan(q,attempt);
            if (!resolvedAt || resolvedAt<p.prepared) throw std::invalid_argument("invalid settlement time");
            return ManagedCharacterAdmissionSql::Current(S::Next(p))+" AND "+
                StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt"
                    " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={} AND offer_id=0"
                    " AND quantity=1 AND copper={} AND balance_before={} AND prepared_at={}"
                    " AND resolution=4 AND resolved_at={} AND open_guid IS NULL"
                    " AND reviewer_guid IS NULL AND review_note IS NULL)",
                    attempt,p.fence.key.guid,p.npc,p.cost,p.beforeMoney,p.prepared,resolvedAt)
                +" AND "+S::ClearPurchase(p)+" AND "+S::ExactImage(p,true)+" AND "+S::Receipt(p)+" AND "+EffectGuard(q,p);
        }

    private:
        friend class RepairNoDebitFenceFixtureSql;
        friend class RepairNoDebitTerminalFixtureSql;
        // Only the typed no-debit fence candidate may use this exact
        // historical identity as one part of its separate guarded CAS.
        static std::string HistoricalOpenQuery(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            return GeneratedRepairReservationFixtureSql::HistoricalOpenAttemptQuery(q.preimage)+StoredQuotePredicate(q);
        }

        static std::string StoredQuotePredicate(FrozenRepairQuoteFixture const& q)
        {
            Check(q);
            return StringFormat(" AND EXISTS (SELECT 1 FROM repair_fixture_quote v"
                " WHERE v.attempt_id=i.attempt_id AND v.request_id={} AND v.attachment_generation={}"
                " AND v.activated_at={} AND v.npc_entry={} AND v.map_id={} AND v.instance_id={}"
                " AND v.profile_image=BINARY '{}')",
                q.request,q.attachmentGeneration,q.activatedAt,q.npcEntry,q.map,q.instance,ProfileImage(q));
        }

        static ManagedRepairFixture BoundPlan(FrozenRepairQuoteFixture const& q,uint64 attempt)
        {
            Check(q);
            if (!attempt) throw std::invalid_argument("missing generated repair attempt");
            auto p=q.preimage; p.attempt=attempt; return p;
        }

        static std::string CanonicalOpen(ManagedRepairFixture const& p)
        {
            return StringFormat("EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt"
                " WHERE attempt_id={} AND guid={} AND service_kind=4 AND npc_guid={} AND offer_id=0"
                " AND quantity=1 AND copper={} AND balance_before={} AND prepared_at={} AND resolution=0 AND open_guid={})",
                p.attempt,p.fence.key.guid,p.npc,p.cost,p.beforeMoney,p.prepared,p.fence.key.guid);
        }

        static std::string EffectGuard(FrozenRepairQuoteFixture const& q,ManagedRepairFixture const& p)
        {
            return ManagedRepairFixtureSql::Intent(p)+" AND "+ExactProfile(q)+
                StringFormat(" AND EXISTS (SELECT 1 FROM repair_fixture_quote WHERE attempt_id={} AND request_id={}"
                    " AND attachment_generation={} AND activated_at={} AND npc_entry={} AND map_id={} AND instance_id={}"
                    " AND profile_image=BINARY '{}')",p.attempt,q.request,q.attachmentGeneration,q.activatedAt,
                    q.npcEntry,q.map,q.instance,ProfileImage(q));
        }

        static void Check(FrozenRepairQuoteFixture const& q)
        { if (!Valid(q)) throw std::invalid_argument("invalid frozen repair quote fixture"); }
    };
}
