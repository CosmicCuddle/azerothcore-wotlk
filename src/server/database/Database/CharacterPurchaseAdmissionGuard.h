// CosmicCuddle — retained Alt Progression purchases must not be bypassed
// by a new character load, a direct holder, or a configuration reload.
#pragma once
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryResult.h"
#include <string>

namespace Acore::CharacterWriteOrdering
{
    // Read-only admission check, not a recovery or writer lock. Absent
    // schema preserves ordinary legacy login only when it is not required.
    // A commissioned schema must not be removed while the realm runs.
    // Requires the character DB account to see its own schema metadata.
    inline bool MayLoadWithoutPendingPurchase(uint32 guid,bool schemaRequired)
    {
        if (!guid) return false;
        // CSA-CLA-001: a purchase still under protection, or a quarantined
        // character (uncertain step, refused write, raw SQL after debit),
        // refuses every load path. This check issues no token: a load that
        // passes must still be admitted with AdmitCharacterLoad(), which
        // refuses a second concurrent attachment. The durable hold row
        // (ip_alt_active_operation) is checked below and survives restart.
        if (CharacterDatabase.BlocksCharacterAdmission(guid)) return false;
        auto table=CharacterDatabase.Query(
            "SELECT COUNT(*),COALESCE(SUM(TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB'),0)"
            " FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
            " AND BINARY TABLE_NAME=BINARY 'ip_alt_active_operation'");
        if (!table || table->GetRowCount()!=1) return false;
        auto* t=table->Fetch();
        if (t[0].IsNull() || t[1].IsNull()) return false;
        auto count=t[0].Get<uint64>();
        if (!count) return !schemaRequired;
        if (count!=1 || t[1].Get<uint64>()!=1) return false;
        auto columns=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.COLUMNS"
            " WHERE TABLE_SCHEMA=DATABASE() AND BINARY TABLE_NAME=BINARY 'ip_alt_active_operation'"
            " AND BINARY COLUMN_NAME=BINARY 'buyer_guid' AND DATA_TYPE='int'");
        if (!columns || columns->GetRowCount()!=1 || columns->Fetch()[0].IsNull() ||
            columns->Fetch()[0].Get<uint64>()!=1) return false;
        // Refuse all retained operation kinds, irrespective of config or
        // ownership mode. Never delete, settle or assume a missing row
        // is proof of an earlier debit outcome.
        auto active=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM ip_alt_active_operation WHERE buyer_guid={}",guid);
        return active && active->GetRowCount()==1 && !active->Fetch()[0].IsNull() &&
            active->Fetch()[0].Get<uint64>()==0;
    }

    // Read-only retained shared ownership check for legacy login paths.
    // Inspect optional schemas before querying their data. An existing
    // partial/malformed owner schema or Challenge journal refuses login;
    // complete absence preserves an uncommissioned legacy realm.
    // Not a commissioning or writer-drain proof. The deployment must not
    // drop/replace a commissioned schema while its readers are active.
    inline bool MayLoadWithoutRetainedSharedOwner(uint32 guid)
    {
        if (!guid) return false;
        auto metadata=CharacterDatabase.Query(
            "SELECT COUNT(*),"
            " COALESCE(SUM(TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
            "'cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release')),0),"
            " COALESCE(SUM(LOWER(TABLE_NAME)='naxx_challenge_payment_attempt'),0),"
            " COALESCE(SUM(TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt'),0)"
            " FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND LOWER(TABLE_NAME) IN ("
            "'cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release','naxx_challenge_payment_attempt')");
        if (!metadata || metadata->GetRowCount()!=1 || metadata->GetFieldCount()!=4) return false;
        auto* m=metadata->Fetch();
        for (unsigned i=0;i<4;++i) if (m[i].IsNull()) return false;
        auto total=m[0].Get<uint64>(), owners=m[1].Get<uint64>(),
            challenge=m[2].Get<uint64>(), validChallenge=m[3].Get<uint64>();
        if (total!=owners+challenge || (owners!=0 && owners!=3) ||
            challenge>1 || challenge!=validChallenge) return false;
        if (!total) return true;
        // Exact expected columns before any optional-table data access.
        // Only these columns are read; this is not full schema acceptance.
        auto columns=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND ("
            "(BINARY TABLE_NAME=BINARY 'cosmic_character_owner_active' AND BINARY COLUMN_NAME=BINARY 'guid' AND DATA_TYPE='int')"
            " OR (BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt' AND ("
            "(BINARY COLUMN_NAME IN ('guid','open_guid') AND DATA_TYPE='int')"
            " OR (BINARY COLUMN_NAME=BINARY 'resolution' AND DATA_TYPE='tinyint'))))");
        if (!columns || columns->GetRowCount()!=1 || columns->GetFieldCount()!=1 ||
            columns->Fetch()[0].IsNull() || columns->Fetch()[0].Get<uint64>()!=(owners?1u:0u)+(challenge?3u:0u))
            return false;
        // Both representations of an open Challenge payment must be
        // clear, even if an inconsistent generated key hides one of them.
        // One observation; no retirement, lease acquisition or recovery.
        std::string predicate="1=1";
        if (owners) predicate+=StringFormat(
            " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid={})",guid);
        if (challenge) predicate+=StringFormat(
            " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={} AND resolution=0)"
            " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE open_guid={})",guid,guid);
        auto clear=CharacterDatabase.Query("SELECT IF(({}),1,0)",predicate);
        return clear && clear->GetRowCount()==1 && clear->GetFieldCount()==1 &&
            !clear->Fetch()[0].IsNull() && clear->Fetch()[0].Get<uint32>()==1;
    }

    // Owner-approved release scope: defer cross-account migration of any
    // protected purchase or reference history (Coordination #61).
    // Read-only preflight, not a writer lock or permission to transfer an
    // attached character. Caller must own the offline lease and recheck
    // durable admission. The 27-table release candidate also retains
    // commissioned scopes, generations, attempts and write-ahead intents.
    // Any protected history, including terminal or orphaned intent rows,
    // requires explicit review. Missing/incomplete schema refuses transfer.
    // The legacy (experiment disabled) transfer path remains unchanged.
    inline bool MayTransferWithoutProtectedHistory(uint32 guid,uint32 account)
    {
        if (!guid || !account || !MayLoadWithoutPendingPurchase(guid,true))
            return false;
        // Read-only metadata check: a partially applied candidate is not
        // evidence that absent history is safe. Keep the legacy path separate.
        auto schema=CharacterDatabase.Query(
            "SELECT COUNT(*),COALESCE(SUM(TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
            "'ip_alt_reference','ip_alt_operation','ip_alt_active_operation','ip_alt_resolution','ip_alt_travel',"
            "'ip_alt_purchased_milestone','ip_alt_legacy_authorization','ip_alt_event_observation',"
            "'ip_alt_trust_scope','ip_alt_trust_generation','ip_alt_trusted_occurrence','ip_alt_trusted_attempt',"
            "'ip_alt_natural_authority','ip_alt_natural_event','ip_alt_allocation_intent','ip_alt_settlement_intent',"
            "'cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release',"
            "'cosmic_character_money_save','cosmic_character_money_save_check','cosmic_character_full_save',"
            "'cosmic_character_reference_change','ip_alt_managed_assertion','ip_alt_managed_reserved_fence',"
            "'ip_alt_managed_cancel','ip_alt_managed_effect')),0)"
            " FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE() AND LOWER(TABLE_NAME) IN ("
            "'ip_alt_reference','ip_alt_operation','ip_alt_active_operation','ip_alt_resolution','ip_alt_travel',"
            "'ip_alt_purchased_milestone','ip_alt_legacy_authorization','ip_alt_event_observation',"
            "'ip_alt_trust_scope','ip_alt_trust_generation','ip_alt_trusted_occurrence','ip_alt_trusted_attempt',"
            "'ip_alt_natural_authority','ip_alt_natural_event','ip_alt_allocation_intent','ip_alt_settlement_intent',"
            "'cosmic_character_owner_epoch','cosmic_character_owner_active','cosmic_character_owner_release',"
            "'cosmic_character_money_save','cosmic_character_money_save_check','cosmic_character_full_save',"
            "'cosmic_character_reference_change','ip_alt_managed_assertion','ip_alt_managed_reserved_fence',"
            "'ip_alt_managed_cancel','ip_alt_managed_effect')");
        if (!schema || schema->GetRowCount()!=1 || schema->GetFieldCount()!=2 ||
            schema->Fetch()[0].IsNull() || schema->Fetch()[1].IsNull() ||
            schema->Fetch()[0].Get<uint64>()!=27 || schema->Fetch()[1].Get<uint64>()!=27)
            return false;
        auto clean=CharacterDatabase.Query(
            "SELECT IF(EXISTS(SELECT 1 FROM characters WHERE guid={} AND account={} AND online=0 AND deleteDate IS NULL)"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_operation WHERE buyer_guid={} OR reference_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_reference WHERE buyer_guid={} OR reference_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_legacy_authorization WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_event_observation WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_natural_authority WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_natural_event WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM cosmic_character_owner_epoch WHERE guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_trust_scope WHERE scope_kind=2 AND scope_id={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_trust_generation WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_trusted_attempt WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_allocation_intent WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM ip_alt_settlement_intent WHERE character_guid={})"
            " AND NOT EXISTS(SELECT 1 FROM character_settings WHERE guid={} AND source='ip_paid_expansion'"
            " AND (data IS NULL OR BINARY data<>BINARY '0 0 0 1 0 0 0 0 ')),1,0)",
            guid,account,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid,guid);
        return clean && clean->GetRowCount()==1 && !clean->Fetch()[0].IsNull() &&
            clean->Fetch()[0].Get<uint32>()==1;
    }
}
