// CosmicCuddle - exact native current-pet serializer image.
// Preparation/readback only. No writer, activation or recovery authority.
#pragma once
#include "DatabaseEnv.h"
#include <array>
#include <set>
#include <tuple>
#include <vector>
#include <string>
#include <stdexcept>

namespace Acore::CharacterWriteOrdering
{
    struct ManagedCurrentPetSaveIdentity
    {
        uint32 owner=0,id=0,entry=0,type=0;
        bool Valid() const { return owner && id && entry && type<=1; }
        std::string ExistingOwnerAndSlots() const
        {
            if (!Valid()) throw std::invalid_argument("invalid current pet identity");
            // SUMMON_PET=0, HUNTER_PET=1, current slot=0, last stable=4
            return StringFormat("EXISTS (SELECT 1 FROM character_pet WHERE id={} AND owner={} AND slot=0 AND entry={} AND PetType={})"
                " AND NOT EXISTS (SELECT 1 FROM character_pet WHERE owner={} AND id<>{} AND (slot=0{}))",
                id,owner,entry,type,owner,id,type==1?" OR slot>4":"");
        }
    };

    struct ManagedCurrentPetSaveImage
    {
        uint32 owner=0,id=0,entry=0,model=0,createdBySpell=0,type=0,level=0,
            experience=0,react=0,renamed=0,health=0,mana=0,happiness=0,savedAt=0;
        std::string name,actionBar;
        struct Spell { uint32 id,active; };
        struct Cooldown { uint32 id,category,time; };
        struct Aura
        {
            uint64 caster;
            uint32 spell,effectMask,recalculateMask,stack;
            std::array<int32,3> amount,base;
            int32 maximum,remaining;
            int64 charges;
        };
        std::vector<Spell> spells;
        std::vector<Cooldown> cooldowns;
        std::vector<Aura> auras;

        bool Valid() const
        {
            if (!owner || !id || !entry || type>1 || !level || level>255 ||
                react>255 || renamed>1 || !savedAt || name.empty() || name.size()>84 ||
                actionBar.size()>4096 || spells.size()>1024 || cooldowns.size()>1024 || auras.size()>1024)
                return false;
            std::set<uint32> spellKeys,cooldownKeys;
            std::set<std::tuple<uint64,uint32,uint32>> auraKeys;
            for (auto const& s:spells)
                if (!s.id || s.active>255 || !spellKeys.insert(s.id).second) return false;
            for (auto const& c:cooldowns)
                if (!c.id || !c.time || !cooldownKeys.insert(c.id).second) return false;
            for (auto const& a:auras)
                if (!a.spell || !a.effectMask || a.effectMask>7 || a.recalculateMask>7 ||
                    (a.recalculateMask & ~a.effectMask) || !a.stack || a.stack>255 ||
                    a.charges<0 || a.charges>255 ||
                    !auraKeys.emplace(a.caster,a.spell,a.effectMask).second) return false;
            return true;
        }

        static std::string Hex(std::string const& text)
        {
            static constexpr char digits[]="0123456789ABCDEF";
            std::string result;
            result.reserve(text.size()*2);
            for (unsigned char c:text) { result+=digits[c>>4]; result+=digits[c&15]; }
            return result;
        }

        // Narrow existing-current-pet case: refuse a recycled ID now
        // owned by another character, an absent row or unexpected slot
        // cleanup. Not a complete preimage/producer exclusion attestation.
        std::string ExistingOwnerAndSlots() const
        {
            if (!Valid()) throw std::invalid_argument("invalid current pet image");
            return ManagedCurrentPetSaveIdentity{owner,id,entry,type}.ExistingOwnerAndSlots();
        }

        bool MatchesIdentity(ManagedCurrentPetSaveIdentity const& original) const
        {
            return original.Valid() && owner==original.owner && id==original.id &&
                entry==original.entry && type==original.type;
        }

        // Exact persisted postimage; count checks exclude surplus child
        // rows and unique keys prevent duplicated expected entries.
        // Strings are hex-encoded; no caller-authored SQL fragment.
        std::string Rows() const
        {
            if (!Valid()) throw std::invalid_argument("invalid current pet image");
            auto proof=ExistingOwnerAndSlots()+StringFormat(
                " AND EXISTS (SELECT 1 FROM character_pet WHERE id={} AND owner={} AND entry={} AND modelid={} AND CreatedBySpell={}"
                " AND PetType={} AND level={} AND exp={} AND Reactstate={} AND HEX(name)='{}' AND renamed={} AND slot=0"
                " AND curhealth={} AND curmana={} AND curhappiness={} AND savetime={} AND HEX(abdata)='{}')",
                id,owner,entry,model,createdBySpell,type,level,experience,react,Hex(name),renamed,
                health,mana,happiness,savedAt,Hex(actionBar));
            proof+=StringFormat(" AND (SELECT COUNT(*) FROM pet_spell WHERE guid={})={} AND"
                " (SELECT COUNT(*) FROM pet_spell_cooldown WHERE guid={})={} AND"
                " (SELECT COUNT(*) FROM pet_aura WHERE guid={})={}",
                id,spells.size(),id,cooldowns.size(),id,auras.size());
            for (auto const& s:spells)
                proof+=StringFormat(" AND EXISTS (SELECT 1 FROM pet_spell WHERE guid={} AND spell={} AND active={})",id,s.id,s.active);
            for (auto const& c:cooldowns)
                proof+=StringFormat(" AND EXISTS (SELECT 1 FROM pet_spell_cooldown WHERE guid={} AND spell={} AND category={} AND time={})",
                    id,c.id,c.category,c.time);
            for (auto const& a:auras)
                proof+=StringFormat(" AND EXISTS (SELECT 1 FROM pet_aura WHERE guid={} AND casterGuid={} AND spell={} AND effectMask={}"
                    " AND recalculateMask={} AND stackCount={} AND amount0={} AND amount1={} AND amount2={}"
                    " AND base_amount0={} AND base_amount1={} AND base_amount2={} AND maxDuration={} AND remainTime={} AND remainCharges={})",
                    id,a.caster,a.spell,a.effectMask,a.recalculateMask,a.stack,
                    a.amount[0],a.amount[1],a.amount[2],a.base[0],a.base[1],a.base[2],a.maximum,a.remaining,a.charges);
            return proof;
        }
    };
}
