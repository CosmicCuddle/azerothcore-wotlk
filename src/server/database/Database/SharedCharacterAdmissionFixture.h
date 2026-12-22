// CosmicCuddle - read-only shared admission candidate.
// Explicit isolated caller only. No legacy login/config change, no recovery
// mutation, no ownership acquisition and no authorization to attach a Player.
#pragma once
#include "CharacterPurchaseAdmissionGuard.h"

namespace Acore::CharacterWriteOrdering
{
    enum class SharedAdmissionObservation
    {
        Unverified, Clear, RetainedOwner, RetainedPurchase,
        RetainedChallenge, MultipleHolds
    };

    // A missing/malformed/inaccessible schema is NOT a clean admission.
    // An owner row from an earlier process is NOT an expiring lock.
    // Read the three exact durable slots in one statement. Existing legacy
    // paths must not be redirected until the full schema/coverage review.
    inline SharedAdmissionObservation InspectSharedAdmissionFixture(uint32 guid,uint32 account)
    {
        using O=SharedAdmissionObservation;
        if (!guid || !account) return O::Unverified;
        auto schema=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()"
            " AND TABLE_TYPE='BASE TABLE' AND ENGINE='InnoDB' AND BINARY TABLE_NAME IN ("
            "'characters','cosmic_character_owner_active','ip_alt_active_operation','naxx_challenge_payment_attempt')");
        if (!schema || schema->GetRowCount()!=1 || schema->GetFieldCount()!=1 ||
            schema->Fetch()[0].IsNull() || schema->Fetch()[0].Get<uint64>()!=4)
            return O::Unverified;
        // Unique single-column keys ensure the expected admission slot
        // shapes, including the existing generated Challenge open_guid.
        auto indexes=CharacterDatabase.Query(
            "SELECT COUNT(*) FROM (SELECT TABLE_NAME,INDEX_NAME FROM information_schema.STATISTICS"
            " WHERE TABLE_SCHEMA=DATABASE() AND NON_UNIQUE=0 AND BINARY TABLE_NAME IN ("
            "'cosmic_character_owner_active','ip_alt_active_operation','naxx_challenge_payment_attempt')"
            " GROUP BY TABLE_NAME,INDEX_NAME HAVING COUNT(*)=1 AND MAX(SUB_PART IS NULL)=1 AND"
            " SUM((BINARY TABLE_NAME=BINARY 'cosmic_character_owner_active' AND BINARY COLUMN_NAME=BINARY 'guid')"
            " OR (BINARY TABLE_NAME=BINARY 'ip_alt_active_operation' AND BINARY COLUMN_NAME=BINARY 'buyer_guid')"
            " OR (BINARY TABLE_NAME=BINARY 'naxx_challenge_payment_attempt' AND BINARY COLUMN_NAME=BINARY 'open_guid'))=1) slots");
        if (!indexes || indexes->GetRowCount()!=1 || indexes->GetFieldCount()!=1 ||
            indexes->Fetch()[0].IsNull() || indexes->Fetch()[0].Get<uint64>()!=3)
            return O::Unverified;
        // Resolution and guid are checked independently of open_guid.
        // A mismatched generated-slot image is not permission to load.
        auto row=CharacterDatabase.Query(
            "SELECT EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL),"
            " EXISTS (SELECT 1 FROM cosmic_character_owner_active WHERE guid={}),"
            " EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={}),"
            " EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={} AND resolution=0),"
            " EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE open_guid={})",
            guid,account,guid,guid,guid,guid);
        if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=5)
            return O::Unverified;
        auto* fields=row->Fetch();
        uint32 v[5]{};
        for (unsigned i=0;i<5;++i)
        {
            if (fields[i].IsNull()) return O::Unverified;
            v[i]=fields[i].Get<uint32>();
            if (v[i]>1) return O::Unverified;
        }
        if (v[0]!=1 || v[3]!=v[4]) return O::Unverified;
        unsigned holds=v[1]+v[2]+v[3];
        if (holds>1) return O::MultipleHolds;
        if (v[1]) return O::RetainedOwner;
        if (v[2]) return O::RetainedPurchase;
        if (v[3]) return O::RetainedChallenge;
        return O::Clear;
    }

    inline bool MayLoadWithoutSharedHoldFixture(uint32 guid,uint32 account)
    {
        // Even a positively clear durable read cannot acquire a lease.
        // The caller still needs the existing ordered admission protocol.
        return guid && account && !CharacterDatabase.BlocksCharacterAdmission(guid) &&
            InspectSharedAdmissionFixture(guid,account)==SharedAdmissionObservation::Clear;
    }
}
