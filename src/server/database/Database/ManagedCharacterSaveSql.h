/*
 * CosmicCuddle - managed money-only save SQL candidate.
 * No runtime routing yet. NOT a replacement for an inventory, mail, trade,
 * quest reward or full/final save; splitting those transactions is unsafe.
 * Requires exclusive managed writer coverage and immutable captured intent.
 */
#pragma once
#include "ManagedCharacterAdmissionSql.h"
#include "CharacterSessionLeases.h"
#include "ManagedCurrentPetSaveImage.h"
#include "ManagedInventorySaveSql.h"
#include <charconv>
#include <string_view>

namespace Acore::CharacterWriteOrdering
{
    struct ManagedMoneySave
    {
        DurableCharacterFence fence;
        uint64 saveId;
        uint32 before;
        uint32 requested;
    };

    class ManagedCharacterSaveSql
    {
    public:
        static bool Valid(ManagedMoneySave const& s)
        {
            return ManagedCharacterAdmissionSql::Valid(s.fence) && s.saveId &&
                s.fence.revision<std::numeric_limits<uint64>::max();
        }

        static std::string ExactMoney(ManagedMoneySave const& s,uint32 amount)
        {
            auto const& k=s.fence.key;
            return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND money={})",
                k.guid,k.account,amount);
        }

        static std::string ClearPurchase(ManagedMoneySave const& s)
        {
            return StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",s.fence.key.guid);
        }

        // Explicit fixture mode, stable reviewed module schema required.
        static std::string ClearSaveHolds(ManagedMoneySave const& s,bool sharedRepairFixture)
        {
            auto guard=ClearPurchase(s);
            if (sharedRepairFixture)
                guard+=" AND "+ManagedCharacterAdmissionSql::ClearSharedChallengeHold(s.fence.key.guid);
            return guard;
        }

        static DurableCharacterFence SettledFence(ManagedMoneySave const& s)
        {
            if (!Valid(s)) throw std::invalid_argument("invalid managed money save");
            auto next=s.fence;
            ++next.revision;
            return next;
        }

        // The effect and positive no-effect fence compete for the original
        // revision. A journal is inserted only if the CAS matched; strict
        // schema constraints cause the whole transaction to roll back on
        // failure. No automatic replay or refund.
        static CharacterDatabaseTransaction Build(ManagedMoneySave const& s,MutationOutcome outcome,bool sharedRepairFixture=false)
        {
            if (!Valid(s) || (outcome!=MutationOutcome::VerifiedCommit && outcome!=MutationOutcome::VerifiedNoEffect))
                throw std::invalid_argument("invalid managed money save");
            bool apply=outcome==MutationOutcome::VerifiedCommit;
            auto const& f=s.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,ClearSaveHolds(s,sharedRepairFixture),ExactMoney(s,s.before)));
            // Must immediately follow the CAS; zero rows is not success.
            tx->Append(StringFormat("INSERT INTO cosmic_character_money_save(save_id,guid,account_id,epoch,"
                "prior_revision,settled_revision,claim_token,outcome,before_money,requested_money)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),IF(ROW_COUNT()=1,{},NULL),{},{})",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,apply?1:2,s.before,s.requested));
            if (apply)
            {
                auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
                stmt->SetData(0,s.requested);
                stmt->SetData(1,k.guid);
                tx->Append(stmt);
            }
            tx->Append(StringFormat("INSERT INTO cosmic_character_money_save_check(save_id,ok)"
                " VALUES ({},IF(({}),1,0))",s.saveId,
                ManagedCharacterAdmissionSql::Current(SettledFence(s))+" AND "+ClearSaveHolds(s,sharedRepairFixture)+" AND "+
                    ExactMoney(s,apply?s.requested:s.before)));
            return tx;
        }

        // Positive exact proof is required even if the SQL future returned
        // success. Do not infer no effect from missing journal or query error.
        static std::string Proof(ManagedMoneySave const& s,MutationOutcome outcome,bool sharedRepairFixture=false)
        {
            if (!Valid(s) || (outcome!=MutationOutcome::VerifiedCommit && outcome!=MutationOutcome::VerifiedNoEffect))
                throw std::invalid_argument("invalid managed money save proof");
            bool apply=outcome==MutationOutcome::VerifiedCommit;
            auto const& f=s.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_money_save j"
                " JOIN cosmic_character_money_save_check c ON c.save_id=j.save_id AND c.ok=1"
                " WHERE j.save_id={} AND j.guid={} AND j.account_id={} AND j.epoch={}"
                " AND j.prior_revision={} AND j.settled_revision={} AND j.claim_token=UNHEX('{}')"
                " AND j.outcome={} AND j.before_money={} AND j.requested_money={})",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,apply?1:2,s.before,s.requested)+
                " AND "+ManagedCharacterAdmissionSql::Current(SettledFence(s))+" AND "+ClearSaveHolds(s,sharedRepairFixture)+
                " AND "+ExactMoney(s,apply?s.requested:s.before);
        }

        static QueryCallback ReadProof(ManagedMoneySave const& s,MutationOutcome outcome,bool sharedRepairFixture=false)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(s,outcome,sharedRepairFixture)));
        }

        static bool DecodeProof(QueryResult row)
        {
            return row && row->GetRowCount()==1 && !row->Fetch()[0].IsNull() && row->Fetch()[0].Get<uint32>()==1;
        }
    };

    // Distinct journal: evidence that the exact transaction containing the
    // serializer payload committed, NOT proof of every individual row or
    // independent writer. Never use this as final-save/retirement evidence.
    struct ManagedFullSave
    {
        DurableCharacterFence fence;
        uint64 saveId;
        uint32 before;
        uint32 requested;
        // Exact captured canonical observation rows, empty = not supplied.
        // Pending observations, NOT verified natural/legacy progression.
        std::string bossObservation{};
        std::string questObservation{};
        // Original identity exists before native serialization; exact
        // postimage is filled by that same serializer, not by a later read.
        std::optional<ManagedCurrentPetSaveIdentity> currentPet{};
        std::optional<ManagedCurrentPetSaveImage> currentPetImage{};
        // Native attachment identity; not a persistent pet number.
        uint64 currentPetNativeGuid=0;
        // Set only after successful native final removal and serialization.
        bool currentPetRemovedForLogout=false;
    };

    class ManagedFullSaveSql
    {
    public:
        static bool ValidObservation(std::string const& bytes,uint32 account)
        {
            if (bytes.empty()) return true;
            if (bytes.size()>220 || !account) return false;
            std::string_view rest=bytes;
            for (unsigned i=0;i<20;++i)
            {
                auto end=rest.find(' ');
                if (end==std::string_view::npos || !end) return false;
                auto token=rest.substr(0,end);
                uint32 value=0;
                auto parsed=std::from_chars(token.data(),token.data()+token.size(),value);
                if (parsed.ec!=std::errc{} || parsed.ptr!=token.data()+token.size() ||
                    std::to_string(value)!=token ||
                    (i==0 && value!=1) || (i==1 && value!=account)) return false;
                rest.remove_prefix(end+1);
            }
            return rest.empty();
        }
        static bool Valid(ManagedFullSave const& s)
        {
            return ManagedCharacterSaveSql::Valid({s.fence,s.saveId,s.before,s.requested}) &&
                ValidObservation(s.bossObservation,s.fence.key.account) &&
                ValidObservation(s.questObservation,s.fence.key.account) &&
                bool(s.currentPet)==bool(s.currentPetNativeGuid) &&
                (!s.currentPetRemovedForLogout || bool(s.currentPetImage)) &&
                (!s.currentPet || (s.currentPet->Valid() && s.currentPet->owner==s.fence.key.guid)) &&
                (!s.currentPetImage || (s.currentPet && s.currentPetImage->Valid() &&
                    s.currentPetImage->MatchesIdentity(*s.currentPet)));
        }

        static bool CompletePayload(ManagedFullSave const& s,bool finalSave)
        {
            // Final current-pet payload is distinct from an ordinary
            // attached save. The native removal must have completed.
            return Valid(s) && bool(s.currentPet)==bool(s.currentPetImage) &&
                s.currentPetRemovedForLogout==(finalSave && bool(s.currentPet));
        }

        static std::string PetRows(ManagedFullSave const& s)
        {
            if (!CompletePayload(s,s.currentPetRemovedForLogout))
                throw std::invalid_argument("incomplete pet save payload");
            return s.currentPetImage?" AND "+s.currentPetImage->Rows():std::string{};
        }

        static std::string ObservationLiteral(std::string const& bytes)
        {
            // Only called after Valid(), which limits bytes to decimal and spaces.
            return bytes.empty()?"NULL":StringFormat("'{}'",bytes);
        }
        static std::string ObservationRows(ManagedFullSave const& s)
        {
            std::string result="1=1";
            auto append=[&](char const* source,std::string const& bytes)
            {
                if (!bytes.empty())
                    result+=StringFormat(" AND EXISTS (SELECT 1 FROM character_settings WHERE guid={} AND source='{}' AND HEX(data)=HEX('{}'))",
                        s.fence.key.guid,source,bytes);
            };
            append("ip_alt_observed_boss",s.bossObservation);
            append("ip_alt_observed_quest",s.questObservation);
            return result;
        }
        static CharacterDatabaseTransaction Begin(ManagedFullSave const& s,bool sharedRepairFixture=false,bool finalSave=false,
            bool nativeInventory=false)
        {
            if (!Valid(s) || s.currentPetImage || s.currentPetRemovedForLogout)
                throw std::invalid_argument("invalid managed full save");
            auto const& f=s.fence;
            auto const& k=f.key;
            ManagedMoneySave money{f,s.saveId,s.before,s.requested};
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,
                ManagedCharacterSaveSql::ClearSaveHolds(money,sharedRepairFixture || bool(s.currentPet)),
                ManagedCharacterSaveSql::ExactMoney(money,s.before)+
                    (s.currentPet?" AND "+s.currentPet->ExistingOwnerAndSlots():std::string{})));
            // Must immediately follow the CAS. Journal and payload are in
            // one transaction; no success on zero affected ownership rows.
            tx->Append(StringFormat("INSERT INTO cosmic_character_full_save(save_id,guid,account_id,epoch,"
                "prior_revision,settled_revision,claim_token,before_money,requested_money,boss_observation,quest_observation,save_kind,has_current_pet,inventory_count,ok)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},{},{},{},{},{},{},IF(ROW_COUNT()=1,0,NULL))",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,s.before,s.requested,
                ObservationLiteral(s.bossObservation),ObservationLiteral(s.questObservation),finalSave?2:1,s.currentPet?1:0,
                nativeInventory?"NULL":"0"));
            return tx;
        }
        static std::string Offline(ManagedFullSave const& s)
        {
            return StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND online=0)",
                s.fence.key.guid,s.fence.key.account);
        }

        static void Finish(CharacterDatabaseTransaction const& tx,ManagedFullSave const& s,bool sharedRepairFixture=false,bool finalSave=false)
        {
            if (!tx || !CompletePayload(s,finalSave)) throw std::invalid_argument("invalid full save completion");
            ManagedMoneySave money{s.fence,s.saveId,s.before,s.requested};
            auto next=ManagedCharacterSaveSql::SettledFence(money);
            // Only the exact ordered transaction may persist these rows.
            auto append=[&](char const* source,std::string const& bytes)
            {
                if (bytes.empty()) return;
                auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_REP_CHAR_SETTINGS);
                stmt->SetData(0,s.fence.key.guid);
                stmt->SetData(1,std::string(source));
                stmt->SetData(2,bytes);
                tx->Append(stmt);
            };
            append("ip_alt_observed_boss",s.bossObservation);
            append("ip_alt_observed_quest",s.questObservation);
            // NULL forces rollback if owner, purchase slot, gold or supplied evidence differs.
            tx->Append(StringFormat("UPDATE cosmic_character_full_save SET ok=IF(({}),1,NULL) WHERE save_id={} AND save_kind={} AND has_current_pet={} AND ok=0",
                ManagedCharacterAdmissionSql::Current(next)+" AND "+ManagedCharacterSaveSql::ClearSaveHolds(money,sharedRepairFixture || finalSave || bool(s.currentPet))+" AND "+
                    ManagedCharacterSaveSql::ExactMoney(money,s.requested)+" AND "+ObservationRows(s)+PetRows(s)+
                    " AND "+ManagedInventorySaveSql::FinishRows(s.saveId,s.fence.key.guid)+(finalSave?" AND "+Offline(s):std::string{}),s.saveId,finalSave?2:1,s.currentPet?1:0));
        }
        static std::string Receipt(ManagedFullSave const& s,bool finalSave=false)
        {
            if (!CompletePayload(s,finalSave))
                throw std::invalid_argument("invalid full save receipt");
            auto const& f=s.fence;
            auto const& k=f.key;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE save_id={} AND guid={} AND account_id={}"
                " AND epoch={} AND prior_revision={} AND settled_revision={} AND claim_token=UNHEX('{}')"
                " AND before_money={} AND requested_money={} AND boss_observation <=> {} AND quest_observation <=> {}"
                " AND save_kind={} AND has_current_pet={} AND ok=1)",
                s.saveId,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,s.before,s.requested,
                ObservationLiteral(s.bossObservation),ObservationLiteral(s.questObservation),finalSave?2:1,s.currentPet?1:0);
        }
        static std::string Proof(ManagedFullSave const& s,bool sharedRepairFixture=false,bool finalSave=false)
        {
            if (!CompletePayload(s,finalSave)) throw std::invalid_argument("invalid full save proof");
            ManagedMoneySave money{s.fence,s.saveId,s.before,s.requested};
            return Receipt(s,finalSave)+" AND "+ManagedCharacterAdmissionSql::Current(ManagedCharacterSaveSql::SettledFence(money))+
                " AND "+ManagedCharacterSaveSql::ClearSaveHolds(money,sharedRepairFixture || finalSave || bool(s.currentPet))+" AND "+ManagedCharacterSaveSql::ExactMoney(money,s.requested)+
                " AND "+ObservationRows(s)+PetRows(s)+" AND "+ManagedInventorySaveSql::Rows(s.saveId,s.fence.key.guid)+
                (finalSave?" AND "+Offline(s):std::string{});
        }
        static QueryCallback ReadProof(ManagedFullSave const& s,bool sharedRepairFixture=false,bool finalSave=false)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(s,sharedRepairFixture,finalSave)));
        }

        // Stopped-realm recovery is deliberately restricted to explicit
        // final, non-pet receipts. A former ordinary save, a missing
        // receipt, or a pet image that exists only in lost memory cannot
        // be reconstructed from the current database and called final.
        static std::string StoppedFinalRecoveryGuard(ManagedFullSave const& s,bool retired=false)
        {
            if (!CompletePayload(s,true) || s.currentPet)
                throw std::invalid_argument("unsupported stopped final save");
            auto const& f=s.fence;
            auto const& k=f.key;
            // Require all outstanding module intents to be resolved
            // independently. No recovery authority is inferred from a
            // missing active slot or from the offline flag alone.
            auto release=retired?std::string("1=1"):
                StringFormat("NOT EXISTS (SELECT 1 FROM cosmic_character_owner_release WHERE epoch={})",f.epoch);
            return release+StringFormat(
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_owner_epoch WHERE guid={} AND epoch>{})"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_full_save WHERE epoch={} AND settled_revision>{})"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_money_save WHERE epoch={} AND settled_revision>={})"
                " AND NOT EXISTS (SELECT 1 FROM cosmic_character_reference_change WHERE epoch={} AND settled_revision>={})"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_allocation_intent WHERE state NOT IN (1,2) OR state IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_settlement_intent WHERE state NOT IN (1,2) OR state IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_semi_pending_item)"
                " AND EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM naxx_challenge_payment_attempt WHERE guid={}"
                " AND (resolution NOT IN (1,2,3) OR resolution IS NULL OR open_guid IS NOT NULL))",
                k.guid,f.epoch,f.epoch,f.revision+1,f.epoch,f.revision+1,f.epoch,f.revision+1,
                k.guid,k.account,k.guid);
        }

        // Read-only inspection of an operator-specified original identity.
        // No guessing the latest save, synthesizing an image or replaying
        // the original mutation. Caller must independently stop all realm
        // and external writers; this reader grants no execution authority.
        static std::optional<ManagedFullSave> ReadStoppedFinalSave(
            DurableCharacterFence const& original,uint64 saveId)
        {
            if (!ManagedCharacterSaveSql::Valid({original,saveId,0,0}) ||
                !ManagedCharacterAdmissionSql::HasColdStartSchema() ||
                !ManagedCharacterAdmissionSql::HasStoppedFinalRecoverySchema())
                return std::nullopt;
            auto const& k=original.key;
            auto row=CharacterDatabase.Query(
                "SELECT before_money,requested_money,COALESCE(boss_observation,''),COALESCE(quest_observation,'')"
                " FROM cosmic_character_full_save WHERE save_id={} AND guid={} AND account_id={}"
                " AND epoch={} AND prior_revision={} AND settled_revision={} AND claim_token=UNHEX('{}')"
                " AND save_kind=2 AND has_current_pet=0 AND ok=1",
                saveId,k.guid,k.account,original.epoch,original.revision,original.revision+1,k.token);
            if (!row || row->GetRowCount()!=1 || row->GetFieldCount()!=4) return std::nullopt;
            auto* fields=row->Fetch();
            for (unsigned i=0;i<4;++i) if (fields[i].IsNull()) return std::nullopt;
            ManagedFullSave s{original,saveId,fields[0].Get<uint32>(),fields[1].Get<uint32>(),
                fields[2].Get<std::string>(),fields[3].Get<std::string>()};
            if (!CompletePayload(s,true)) return std::nullopt;
            auto proof=CharacterDatabase.Query("SELECT IF(({} AND {}),1,0)",
                Proof(s,true,true),StoppedFinalRecoveryGuard(s));
            if (!proof || proof->GetRowCount()!=1 || proof->GetFieldCount()!=1 ||
                proof->Fetch()[0].IsNull() || proof->Fetch()[0].Get<uint32>()!=1)
                return std::nullopt;
            return s;
        }

        struct StoppedFinalDisposition
        {
            std::string precondition;
            CharacterDatabaseTransaction transaction;
            std::string proof;
        };

        // Build-only, reviewable candidate. No runtime caller or executor.
        // Exact original receipt is re-read, not supplied as arbitrary SQL.
        // The eventual executor must enforce external stopped-realm
        // exclusivity and one attempt with positive postcondition.
        static std::optional<StoppedFinalDisposition> BuildStoppedFinalDisposition(
            DurableCharacterFence const& original,uint64 saveId)
        {
            auto saved=ReadStoppedFinalSave(original,saveId);
            if (!saved) return std::nullopt;
            return StoppedFinalDisposition{
                Proof(*saved,true,true)+" AND "+StoppedFinalRecoveryGuard(*saved),
                BuildFinalRetirement(*saved,true),
                FinalRetirementProof(*saved)+" AND "+StoppedFinalRecoveryGuard(*saved,true)};
        }

    private:
        friend class ManagedCharacterCoordinator;
        // Caller owns the closing lease and exact original final receipt.
        // No self-select of the DELETE target, and no inference from an
        // offline flag alone. Require both module holds to remain clear.
        static CharacterDatabaseTransaction BuildFinalRetirement(ManagedFullSave const& s,bool stoppedRecovery=false)
        {
            if (!CompletePayload(s,true) || (stoppedRecovery && s.currentPet)) throw std::invalid_argument("invalid final retirement");
            ManagedMoneySave money{s.fence,s.saveId,s.before,s.requested};
            auto next=ManagedCharacterSaveSql::SettledFence(money);
            auto const& k=next.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("DELETE FROM cosmic_character_owner_active WHERE guid={} AND account_id={}"
                " AND epoch={} AND revision={} AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={}"
                " AND e.guid={} AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {} AND {} AND {} AND {}",
                k.guid,k.account,next.epoch,next.revision,next.epoch,k.guid,k.account,k.token,
                Receipt(s,true),ManagedCharacterSaveSql::ClearSaveHolds(money,true),
                ManagedCharacterSaveSql::ExactMoney(money,s.requested),
                ObservationRows(s)+PetRows(s)+" AND "+ManagedInventorySaveSql::Rows(s.saveId,s.fence.key.guid),
                Offline(s)+(stoppedRecovery?" AND "+StoppedFinalRecoveryGuard(s):std::string{})));
            tx->Append(StringFormat("INSERT INTO cosmic_character_owner_release(epoch,guid,account_id,final_revision)"
                " VALUES ({},{},{},IF(ROW_COUNT()=1,{},NULL))",
                next.epoch,k.guid,k.account,next.revision));
            return tx;
        }

    public:
        static std::string FinalRetirementProof(ManagedFullSave const& s)
        {
            if (!CompletePayload(s,true)) throw std::invalid_argument("invalid final retirement proof");
            ManagedMoneySave money{s.fence,s.saveId,s.before,s.requested};
            return ManagedCharacterAdmissionSql::Retired(ManagedCharacterSaveSql::SettledFence(money))+
                " AND "+Receipt(s,true)+" AND "+ManagedCharacterSaveSql::ClearSaveHolds(money,true)+
                " AND "+ManagedCharacterSaveSql::ExactMoney(money,s.requested)+" AND "+ObservationRows(s)+PetRows(s)+
                " AND "+ManagedInventorySaveSql::Rows(s.saveId,s.fence.key.guid)+" AND "+Offline(s);
        }
    };

    // Free preference-only change. Manual selection remains unavailable
    // until an authoritative reference eligibility reader exists.
    struct ManagedReferenceChange
    {
        DurableCharacterFence fence;
        uint64 operation;
        uint64 priorPreferenceRevision; // zero = successfully verified absent row
        uint8 priorMode;
        uint32 priorReference;
        uint8 requestedMode; // 0 automatic / 2 unlinked
    };

    class ManagedReferenceChangeSql
    {
    public:
        static bool Valid(ManagedReferenceChange const& p)
        {
            return ManagedCharacterAdmissionSql::Valid(p.fence) && p.operation &&
                p.fence.revision<std::numeric_limits<uint64>::max() &&
                p.priorPreferenceRevision<std::numeric_limits<uint64>::max() &&
                (p.requestedMode==0 || p.requestedMode==2) &&
                ((!p.priorPreferenceRevision && !p.priorMode && !p.priorReference) ||
                 (p.priorPreferenceRevision && p.priorMode<=2 &&
                  ((p.priorMode==1 && p.priorReference && p.priorReference!=p.fence.key.guid) ||
                   (p.priorMode!=1 && !p.priorReference))));
        }
        static bool Same(ManagedReferenceChange const& a,ManagedReferenceChange const& b)
        {
            return a.fence.key.guid==b.fence.key.guid && a.fence.key.account==b.fence.key.account &&
                a.fence.key.token==b.fence.key.token && a.fence.epoch==b.fence.epoch &&
                a.fence.revision==b.fence.revision && a.operation==b.operation &&
                a.priorPreferenceRevision==b.priorPreferenceRevision && a.priorMode==b.priorMode &&
                a.priorReference==b.priorReference && a.requestedMode==b.requestedMode;
        }

        // Bounded candidate reference-journal identity derived from the
        // non-reused durable owner epoch and original revision. Refuse
        // overflow rather than truncate; not a general purchase allocator.
        static std::optional<uint64> ReferenceOperation(DurableCharacterFence const& f)
        {
            if (!ManagedCharacterAdmissionSql::Valid(f) || f.epoch>std::numeric_limits<uint32>::max() ||
                f.revision>std::numeric_limits<uint32>::max()) return std::nullopt;
            return (f.epoch<<32)|f.revision;
        }

        static std::string ExactPreference(ManagedReferenceChange const& p,bool after)
        {
            auto guid=p.fence.key.guid;
            if (!after && !p.priorPreferenceRevision)
                return StringFormat("NOT EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={})",guid);
            auto mode=after?p.requestedMode:p.priorMode;
            auto revision=p.priorPreferenceRevision+(after?1:0);
            auto reference=!after && p.priorMode==1
                ? StringFormat("reference_guid={}",p.priorReference):"reference_guid IS NULL";
            return StringFormat("EXISTS (SELECT 1 FROM ip_alt_reference WHERE buyer_guid={} AND mode={} AND revision={} AND {})",
                guid,static_cast<unsigned>(mode),revision,reference);
        }
        static std::string ActiveBuyer(ManagedReferenceChange const& p,bool sharedOwner=false)
        {
            auto guard=StringFormat("EXISTS (SELECT 1 FROM characters WHERE guid={} AND account={} AND deleteDate IS NULL)"
                " AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={})",
                p.fence.key.guid,p.fence.key.account,p.fence.key.guid);
            if (sharedOwner)
                guard+=" AND "+ManagedCharacterAdmissionSql::ClearSharedChallengeHold(p.fence.key.guid);
            return guard;
        }
        static CharacterDatabaseTransaction Build(ManagedReferenceChange const& p,bool sharedOwner=false)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid free reference change");
            auto const& f=p.fence;
            auto const& k=f.key;
            auto tx=CharacterDatabase.BeginTransaction();
            tx->Append(StringFormat("UPDATE cosmic_character_owner_active SET revision=revision+1"
                " WHERE guid={} AND account_id={} AND epoch={} AND revision={}"
                " AND EXISTS (SELECT 1 FROM cosmic_character_owner_epoch e WHERE e.epoch={} AND e.guid={}"
                " AND e.account_id={} AND e.claim_token=UNHEX('{}')) AND {} AND {}",
                k.guid,k.account,f.epoch,f.revision,f.epoch,k.guid,k.account,k.token,ActiveBuyer(p,sharedOwner),ExactPreference(p,false)));
            tx->Append(StringFormat("INSERT INTO cosmic_character_reference_change(operation_id,guid,account_id,epoch,"
                "prior_revision,settled_revision,claim_token,prior_preference_revision,prior_mode,prior_reference,requested_mode,ok)"
                " VALUES ({},{},{},{},{},{},UNHEX('{}'),{},{},{},{},IF(ROW_COUNT()=1,0,NULL))",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.priorPreferenceRevision,
                static_cast<unsigned>(p.priorMode),p.priorReference,static_cast<unsigned>(p.requestedMode)));
            if (!p.priorPreferenceRevision)
                tx->Append(StringFormat("INSERT INTO ip_alt_reference(buyer_guid,mode,reference_guid,revision)"
                    " VALUES ({},{},NULL,1)",k.guid,static_cast<unsigned>(p.requestedMode)));
            else
                tx->Append(StringFormat("UPDATE ip_alt_reference SET mode={},reference_guid=NULL,revision=revision+1"
                    " WHERE buyer_guid={} AND revision={}",static_cast<unsigned>(p.requestedMode),k.guid,p.priorPreferenceRevision));
            auto next=f; ++next.revision;
            tx->Append(StringFormat("UPDATE cosmic_character_reference_change SET ok=IF(({}),1,NULL) WHERE operation_id={} AND ok=0",
                ManagedCharacterAdmissionSql::Current(next)+" AND "+ActiveBuyer(p,sharedOwner)+" AND "+ExactPreference(p,true),p.operation));
            return tx;
        }
        static std::string Proof(ManagedReferenceChange const& p,bool sharedOwner=false)
        {
            if (!Valid(p)) throw std::invalid_argument("invalid reference proof");
            auto const& f=p.fence; auto const& k=f.key;
            auto next=f; ++next.revision;
            return StringFormat("EXISTS (SELECT 1 FROM cosmic_character_reference_change WHERE operation_id={} AND guid={} AND account_id={}"
                " AND epoch={} AND prior_revision={} AND settled_revision={} AND claim_token=UNHEX('{}')"
                " AND prior_preference_revision={} AND prior_mode={} AND prior_reference={} AND requested_mode={} AND ok=1)",
                p.operation,k.guid,k.account,f.epoch,f.revision,f.revision+1,k.token,p.priorPreferenceRevision,
                static_cast<unsigned>(p.priorMode),p.priorReference,static_cast<unsigned>(p.requestedMode))+
                " AND "+ManagedCharacterAdmissionSql::Current(next)+" AND "+ActiveBuyer(p,sharedOwner)+" AND "+ExactPreference(p,true);
        }
        static QueryCallback ReadProof(ManagedReferenceChange const& p,bool sharedOwner=false)
        {
            return CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",Proof(p,sharedOwner)));
        }
    };
}
