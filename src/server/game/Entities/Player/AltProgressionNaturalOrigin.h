// CosmicCuddle: typed origin observations; these are NOT earned authority.
#pragma once
#include <cstdint>
#include <array>
#include <optional>
#include <string>
#include <vector>

#define COSMIC_ALT_NATURAL_ORIGIN_API_VERSION 1

namespace Acore::AltProgressionNaturalOrigin
{
    enum class Path : std::uint8_t
    {
        Unknown, ClientQuestTurnIn, AdministrativeQuestReward, RewardedCreatureKill, AdministrativeKill, ClientQuestAccept, RewardedQuestKillCredit, CthunTerminalCredit, ClientQuestBeforeSave
    };
    enum class Kind : std::uint8_t { Quest, Encounter };
    // Reviewed representative sources only: IP aq_war.sql (Nokhor),
    // temple_of_ahnqiraj.h (C'Thun eye/body and DATA_CTHUN).
    // Direct administrative interventions are refused in protected mode;
    // not proof of all spell/script/instance or external writer exclusion.
    constexpr bool BlocksAdministrativeCreatureDamage(bool protectedMode,
        std::uint32_t map,std::uint32_t entry,std::uint32_t originalEntry)
    {
        if (!protectedMode) return false;
        auto protectedEntry=[map](std::uint32_t e)
        {
            return (map==1 && e==15818) ||
                (map==531 && (e==15589 || e==15727));
        };
        return protectedEntry(entry) || protectedEntry(originalEntry);
    }
    constexpr bool BlocksAdministrativeEncounterState(bool protectedMode,
        std::uint32_t map,std::uint32_t encounter)
    {
        // InstanceScript boss index, NOT DBC encounter credit ID 717.
        return protectedMode && map==531 && encounter==8;
    }
    // Raw facts at the validated manual accept boundary. They are not a
    // commissioned baseline or evidence of subsequent item acquisition.
    struct QuestAcceptFacts
    {
        bool priorStatusAbsent=false,priorLogAbsent=false,priorRewardAbsent=false;
        bool priorObjectiveRowAbsent=false,activeIncompleteAfter=false;
        bool objectiveRowAfter=false,exploredAfter=false;
        std::uint32_t playerCreditAfter=0;
        std::array<std::uint32_t,6> requiredItemIds{},requiredItemCounts{},itemsOwnedBefore{},itemCreditAfter{};
        std::array<std::int32_t,4> requiredNpcOrGo{};
        std::array<std::uint32_t,4> requiredNpcOrGoCounts{},npcOrGoCreditAfter{};
        bool reputationObjective=false,moneyObjective=false,sourceSpell=false;
    };
    struct QuestKillFacts
    {
        std::uint32_t creatureEntry=0;
        std::uint8_t objectiveIndex=0;
        std::uint32_t previousCount=0,currentCount=0,requiredCount=0;
    };
    // Only the source-reviewed representative route, not a global rule.
    constexpr bool IsNokhorCredit(std::uint32_t quest,std::uint32_t entry,
        std::uint32_t actualEntry,std::uint8_t objective,std::uint32_t before,
        std::uint32_t after,std::uint32_t required)
    {
        return quest==108744 && entry==15818 && actualEntry==15818 &&
            objective==0 && before==0 && after==1 && required==1;
    }
    // Bounded correlation of the exact direct native credit call. No
    // assertion of fresh attempt, canonical spawn or intervention history.
    class QuestCreditScope
    {
        inline static thread_local QuestCreditScope* current=nullptr;
        QuestCreditScope* const previous=current;
        void const* const recipient;
        std::uint64_t const victimGuid;
        bool const ordinary;
        std::optional<QuestKillFacts> facts;
    public:
        QuestCreditScope(void const* r,std::uint64_t v,Path path)
            :recipient(r),victimGuid(v),ordinary(path==Path::RewardedCreatureKill)
        { current=this; }
        ~QuestCreditScope() { current=previous; }
        QuestCreditScope(QuestCreditScope const&)=delete;
        QuestCreditScope& operator=(QuestCreditScope const&)=delete;
        static void Record(void const* r,std::uint64_t v,std::uint32_t quest,
            std::uint32_t entry,std::uint32_t actualEntry,std::uint8_t objective,
            std::uint32_t before,std::uint32_t after,std::uint32_t required)
        {
            if (current && current->ordinary && r && v && current->recipient==r &&
                current->victimGuid==v && !current->facts &&
                IsNokhorCredit(quest,entry,actualEntry,objective,before,after,required))
                current->facts=QuestKillFacts{actualEntry,objective,before,after,required};
        }
        std::optional<QuestKillFacts> Facts() const { return facts; }
    };
    // Transient source facts, not a durable occurrence identity.
    struct CthunStart
    {
        std::uint64_t eyeGuid=0,bodyGuid=0;
        std::uint32_t eyeSpawn=0,bodySpawn=0,map=0,instance=0,difficulty=0;
        bool Valid() const
        { return eyeGuid && bodyGuid && eyeGuid!=bodyGuid && eyeSpawn && bodySpawn && map==531 && instance; }
    };
    // Source-matched candidate spawn identity. IP aq_war.sql blob
    // 3ad52544d82b384c150712c11b4917da7a813232, @CGUID=650000,
    // @IPPPHASE=65536, rows +123/+128/+133. Compare persisted spawn
    // placement, NOT the creature's moving combat position. Never treat
    // this as proof of intervention exclusion or installed SQL integrity.
    struct NokhorSpawnFacts
    {
        std::uint64_t spawn=0;
        std::uint32_t entry=0,originalEntry=0,dataEntry=0,map=0,phase=0,spawnMask=0;
        float x=0,y=0,z=0,orientation=0;
        bool dbData=false,summoned=false;
        bool operator==(NokhorSpawnFacts const& o) const
        {
            return spawn==o.spawn && entry==o.entry && originalEntry==o.originalEntry &&
                dataEntry==o.dataEntry && map==o.map && phase==o.phase && spawnMask==o.spawnMask &&
                x==o.x && y==o.y && z==o.z && orientation==o.orientation &&
                dbData==o.dbData && summoned==o.summoned;
        }
    };
    inline bool IsReviewedNokhorSpawn(NokhorSpawnFacts const& s)
    {
        if (s.entry!=15818 || s.originalEntry!=15818 || s.dataEntry!=15818 ||
            s.map!=1 || s.phase!=65536 || s.spawnMask!=1 || !s.dbData || s.summoned)
            return false;
        struct Placement {std::uint64_t spawn; float x,y,z,o;};
        constexpr std::array<Placement,3> placements{{
            {650123,-7644.985840f,1422.093628f,3.326948f,5.378395f},
            {650128,-7830.405273f,851.316223f,-4.844313f,4.929938f},
            {650133,-6322.091797f,738.599060f,8.332182f,2.500710f}
        }};
        auto near=[](float a,float b){return a>=b-0.001f && a<=b+0.001f;};
        for (auto const& p:placements)
            if (s.spawn==p.spawn && near(s.x,p.x) && near(s.y,p.y) &&
                near(s.z,p.z) && near(s.orientation,p.o)) return true;
        return false;
    }
    // Same-attachment ordered raw route facts. Not a durable attempt,
    // canonical spawn, commissioned baseline or intervention certificate.
    struct NokhorTrailFacts
    {
        std::uint64_t epoch=0,acceptGiver=0,creditedVictim=0,creditedSpawn=0;
    };
    struct Observation
    {
        Path path=Path::Unknown;
        Kind kind=Kind::Quest;
        std::uint32_t guid=0,account=0,milestoneId=0;
        std::uint64_t sourceGuid=0;
        std::uint32_t map=0,instance=0;
        bool normalRecipient=false,recipientEligible=false;
        std::optional<QuestAcceptFacts> questAccept{};
        std::uint32_t sourceEntry=0;
        std::optional<QuestKillFacts> questKill{};
        std::optional<CthunStart> cthunStart{};
        std::optional<NokhorTrailFacts> nokhorTrail{};
        std::optional<NokhorSpawnFacts> nokhorSpawn{};
    };
    constexpr bool IsQuestMilestone(std::uint32_t id)
    {
        return id==8743 || id==108743 || id==108744 || id==10259;
    }
    constexpr bool IsBossMilestone(std::uint32_t id)
    {
        switch (id)
        {
            case 11502: case 301000: case 11583: case 15727: case 351019:
            case 15690: case 19622: case 22917: case 25315: case 15990:
            case 33288: case 34564: case 36597: case 39863: return true;
            default: return false;
        }
    }
    // Scoped immediate-path context; never persistent evidence. Nested kills
    // replace/restore the context; exact victim and reward leader must match.
    inline thread_local bool administrativeKill=false;
    class AdministrativeKillScope
    {
        bool const previous=administrativeKill;
    public:
        AdministrativeKillScope() { administrativeKill=true; }
        ~AdministrativeKillScope() { administrativeKill=previous; }
        AdministrativeKillScope(AdministrativeKillScope const&)=delete;
        AdministrativeKillScope& operator=(AdministrativeKillScope const&)=delete;
    };
    class RewardScope
    {
        inline static thread_local RewardScope const* current=nullptr;
        RewardScope const* const previous=current;
        void const* const victim;
        void const* const leader;
        Path const path;
    public:
        RewardScope(void const* v,void const* l,bool normalActor,bool privilegedActor)
            : victim(v),leader(l),path(administrativeKill || privilegedActor ? Path::AdministrativeKill :
                normalActor ? Path::RewardedCreatureKill : Path::Unknown) { current=this; }
        ~RewardScope() { current=previous; }
        RewardScope(RewardScope const&)=delete;
        RewardScope& operator=(RewardScope const&)=delete;
        static Path Match(void const* v,void const* l)
        {
            return current && v && l && current->victim==v && current->leader==l ? current->path : Path::Unknown;
        }
    };
    // This is only an observation of the immediate path, not proof of how
    // objectives were completed or the encounter was created/modified.
    constexpr bool IsOrdinaryPathCandidate(Observation const& o)
    {
        if (!o.guid || !o.account || !o.milestoneId || !o.sourceGuid ||
            !o.normalRecipient || !o.recipientEligible) return false;
        if (o.kind==Kind::Quest)
            return o.path==Path::ClientQuestTurnIn && IsQuestMilestone(o.milestoneId);
        return o.kind==Kind::Encounter && o.path==Path::RewardedCreatureKill && IsBossMilestone(o.milestoneId);
    }
    // Correlate only the exact native death and its individually observed
    // reward recipients. Nested deaths mask the outer stack context.
    class CthunDeathScope
    {
    public:
        struct Recipient { std::uint64_t rawGuid; Observation credit; };
    private:
        inline static thread_local CthunDeathScope* current=nullptr;
        CthunDeathScope* const previous=current;
        void const* const victim;
        std::vector<Recipient> recipients;
        bool invalid=false,terminal=false;
    public:
        explicit CthunDeathScope(void const* v):victim(v) {current=this;}
        ~CthunDeathScope() {current=previous;}
        CthunDeathScope(CthunDeathScope const&)=delete;
        CthunDeathScope& operator=(CthunDeathScope const&)=delete;
        static void Capture(void const* v,std::uint64_t rawGuid,Observation const& o)
        {
            auto* s=current;
            if (!s || !v || s->victim!=v || s->invalid || s->terminal || !rawGuid ||
                !IsOrdinaryPathCandidate(o) || o.kind!=Kind::Encounter ||
                o.milestoneId!=15727 || o.map!=531 || !o.instance) return;
            for (auto const& r:s->recipients)
                if (r.rawGuid==rawGuid || r.credit.guid==o.guid) {s->invalid=true;return;}
            // Candidate diagnostic bound; do not truncate the captured set.
            if (s->recipients.size()>=40) {s->invalid=true;return;}
            s->recipients.push_back({rawGuid,o});
        }
        static void Finish(void const* v,CthunStart const& start,
            std::uint64_t bodyGuid,std::uint32_t bodySpawn,std::uint32_t map,
            std::uint32_t instance,std::uint32_t difficulty,bool transitioned)
        {
            auto* s=current;
            if (!s || !v || s->victim!=v || s->invalid || s->terminal ||
                !transitioned || !start.Valid() || start.bodyGuid!=bodyGuid ||
                start.bodySpawn!=bodySpawn || start.map!=map ||
                start.instance!=instance || start.difficulty!=difficulty) return;
            for (auto const& r:s->recipients)
                if (r.credit.sourceGuid!=bodyGuid || r.credit.map!=map ||
                    r.credit.instance!=instance) {s->invalid=true;return;}
            for (auto& r:s->recipients)
            {
                r.credit.path=Path::CthunTerminalCredit;
                r.credit.sourceEntry=15727;
                r.credit.cthunStart=start;
            }
            s->terminal=true;
        }
        std::vector<Recipient> const* Completed() const
        {return terminal && !invalid ? &recipients : nullptr;}
    };
    // Bounded native sequence: only the actual validated manual acceptance,
    // exact native counter increment, and original turn-in may correlate.
    // Owner and quest mutation invalidation are supplied by Player.
    class NokhorTrail
    {
        std::uint32_t guid=0,account=0;
        NokhorTrailFacts facts{};
    public:
        void Reset() {guid=account=0;facts={};}
        bool Accept(Observation const& o,std::uint64_t epoch)
        {
            Reset();
            if (!epoch || !o.guid || !o.account || o.path!=Path::ClientQuestAccept ||
                o.kind!=Kind::Quest || o.milestoneId!=108744 || o.sourceEntry!=15693 ||
                !o.sourceGuid || o.map!=1 || o.instance || !o.normalRecipient || !o.questAccept)
                return false;
            auto const& f=*o.questAccept;
            if (!f.priorStatusAbsent || !f.priorLogAbsent || !f.priorRewardAbsent ||
                !f.priorObjectiveRowAbsent || !f.activeIncompleteAfter || !f.objectiveRowAfter ||
                f.exploredAfter || f.playerCreditAfter || f.reputationObjective || f.moneyObjective || f.sourceSpell ||
                f.requiredNpcOrGo[0]!=15818 || f.requiredNpcOrGoCounts[0]!=1)
                return false;
            for (std::size_t i=0;i<f.requiredItemIds.size();++i)
                if (f.requiredItemIds[i] || f.requiredItemCounts[i] || f.itemsOwnedBefore[i] || f.itemCreditAfter[i])
                    return false;
            for (std::size_t i=0;i<f.requiredNpcOrGo.size();++i)
                if (f.npcOrGoCreditAfter[i] || (i && (f.requiredNpcOrGo[i] || f.requiredNpcOrGoCounts[i])))
                    return false;
            guid=o.guid;account=o.account;facts={epoch,o.sourceGuid,0};
            return true;
        }
        bool Credit(Observation const& o,std::uint64_t epoch)
        {
            if (!facts.epoch || facts.creditedVictim || epoch!=facts.epoch ||
                o.guid!=guid || o.account!=account || o.path!=Path::RewardedQuestKillCredit ||
                o.kind!=Kind::Quest || o.milestoneId!=108744 || o.sourceEntry!=15818 ||
                !o.sourceGuid || o.map!=1 || o.instance || !o.normalRecipient || !o.recipientEligible ||
                !o.nokhorSpawn || !IsReviewedNokhorSpawn(*o.nokhorSpawn) ||
                !o.questKill || !IsNokhorCredit(o.milestoneId,o.sourceEntry,o.questKill->creatureEntry,
                    o.questKill->objectiveIndex,o.questKill->previousCount,o.questKill->currentCount,o.questKill->requiredCount))
            {Reset();return false;}
            facts.creditedVictim=o.sourceGuid;
            facts.creditedSpawn=o.nokhorSpawn->spawn;
            return true;
        }
        std::optional<NokhorTrailFacts> Take(Observation const& o,std::uint64_t epoch)
        {
            auto const saved=facts;
            bool const valid=saved.epoch && saved.creditedVictim && saved.creditedSpawn && saved.epoch==epoch &&
                o.guid==guid && o.account==account && o.path==Path::ClientQuestBeforeSave &&
                o.kind==Kind::Quest && o.milestoneId==108744 && o.sourceEntry==15693 &&
                o.sourceGuid==saved.acceptGiver && o.map==1 && !o.instance &&
                o.normalRecipient && o.recipientEligible;
            Reset(); // one shot, including mismatched or replayed turn-in
            return valid?std::optional<NokhorTrailFacts>{saved}:std::nullopt;
        }
    };
    // A path observation has no durable objective/encounter provenance.
    // No caller can promote it to earned authority, even after restart.
    constexpr bool MayCertify(Observation const&) { return false; }

    // Forward-only candidate transport. These types describe the shape of
    // proof from a future trusted producer/persistence boundary. A valid
    // shape is NOT proof that the supplied facts occurred. No caller,
    // allocator, commissioning or authority writer is installed here.
    struct DurableId
    {
        std::uint64_t allocationDomain=0,sequence=0;
        constexpr bool Valid() const { return allocationDomain && sequence; }
        constexpr bool operator==(DurableId const& other) const
        { return allocationDomain==other.allocationDomain && sequence==other.sequence; }
    };
    enum class TrustStatus : std::uint8_t { Unknown, Active, Suspended, Revoked };
    struct TrustBinding
    {
        std::uint32_t guid=0,account=0,policyVersion=0;
        std::uint64_t generation=0,preparationEpoch=0;
        TrustStatus status=TrustStatus::Unknown;
        bool verifiedBaseline=false;
    };
    struct AttemptBinding
    {
        std::uint32_t guid=0,account=0,policyVersion=0;
        std::uint64_t generation=0;
        DurableId attempt;
        Kind kind=Kind::Quest;
        std::uint8_t stage=0;
        std::uint32_t milestoneId=0,canonicalRoute=0;
        bool freshAfterCommission=false;
    };
    struct CompletionBinding
    {
        Observation credit;
        DurableId attempt,completion;
        std::uint32_t canonicalRoute=0;
        std::uint64_t generation=0,preparationEpoch=0;
        bool canonicalCompletionVerified=false,sourceCreditVerified=false,interventionClear=false;
    };
    constexpr std::uint8_t MilestoneStage(Kind kind,std::uint32_t id)
    {
        if (kind==Kind::Quest)
        {
            switch (id)
            {
                case 8743: case 108743: return 4;
                case 108744: return 5;
                case 10259: return 8;
                default: return 0;
            }
        }
        if (kind!=Kind::Encounter) return 0;
        switch (id)
        {
            case 11502: return 1;
            case 301000: return 2;
            case 11583: return 3;
            case 15727: return 6;
            case 351019: return 7;
            case 15690: return 9;
            case 19622: return 10;
            case 22917: return 12;
            case 25315: return 13;
            case 15990: return 14;
            case 33288: return 15;
            case 34564: return 16;
            case 36597: return 17;
            case 39863: return 18;
            default: return 0;
        }
    }
    // Fixed-width, big-endian, versioned event key. The allocation domain
    // and sequence MUST come from a durable, non-reusing allocator, not a
    // creature GUID, instance ID, clock or hash. Schema kind: boss=0, quest=1.
    // Same completion can be shared by recipients, but not different events.
    inline std::optional<std::string> EncodeEventKey(DurableId id,Kind kind,
        std::uint8_t stage,std::uint32_t eventId)
    {
        if (!id.Valid() || !stage || MilestoneStage(kind,eventId)!=stage) return std::nullopt;
        std::string key="IPN1";
        auto append=[&](std::uint64_t value,unsigned bytes)
        {
            for (unsigned i=bytes;i>0;--i)
                key.push_back(static_cast<char>((value>>(8*(i-1)))&0xffu));
        };
        append(id.allocationDomain,8); append(id.sequence,8);
        append(kind==Kind::Encounter?0u:1u,1); append(stage,1); append(eventId,4);
        return key;
    }
    inline bool PendingShapeMatches(TrustBinding const& trust,AttemptBinding const& attempt,
        CompletionBinding const& complete,std::uint32_t approvedPolicyVersion)
    {
        auto const& o=complete.credit;
        return approvedPolicyVersion && trust.status==TrustStatus::Active && trust.verifiedBaseline &&
            trust.guid && trust.account && trust.generation && trust.preparationEpoch &&
            trust.policyVersion==approvedPolicyVersion && attempt.policyVersion==approvedPolicyVersion &&
            attempt.guid==trust.guid && attempt.account==trust.account &&
            o.guid==trust.guid && o.account==trust.account &&
            attempt.generation==trust.generation && complete.generation==trust.generation &&
            complete.preparationEpoch==trust.preparationEpoch && attempt.freshAfterCommission &&
            attempt.attempt.Valid() && attempt.attempt==complete.attempt && complete.completion.Valid() &&
            attempt.canonicalRoute && attempt.canonicalRoute==complete.canonicalRoute &&
            attempt.kind==o.kind && attempt.milestoneId==o.milestoneId && attempt.stage &&
            MilestoneStage(o.kind,o.milestoneId)==attempt.stage && IsOrdinaryPathCandidate(o) &&
            complete.canonicalCompletionVerified && complete.sourceCreditVerified && complete.interventionClear;
    }
}
