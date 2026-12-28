/*
 * CosmicCuddle - experimental durable character admission SQL adapter.
 * No automatic schema creation, no runtime activation or ownership takeover.
 * Requires reviewed InnoDB schema, strict SQL mode, prior writer drain,
 * and a single managed owner. Never interpret missing rows as proof.
 */
#pragma once

#include "DatabaseEnv.h"
#include "QueryResult.h"
#include "Field.h"
#include <optional>
#include <string>
#include <limits>
#include <stdexcept>

namespace Acore::CharacterWriteOrdering
{
    struct DurableClaimKey
    {
        uint32 guid;
        uint32 account;
        std::string token; // Unique, nonzero, uppercase hexadecimal 128-bit claim identity.
    };

    struct DurableCharacterFence
    {
        DurableClaimKey key;
        uint64 epoch;
        uint64 revision;
    };

    class ManagedCharacterAdmissionSql
    {
    public:
        static bool Valid(DurableClaimKey const& key)
        {
            return key.guid && key.account && key.token.size()==32 &&
                key.token.find_first_not_of('0')!=std::string::npos &&
                key.token.find_first_not_of("0123456789ABCDEF")==std::string::npos;
        }

        static bool Valid(DurableCharacterFence const& fence)
        {
            return Valid(fence.key) && fence.epoch && fence.revision;
        }

        struct StartupOwnerInventory
        {
            bool schemaPresent=false;
            uint64 active=0;
            uint64 unreleased=0;
            uint64 invalidReleases=0;

            bool AllowsOrdinaryStartup() const
            {
                return active==0 && unreleased==0 && invalidReleases==0;
            }
        };

        // Before the normal startup reset or module startup hooks. An
        // entirely absent optional owner schema preserves legacy startup.
        // Partial/unreadable schema is never interpreted as absence.
        static std::optional<StartupOwnerInventory> ReadStartupOwnerInventory()
        {
            auto metadata=CharacterDatabase.Query(
                "SELECT (SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND BINARY TABLE_NAME IN ('cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release')),"
                "(SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN"
                " ('cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release')),"
                "(SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND ("
                "(BINARY TABLE_NAME=BINARY 'cosmic_character_owner_epoch' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','claim_token'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_active' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_release' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','final_revision'))))");
            if (!metadata || metadata->GetRowCount()!=1 || metadata->GetFieldCount()!=3) return std::nullopt;
            auto* fields=metadata->Fetch();
            for (unsigned i=0;i<3;++i) if (fields[i].IsNull()) return std::nullopt;
            auto const present=fields[0].Get<uint64>(), innodb=fields[1].Get<uint64>(), columns=fields[2].Get<uint64>();
            if (!present && !innodb && !columns) return StartupOwnerInventory{};
            if (present!=3 || innodb!=3 || columns!=12) return std::nullopt;

            auto rows=CharacterDatabase.Query(
                "SELECT (SELECT COUNT(*) FROM cosmic_character_owner_active),"
                "(SELECT COUNT(*) FROM cosmic_character_owner_epoch e WHERE e.epoch IS NULL OR e.epoch=0"
                " OR e.guid IS NULL OR e.guid=0 OR e.account_id IS NULL OR e.account_id=0"
                " OR e.claim_token IS NULL OR OCTET_LENGTH(e.claim_token)<>16 OR e.claim_token=UNHEX(REPEAT('00',16))"
                " OR NOT EXISTS (SELECT 1 FROM cosmic_character_owner_release r WHERE r.epoch=e.epoch"
                " AND r.guid=e.guid AND r.account_id=e.account_id AND r.final_revision>0)),"
                "(SELECT COUNT(*) FROM cosmic_character_owner_release r WHERE r.final_revision IS NULL OR r.final_revision=0"
                " OR NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch=r.epoch"
                " AND e.guid=r.guid AND e.account_id=r.account_id))");
            if (!rows || rows->GetRowCount()!=1 || rows->GetFieldCount()!=3) return std::nullopt;
            fields=rows->Fetch();
            for (unsigned i=0;i<3;++i) if (fields[i].IsNull()) return std::nullopt;
            return StartupOwnerInventory{true,fields[0].Get<uint64>(),fields[1].Get<uint64>(),fields[2].Get<uint64>()};
        }

        // Optional module tables cannot safely be referenced before
        // metadata-only verification: the native SQL missing-table path
        // is fatal. This is a minimum shape check, not schema acceptance.
        static bool HasColdStartSchema()
        {
            auto row=CharacterDatabase.Query(
                "SELECT IF((SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
                "'characters','cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release',"
                "'cosmic_character_money_save','cosmic_character_money_save_check','cosmic_character_full_save',"
                "'cosmic_character_reference_change','ip_alt_active_operation','ip_alt_allocation_intent',"
                "'ip_alt_settlement_intent','naxx_challenge_payment_attempt','naxx_challenge_semi_pending',"
                "'naxx_challenge_semi_pending_item','cosmic_character_full_save_item','item_instance','character_inventory',"
                "'mail_items','auctionhouse','guild_bank_item','character_gifts','item_refund_instance','item_soulbound_trade_data'))=23"
                " AND (SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND ("
                "(BINARY TABLE_NAME=BINARY 'characters' AND BINARY COLUMN_NAME='online')"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_epoch' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','claim_token'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_active' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_release' AND BINARY COLUMN_NAME IN ('epoch','guid','account_id','final_revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_money_save' AND BINARY COLUMN_NAME='save_id')"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_money_save_check' AND BINARY COLUMN_NAME IN ('save_id','ok'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_full_save' AND BINARY COLUMN_NAME IN ('ok','save_kind','has_current_pet','inventory_count'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_full_save_item' AND BINARY COLUMN_NAME IN"
                " ('save_id','item','owner','bag','slot','kind','entry','item_count','creator','gift_creator','duration','flags','durability','played','random_property','charges','enchantments','item_text'))"
                " OR (BINARY TABLE_NAME=BINARY 'item_instance' AND BINARY COLUMN_NAME IN"
                " ('guid','owner_guid','itemEntry','count','creatorGuid','giftCreatorGuid','duration','flags','durability','playedTime','randomPropertyId','charges','enchantments','text'))"
                " OR (BINARY TABLE_NAME=BINARY 'character_inventory' AND BINARY COLUMN_NAME IN ('guid','bag','slot','item'))"
                " OR (BINARY TABLE_NAME=BINARY 'mail_items' AND BINARY COLUMN_NAME='item_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'auctionhouse' AND BINARY COLUMN_NAME='itemguid')"
                " OR (BINARY TABLE_NAME=BINARY 'guild_bank_item' AND BINARY COLUMN_NAME='item_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'character_gifts' AND BINARY COLUMN_NAME='item_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'item_refund_instance' AND BINARY COLUMN_NAME='item_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'item_soulbound_trade_data' AND BINARY COLUMN_NAME='itemGuid')"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_reference_change' AND BINARY COLUMN_NAME='ok')"
                " OR (BINARY TABLE_NAME=BINARY 'ip_alt_active_operation' AND BINARY COLUMN_NAME='buyer_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'ip_alt_allocation_intent' AND BINARY COLUMN_NAME='state')"
                " OR (BINARY TABLE_NAME=BINARY 'ip_alt_settlement_intent' AND BINARY COLUMN_NAME='state')"
                " OR (BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt' AND BINARY COLUMN_NAME IN ('resolution','open_guid'))))=68,1,0)");
            return row && row->GetRowCount()==1 && row->GetFieldCount()==1 &&
                !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
        }

        // Additional columns used by the stopped final-save recovery
        // candidate. Check before referencing any of them in a data query.
        static bool HasStoppedFinalRecoverySchema()
        {
            auto row=CharacterDatabase.Query(
                "SELECT IF((SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME='character_settings')=1"
                " AND (SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND ("
                "(BINARY TABLE_NAME=BINARY 'characters' AND BINARY COLUMN_NAME IN ('guid','account','money','deleteDate'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_full_save' AND BINARY COLUMN_NAME IN"
                " ('save_id','guid','account_id','epoch','prior_revision','settled_revision','claim_token',"
                "'before_money','requested_money','boss_observation','quest_observation'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_money_save' AND BINARY COLUMN_NAME IN ('epoch','settled_revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_reference_change' AND BINARY COLUMN_NAME IN ('epoch','settled_revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt' AND BINARY COLUMN_NAME='guid')"
                " OR (BINARY TABLE_NAME=BINARY 'character_settings' AND BINARY COLUMN_NAME IN ('guid','source','data'))))=23,1,0)");
            return row && row->GetRowCount()==1 && row->GetFieldCount()==1 &&
                !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
        }

        // Conservative cold-start veto, not crash recovery. A fresh
        // dispatcher must not be created over retained operations or an
        // incomplete durable owner history. All reads share one statement.
        // Missing tables/columns fail the read; never repair or clear here.
        static QueryResult ReadColdStartClearance()
        {
            return CharacterDatabase.Query(
                "SELECT IF((SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
                "'characters','cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release',"
                "'cosmic_character_money_save','cosmic_character_money_save_check','cosmic_character_full_save',"
                "'cosmic_character_reference_change','ip_alt_active_operation','ip_alt_allocation_intent',"
                "'ip_alt_settlement_intent','naxx_challenge_payment_attempt','naxx_challenge_semi_pending',"
                "'naxx_challenge_semi_pending_item'))=14"
                " AND NOT EXISTS (SELECT 1 FROM characters WHERE online<>0 OR online IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE NOT EXISTS"
                " (SELECT 1 FROM cosmic_character_owner_release r WHERE r.epoch=e.epoch AND r.guid=e.guid"
                " AND r.account_id=e.account_id AND r.final_revision>0))"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE ok<>1 OR ok IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_reference_change WHERE ok<>1 OR ok IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_money_save m WHERE NOT EXISTS"
                " (SELECT 1 FROM cosmic_character_money_save_check c WHERE c.save_id=m.save_id AND c.ok=1))"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation)"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE state NOT IN (1,2) OR state IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE state NOT IN (1,2) OR state IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE resolution=0 OR resolution IS NULL OR open_guid IS NOT NULL)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending_item),1,0)");
        }

        // Metadata-only preflight: never query an absent optional module
        // table. Core's normal SQL missing-table path is fatal. This is
        // not permission to change/drop commissioned schema after admission.
        // Requires stable reviewed schema for the lifetime of the realm.
        static QueryCallback ReadSharedSchemaProof()
        {
            return CharacterDatabase.AsyncQuery(
                "SELECT IF((SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
                " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
                "'characters','cosmic_character_owner_epoch','cosmic_character_owner_active',"
                "'ip_alt_active_operation','naxx_challenge_payment_attempt'))=5"
                " AND (SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND ("
                "(BINARY TABLE_NAME=BINARY 'characters' AND BINARY COLUMN_NAME IN ('guid','account','deleteDate'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_epoch' AND BINARY COLUMN_NAME IN ('guid','account_id','epoch','claim_token'))"
                " OR (BINARY TABLE_NAME=BINARY 'cosmic_character_owner_active' AND BINARY COLUMN_NAME IN ('guid','account_id','epoch','revision'))"
                " OR (BINARY TABLE_NAME=BINARY 'ip_alt_active_operation' AND BINARY COLUMN_NAME='buyer_guid')"
                " OR (BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt' AND BINARY COLUMN_NAME IN ('guid','resolution','open_guid'))))=15,1,0)");
        }

        // Explicit shared fixture only: check both representations of the
        // original Challenge journal. Missing schema is a SQL failure,
        // never a silently omitted guard. Existing IP slot stays mandatory.
        static std::string ClearSharedChallengeHold(uint32 guid)
        {
            if (!guid) throw std::invalid_argument("invalid shared owner");
            return StringFormat("NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE open_guid={})"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={} AND resolution=0)",guid,guid);
        }

        // Build only. The owner must submit this once through its ordered
        // dispatcher, after all prior/unmanaged writers have been drained.
        // A failed/ambiguous result requires exact readback, never takeover.
        static CharacterDatabaseTransaction BuildClaim(DurableClaimKey const& key,bool sharedAdmissionFixture=false)
        {
            if (!Valid(key)) throw std::invalid_argument("invalid durable character claim");
            auto tx=CharacterDatabase.BeginTransaction();
            // A missing or mismatched character is a hard error (NOT NULL,
            // positive GUID CHECK), not an empty INSERT SELECT success.
            auto const characterGuard=sharedAdmissionFixture?std::string(" AND deleteDate IS NULL"):std::string{};
            tx->Append(StringFormat("INSERT INTO cosmic_character_owner_epoch(guid,account_id,claim_token)"
                " VALUES (IF(EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={}{}),{},NULL),{},UNHEX('{}'))",
                key.guid,key.account,characterGuard,key.guid,key.account,key.token));
            auto const sharedGuard=sharedAdmissionFixture?
                " AND "+ClearSharedChallengeHold(key.guid):std::string{};
            // The existing unique owner row is acquired in this same
            // transaction; failed hold/identity checks roll back the epoch.
            tx->Append(StringFormat("INSERT INTO cosmic_character_owner_active(guid,account_id,epoch,revision)"
                " VALUES ({},{},IF(NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={}){},({}),NULL),1)",
                key.guid,key.account,key.guid,sharedGuard,EpochSql(key)));
            return tx;
        }

        // Exact claim evidence. Empty result, worker failure, another epoch,
        // a live reservation or a changed revision is not an admission.
        static QueryCallback ReadClaim(DurableClaimKey const& key,bool sharedAdmissionFixture=false)
        {
            if (!Valid(key)) throw std::invalid_argument("invalid durable claim readback");
            auto const sharedGuard=sharedAdmissionFixture?
                " AND c.deleteDate IS NULL AND "+ClearSharedChallengeHold(key.guid):std::string{};
            return CharacterDatabase.AsyncQuery(StringFormat(
                "SELECT l.epoch,l.revision,l.guid,l.account_id,HEX(e.claim_token) FROM cosmic_character_owner_active l"
                " JOIN cosmic_character_owner_epoch e ON e.guid=l.guid AND e.account_id=l.account_id AND e.epoch=l.epoch"
                " JOIN characters c ON c.guid=l.guid AND c.account=l.account_id"
                " WHERE l.guid={} AND l.account_id={} AND e.claim_token=UNHEX('{}') AND l.revision=1"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid=l.guid){}",
                key.guid,key.account,key.token,sharedGuard));
        }

        static std::optional<DurableCharacterFence> DecodeClaim(DurableClaimKey const& key,QueryResult row)
        {
            if (!Valid(key) || !row || row->GetRowCount()!=1) return std::nullopt;
            auto* fields=row->Fetch();
            for (unsigned i=0;i<5;++i) if (fields[i].IsNull()) return std::nullopt;
            auto epoch=fields[0].Get<uint64>(), revision=fields[1].Get<uint64>();
            if (!epoch || revision!=1 || fields[2].Get<uint32>()!=key.guid ||
                fields[3].Get<uint32>()!=key.account || fields[4].Get<std::string>()!=key.token) return std::nullopt;
            return DurableCharacterFence{key,epoch,revision};
        }

        // Exact current owner predicate for future fenced writer builders.
        // Must be used in a locked SQL transaction, not as a standalone
        // authorization to mutate a live Player.
        static std::string Current(DurableCharacterFence const& fence)
        {
            if (!Valid(fence)) throw std::invalid_argument("invalid durable fence");
            auto const& k=fence.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_owner_active"
                " WHERE guid={} AND account_id={} AND epoch={} AND epoch=({}) AND revision={})",
                k.guid,k.account,fence.epoch,EpochSql(k),fence.revision);
        }

        // Only after authoritative final-save, no outstanding writer, and
        // owner detachment proof. Not an automatic logout or expiry path.
        static CharacterDatabaseTransaction BuildRetirement(DurableCharacterFence const& fence,bool drainedAndDetached)
        {
            if (!Valid(fence) || !drainedAndDetached) throw std::invalid_argument("incomplete retirement proof");
            auto const& k=fence.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("DELETE FROM cosmic_character_owner_active WHERE guid={} AND account_id={}"
                " AND epoch={} AND epoch=({}) AND revision={}"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",
                k.guid,k.account,fence.epoch,EpochSql(k),fence.revision,k.guid));
            // A zero-row deletion is a hard failure, including an old
            // token trying to retire its replacement. Atomic journal.
            tx->Append(StringFormat("INSERT INTO cosmic_character_owner_release(epoch,guid,account_id,final_revision)"
                " VALUES ({},{},{},IF(ROW_COUNT()=1,{},NULL))",
                fence.epoch,k.guid,k.account,fence.revision));
            return tx;
        }

        static std::string Retired(DurableCharacterFence const& fence)
        {
            if (!Valid(fence)) throw std::invalid_argument("invalid durable fence");
            auto const& k=fence.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_owner_release t"
                " JOIN cosmic_character_owner_epoch e ON e.epoch=t.epoch AND e.guid=t.guid AND e.account_id=t.account_id"
                " WHERE t.epoch={} AND t.guid={} AND t.account_id={} AND t.final_revision={} AND e.claim_token=UNHEX('{}'))"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid={})"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch WHERE guid={} AND epoch>{})",
                fence.epoch,k.guid,k.account,fence.revision,k.token,k.guid,k.guid,fence.epoch);
        }
    private:
        static std::string EpochSql(DurableClaimKey const& key)
        {
            return StringFormat("SELECT epoch FROM cosmic_character_owner_epoch WHERE guid={} AND account_id={}"
                " AND claim_token=UNHEX('{}')",key.guid,key.account,key.token);
        }
    };
}
