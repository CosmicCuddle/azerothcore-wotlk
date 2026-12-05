#include "PB59ProtectedGrantWriter.h"
#include "EquipmentCaptureState.h"
#include "PB59RecoveryUpdateObservation.h"
#include "PB59RecoveryEvidence.h"
#include "PB59InventorySlotFacts.h"
#include <cassert>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

using uint32 = std::uint32_t;
using uint8 = std::uint8_t;
using int32 = std::int32_t;
using int16 = std::int16_t;
using uint16 = std::uint16_t;
constexpr unsigned ITEM_CLASS_ARMOR=4, ITEM_CLASS_WEAPON=2, INVTYPE_NON_EQUIP=0,
    INVTYPE_BODY=4, INVTYPE_TABARD=19, INVTYPE_BAG=18, INVTYPE_QUIVER=27,
    INVTYPE_AMMO=24, INVTYPE_RELIC=28, ITEM_QUALITY_HEIRLOOM=7,
    NULL_SLOT=255, PROP_ENCHANTMENT_SLOT_0=7, MAX_INSPECTED_ENCHANTMENT_SLOT=7,
    DEFAULT_NON_CROSSREALM_REALM_ID=0, MAX_ITEM_PROTO_SPELLS=5, MAX_ENCHANTMENT_SLOT=12,
    INVENTORY_SLOT_BAG_0=255, EQUIPMENT_SLOT_END=19, PLAYER_FIELD_INV_SLOT_HEAD=0, CONTAINER_FIELD_SLOT_1=0,
    BIND_WHEN_EQUIPPED=2, BIND_WHEN_PICKED_UP=1, BIND_QUEST_ITEM=4, ITEM_FIELD_FLAG_SOULBOUND=1;

enum Field { ITEM_FIELD_OWNER, ITEM_FIELD_CONTAINED, ITEM_FIELD_STACK_COUNT, ITEM_FIELD_MAXDURABILITY,
    ITEM_FIELD_DURABILITY, ITEM_FIELD_DURATION, ITEM_FIELD_CREATE_PLAYED_TIME, ITEM_FIELD_CREATOR,
    ITEM_FIELD_GIFTCREATOR, ITEM_FIELD_FLAGS, ITEM_FIELD_END };
enum class HighGuid { Item, Player };
enum EnchantmentSlot : uint8 {};

struct ObjectGuid
{
    using LowType = uint32;
    uint32 id = 0;
    static ObjectGuid const Empty;
    bool IsEmpty() const { return !id; }
    uint32 GetCounter() const { return id; }
    std::uint64_t GetRawValue() const { return id; }
    explicit operator bool() const { return id != 0; }
    auto operator<=>(ObjectGuid const&) const = default;
    template<HighGuid> static ObjectGuid Create(uint32 id) { return {id}; }
};
ObjectGuid const ObjectGuid::Empty{};

class Item;
class Player;
struct Bag;
namespace PB59
{
struct TransactionAdmission
{
    using Ticket = std::uint64_t;
    enum class Access { Forward };
    bool CanAccess(Ticket ticket, Access) const { return ticket == 5; }
    bool recovery = false;
    bool PendingLogout() const { return false; }
    bool RequireRecovery(Ticket) { recovery = true; return true; }
};
}

struct WorldSession
{
    Player const* player = nullptr;
    std::uint64_t incarnation = 18;
    Player const* GetPlayer() const { return player; }
    bool loading = false;
    bool PlayerLoading() const { return loading; }
    bool PlayerLogout() const { return false; }
    std::uint64_t GetPB59SessionIncarnation() const { return incarnation; }
};
struct ItemTemplate
{
    uint32 ItemLevel=60, Class=4, InventoryType=1, Duration=0, ScalingStatDistribution=0, ScalingStatValue=0,
        Quality=3, MaxDurability=50, stack=1, Bonding=BIND_WHEN_EQUIPPED;
    int32 RandomProperty=0, RandomSuffix=0;
    struct Spell { int32 SpellCharges=0; };
    std::array<Spell, 5> Spells{};
    uint32 GetMaxStackSize() const { return stack; }
};
struct Generator { uint32 next=0; uint32 Generate(unsigned) { return ++next; } };
struct ObjectMgr
{
    std::map<uint32, ItemTemplate> templates;
    Generator gen;
    ItemTemplate const* GetItemTemplate(uint32 id) const
    {
        auto i = templates.find(id);
        return i == templates.end() ? nullptr : &i->second;
    }
    template<HighGuid> Generator& GetGenerator() { return gen; }
} objectMgr;
ObjectMgr* sObjectMgr = &objectMgr;
struct Sidecar { bool cross=false; bool IsCrossrealm() const { return cross; } } sidecar;
Sidecar* sToCloud9Sidecar = &sidecar;
struct Store
{
    std::set<uint32> ids;
    uint32 const* LookupEntry(uint32 id) const
    {
        auto i = ids.find(id);
        return i == ids.end() ? nullptr : &*i;
    }
} sItemRandomPropertiesStore, sItemRandomSuffixStore;
struct Ench { uint32 ench; };
std::map<uint32, std::vector<Ench>> RandomItemEnch;
#include "membership.inc"
uint32 suffixFactor=25;
uint32 GenerateEnchSuffixFactor(uint32) { return suffixFactor; }

enum class HookFault { None, DeleteItem, Mutate, OwnerLost, Exception, ConstructorOwnerLost };
struct ScriptMgr
{
    int notifications = 0, constructed = 0, destructed = 0;
    Player const* owner = nullptr;
    bool* current = nullptr;
    HookFault fault = HookFault::None;
    void OnItemCreate(Item*, ItemTemplate const*, Player const* p) { ++notifications; owner=p; }
    bool OnPB59GrantItemCreate(Item*, ItemTemplate const*, Player const*, bool (*)(void const*) noexcept, void const*);
} scriptMgr;
ScriptMgr* sScriptMgr = &scriptMgr;

enum State { ITEM_NEW, ITEM_CHANGED, ITEM_UNCHANGED };
struct Object
{
    ObjectGuid guid;

    Object()
    {
        ++scriptMgr.constructed;
        if (scriptMgr.fault == HookFault::ConstructorOwnerLost)
            *scriptMgr.current = false;
    }
    virtual ~Object() { ++scriptMgr.destructed; }
    void _Create(uint32 id, int, HighGuid) { guid={id}; }
};
class Item : public Object
{
public:
    static inline unsigned alive = 0;
    static inline bool wrongProperty = false, queueUnexpected = false, worldUnexpected = false;
    uint32 entry = 0, slot = 0;
    Bag* container = nullptr;
    int32 property = 0;
    std::array<uint32, ITEM_FIELD_END> fields{};
    std::array<int32, 5> charges{};
    bool queued = false, world = false, m_lootGenerated = false, mb_in_trade = false;
    uint32 m_refundRecipient = 0, m_paidMoney = 0, m_paidExtendedCost = 0;
    std::set<uint32> allowedGUIDs;
    State state = ITEM_NEW;
    std::string m_text;

    Item() { ++alive; }
    ~Item() override { --alive; }
    bool Create(ObjectGuid::LowType, uint32, Player const*);
    bool CreateInternal(ObjectGuid::LowType, uint32, Player const*, bool);
    static std::unique_ptr<Item> CreatePB59Detached(uint32, int32);
    bool CapturePB59GrantInstance(PB59::Custody::GrantStorageRow&) const;

#include "grant_api.inc"

    void SetEntry(uint32 v) { entry=v; }
    void SetObjectScale(float) {}
    void SetGuidValue(Field f, ObjectGuid v) { fields[f]=v.id; }
    void SetUInt32Value(Field f, uint32 v) { fields[f]=v; }
    void SetSpellCharges(uint8 i, int32 v) { charges[i]=v; }
    int32 GetSpellCharges(uint8 i) const { return charges[i]; }
    uint32 GetUInt32Value(Field f) const { return fields[f]; }
    uint32 GetEnchantmentId(EnchantmentSlot slot) const { return slot == 1 ? 91 : 0; }
    uint32 GetEnchantmentDuration(EnchantmentSlot) const { return 0; }
    uint32 GetEnchantmentCharges(EnchantmentSlot) const { return 0; }
    void SetSlot(uint32 v) { slot=v; }

    void SetItemRandomProperties(int32 p)
    {
        property=wrongProperty ? p+1 : p;
        queued=queueUnexpected;
        world=worldUnexpected;
    }

    ObjectGuid GetGUID() const { return guid; }
    uint32 GetEntry() const { return entry; }
    uint32 GetCount() const { return fields[ITEM_FIELD_STACK_COUNT]; }
    int32 GetItemRandomPropertyId() const { return property; }
    ObjectGuid GetOwnerGUID() const { return {fields[ITEM_FIELD_OWNER]}; }
    ObjectGuid GetGuidValue(Field f) const { return {fields[f]}; }
    Bag* GetContainer() const { return container; }
    uint32 GetSlot() const { return slot; }
    bool IsInWorld() const { return world; }
    bool IsInTrade() const { return mb_in_trade; }
    bool IsBag() const { return false; }
    bool IsRefundable() const { return false; }
    bool IsBOPTradable() const { return false; }
    bool IsWrapped() const { return false; }
    bool IsInUpdateQueue() const { return queued; }
    void SetPB59Slot(uint8 value) { slot = value; }
    void SetPB59Container(Bag* value) { container = value; }
    void SetPB59State(State value, Player*) { state = value; }
    State GetState() const { return state; }
    uint32 GetItemSuffixFactor() const { return property < 0 ? suffixFactor : 0; }
    ItemTemplate const* GetTemplate() const { return sObjectMgr->GetItemTemplate(entry); }
    bool PB59HasObjectUpdatePending() const { return false; }

    bool PB59CopyFieldValues(PB59::Recovery::ItemFieldValues& values) const
    {
        return PB59::Recovery::CopyItemFieldValues(fields.size(), [&](uint32 index) { return fields[index]; }, values);
    }
    bool PB59CopyUpdateMask(PB59::Recovery::ItemUpdateMask&) const { return true; }
};

struct Bag
{
    Item* m_bagslot[36]{};
    ObjectGuid id{34};
    std::array<ObjectGuid, 72> fields{};
    ~Bag()
    {
        for (Item* item : m_bagslot)
            delete item;
    }
    ObjectGuid GetGUID() const { return id; }
    ItemTemplate const* GetTemplate() const { return sObjectMgr->GetItemTemplate(1); }
    void SetGuidValue(uint16 field, ObjectGuid guid) { fields[field] = guid; }
};

bool ItemCanGoIntoBag(ItemTemplate const*, ItemTemplate const*) { return true; }

class Player
{
public:
    WorldSession session{this};
    std::uint64_t incarnation = 7;
    PB59::EquipmentCaptureState _pb59Equipment;
    PB59::TransactionAdmission _pb59Transaction;
    mutable Bag carriedBag;
    Item* m_items[256]{};
    std::array<ObjectGuid, 512> fields{};
    std::vector<Item*> m_itemUpdateQueue;
    std::set<ObjectGuid> m_refundableItems;
    bool m_itemUpdateQueueBlocked = false;
    bool throwOnField = false;

    struct SlotLinks { Item const* item; ObjectGuid fieldGuid, containerGuid; };
    std::optional<SlotLinks> ReadPB59InventorySlotLinks(uint16 pos) const;
    bool CapturePB59DetachedGrantSave(PB59::InventorySlotFacts const&, Item const&,
        PB59::TransactionAdmission::Ticket, PB59::Custody::GrantStorageRow&) const;
    bool StagePB59DetachedGrantSave(PB59::InventorySlotFacts const&, Item::PB59DetachedGrant const&,
        PB59::TransactionAdmission::Ticket, PB59::Custody::MySqlGrantTransaction&,
        PB59::Custody::InventoryWriterTransaction const&, PB59::Custody::GrantSavePermit&) const noexcept;
    bool CheckPB59StagedGrant(PB59::InventorySlotFacts const&, Item::PB59DetachedGrant const&,
        PB59::TransactionAdmission::Ticket, PB59::Custody::GrantStorageRow const&) const noexcept;
    bool PublishPB59CommittedGrant(PB59::InventorySlotFacts const&, Item::PB59DetachedGrant&,
        PB59::TransactionAdmission::Ticket, PB59::Custody::GrantPublishPermit&) noexcept;

    ~Player()
    {
        for (Item* item : m_items)
            delete item;
    }

    ObjectGuid GetGUID() const { return {123}; }
    WorldSession const* GetSession() const { return &session; }
    PB59::EquipmentCaptureState const& GetPB59EquipmentState() const { return _pb59Equipment; }
    std::uint64_t GetPB59OwnerIncarnation() const { return incarnation; }
    void Quarantine()
    {
        assert(_pb59Equipment.PrepareInventoryReservation(GetGUID().GetRawValue(), {}));
        _pb59Equipment.SetInventoryQuarantined(true);
    }
    bool IsInWorld() const { return true; }
    bool IsAlive() const { return true; }
    bool IsInCombat() const { return false; }
    bool IsBeingTeleportedFar() const { return false; }
    bool IsBeingTeleportedNear() const { return false; }
    ObjectGuid GetLootGUID() const { return {}; }
    Bag* GetBagByPos(uint8 pos) const { return pos == 19 ? &carriedBag : nullptr; }
    Item const* GetItemByGuid(ObjectGuid guid) const
    {
        for (Item const* item : m_items)
            if (item && item->GetGUID() == guid)
                return item;
        for (Item const* item : carriedBag.m_bagslot)
            if (item && item->GetGUID() == guid)
                return item;
        return nullptr;
    }
    void SetGuidValue(uint16 field, ObjectGuid guid)
    {
        if (throwOnField)
            throw std::runtime_error("injected field update failure");
        fields[field] = guid;
    }
};

#include "init.inc"
#include "factory.inc"
#include "grant_storage.inc"

struct Hook
{
    bool first;
    void OnItemCreate(Item* item, ItemTemplate const* proto, Player const* owner) const
    {
        assert(item->GetOwnerGUID() == owner->GetGUID());
        assert(item->GetGuidValue(ITEM_FIELD_CONTAINED) == owner->GetGUID());
        assert(item->GetTemplate() == proto && item->GetItemRandomPropertyId() == 101);
        scriptMgr.OnItemCreate(item, proto, owner);
        if (!first)
            return;
        switch (scriptMgr.fault)
        {
            case HookFault::DeleteItem: delete item; break;
            case HookFault::Mutate: item->fields[ITEM_FIELD_STACK_COUNT] = 2; break;
            case HookFault::OwnerLost: *scriptMgr.current = false; break;
            case HookFault::Exception: throw std::runtime_error("injected native callback fault");
            default: break;
        }
    }
};

// Provide the normal enabled-hook iteration around the real checked body.
Hook firstHook{true}, secondHook{false};
#define CALL_ENABLED_BOOLEAN_HOOKS(type, hook, action) \
    for (auto const* script : {&firstHook, &secondHook}) \
        if (action) return false; \
    return true

#include "checked.inc"

class PB59::Custody::MySqlGrantTransaction
{
public:
    InventoryWriterTransaction witness;
    bool current = true;
    std::optional<GrantStorageRow> inserted;
    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() const
    {
        return current ? std::optional(witness) : std::nullopt;
    }
    bool InsertGrant(InventoryWriterTransaction const& transaction, GrantSavePermit& permit, GrantStorageRow row)
    {
        if (CurrentInventoryWrite() != transaction || !permit.Consume(transaction, row.owner, row.item))
            return false;
        inserted = row;
        permit._staged = std::move(row);
        return true;
    }
};

std::optional<Player::SlotLinks> Player::ReadPB59InventorySlotLinks(uint16 pos) const
{
    uint8 const slot = pos & 255;
    auto const* bag = GetBagByPos(pos >> 8);
    if ((pos >> 8) == INVENTORY_SLOT_BAG_0)
    {
        auto const* item = m_items[slot];
        auto const field = fields[slot * 2];
        if ((item ? item->GetGUID() : ObjectGuid{}) != field)
            return std::nullopt;
        return SlotLinks{item, field, {}};
    }
    if (!bag || slot >= std::size(bag->m_bagslot))
        return std::nullopt;
    auto const* item = bag->m_bagslot[slot];
    auto const field = bag->fields[slot * 2];
    if ((item ? item->GetGUID() : ObjectGuid{}) != field)
        return std::nullopt;
    return SlotLinks{item, field, bag->GetGUID()};
}

#include "stage_grant.inc"

namespace
{
using namespace PB59::Custody;
constexpr StoreScope Scope{7, 3, {21}};
constexpr Attempt Root{1, 1};
constexpr AllocatorIncarnation Allocator{81};
constexpr InventoryWriterTransaction Witness{{4}, 61, 17, 1};
constexpr ItemWriteEvidence Original{123, 7, 18, 5, 6, 9, {}};

struct SealSession
{
    bool allocated = false;
    bool BeginAttested() noexcept { return true; }
    bool BeginGrantCapture() noexcept { return true; }
    std::optional<AllocatorIncarnation> CurrentAllocator() noexcept { return Allocator; }
    bool CommitDurably() noexcept { return true; }
    void Abandon() noexcept { assert(false); }
    std::optional<std::uint64_t> ReadInteger(std::string_view sql, std::span<Parameter const>) noexcept
    {
        if (sql == Statement::LockStore)
            return allocated;
        if (sql == GrantStatement::LockRoot)
            return 1;
        return 0;
    }
    std::optional<std::uint64_t> Execute(std::string_view sql, std::span<Parameter const>) noexcept
    {
        if (sql == Statement::AdvanceGeneration)
            allocated = true;
        return 1;
    }
};

GrantSealReceipt Seal(uint32 guid)
{
    SealSession session;
    Writer writer(session, Scope);
    assert(writer.AllocateGeneration() == Root.generation);
    auto reservation = writer.ReserveForwardAttempt();
    assert(reservation && writer.InsertForward(std::move(*reservation), Original).status == WriteStatus::InsertedDurably);
    auto seal = writer.SealGrants({Scope, Root, Original, Allocator, std::span(&guid, 1)});
    assert(seal.status == WriteStatus::InsertedDurably && seal.receipt);
    return std::move(*seal.receipt);
}

enum class HandoffFault { None, Backpack, ItemDeleted, ItemChanged, ItemChangedAfterCommit, ReplacedBag, SlotChanged,
    OwnerChanged, UpdateThrows, AckLost };

struct NativeSession
{
    explicit NativeSession(Item::PB59Grant& value) : grant(value), guid(value.Guid()) {}
    Item::PB59Grant& grant;
    uint32 const guid;
    Player owner;
    Item::PB59DetachedGrant retained;
    PB59::InventorySlotFacts destination{123, 34, 0x1307, std::nullopt};
    HandoffFault fault = HandoffFault::None;
    bool current = true, running = false, durable = false;
    unsigned attachments = 0, saves = 0, holds = 0;

    std::optional<InventoryWriterTransaction> OpenGrantMaterialization(StoreScope const&) noexcept
    {
        running = true;
        return Witness;
    }
    std::optional<InventoryWriterTransaction> CurrentInventoryWrite() noexcept
    {
        return running ? std::optional(Witness) : std::nullopt;
    }
    std::optional<GrantMaterializationAuthority> CurrentGrantAuthority(InventoryWriterTransaction const&) noexcept
    {
        if (!current)
            return std::nullopt;
        return GrantMaterializationAuthority{Scope, Root, Allocator, GrantActorIdentity::From(Original),
            GrantActorKind::RandomBot, 72};
    }
    std::optional<std::uint64_t> ReadInteger(InventoryWriterTransaction const&, std::string_view sql,
        std::span<Parameter const>) noexcept
    {
        if (sql == InventoryWriterStatement::LockGeneration || sql == GrantStatement::LockRoot ||
            sql == GrantStatement::LockSet || sql == GrantStatement::CountCandidates)
            return 1;
        if (sql == GrantStatement::LockCandidateAt)
            return guid;
        return 0;
    }
    std::optional<DetachedGrantPlan> InspectDetachedGrants(InventoryWriterTransaction const&,
        std::uint64_t plan) noexcept
    {
        return DetachedGrantPlan{plan, {guid}};
    }
    bool NotifyGrantCreation(InventoryWriterTransaction const&, std::uint64_t, std::size_t, uint32,
        GrantCreationPermit& permit) noexcept
    {
        return Item::MaterializePB59Grant(grant, owner, permit, retained);
    }
    bool StageGrantSave(InventoryWriterTransaction const& transaction, std::uint64_t, std::size_t, uint32 item,
        GrantSavePermit& permit) noexcept
    {
        ++saves;
        MySqlGrantTransaction writer{transaction, false, {}};
        assert(!owner.StagePB59DetachedGrantSave(destination, retained, 5, writer, transaction, permit));
        writer.current = true;
        assert(!owner.StagePB59DetachedGrantSave(destination, retained, 9, writer, transaction, permit));
        auto wrong = destination;
        ++wrong.bag;
        assert(!owner.StagePB59DetachedGrantSave(wrong, retained, 5, writer, transaction, permit));
        owner.session.loading = true;
        assert(!owner.StagePB59DetachedGrantSave(destination, retained, 5, writer, transaction, permit));
        owner.session.loading = false;
        assert(!writer.inserted);
        bool const staged = owner.StagePB59DetachedGrantSave(destination, retained, 5, writer, transaction, permit);
        assert(staged && writer.inserted && writer.inserted->owner == 123 && writer.inserted->item == item);
        assert(writer.inserted->bag == destination.bag && writer.inserted->position == destination.position);
        assert(writer.inserted->randomProperty == 101 && !owner.GetItemByGuid({guid}));
        assert(retained.Get() && retained.Get()->GetSlot() == NULL_SLOT);
        return staged;
    }

    bool CheckStagedGrant(InventoryWriterTransaction const&, std::uint64_t, std::size_t,
        GrantStorageRow const& staged) noexcept
    {
        if (fault == HandoffFault::ItemDeleted)
            delete retained.Get();
        if (fault == HandoffFault::ItemChanged)
            const_cast<Item*>(retained.Get())->m_text = "later callback";
        return owner.CheckPB59StagedGrant(destination, retained, 5, staged);
    }

    bool CommitDurably(InventoryWriterTransaction const&) noexcept
    {
        assert(retained.Get() && !owner.GetItemByGuid({guid}));
        durable = true;
        running = false;
        if (fault == HandoffFault::ItemChangedAfterCommit)
            const_cast<Item*>(retained.Get())->m_text = "changed after commit";
        if (fault == HandoffFault::ReplacedBag)
            ++owner.carriedBag.id.id;
        if (fault == HandoffFault::SlotChanged)
        {
            auto& original = owner.carriedBag.m_bagslot[destination.position & 255];
            original = new Item();
            original->guid = {701};
            owner.carriedBag.fields[(destination.position & 255) * 2] = original->guid;
        }
        if (fault == HandoffFault::OwnerChanged)
            ++owner.incarnation;
        owner.throwOnField = fault == HandoffFault::UpdateThrows;
        return fault != HandoffFault::AckLost;
    }

    std::optional<GrantMaterializationAuthority> CurrentGrantOwner(std::uint64_t) noexcept
    {
        if (!durable || owner.incarnation != Original.ownerIncarnation)
            return std::nullopt;
        return CurrentGrantAuthority(Witness);
    }

    bool PublishGrant(std::uint64_t, std::size_t, uint32, GrantPublishPermit& permit) noexcept
    {
        assert(durable && !running);
        auto wrong = destination;
        ++wrong.position;
        assert(!owner.PublishPB59CommittedGrant(wrong, retained, 5, permit));
        auto const published = owner.PublishPB59CommittedGrant(destination, retained, 5, permit);
        if (published)
        {
            ++attachments;
            assert(!owner.PublishPB59CommittedGrant(destination, retained, 5, permit));
            auto const* item = owner.GetItemByGuid({guid});
            assert(item && item->GetState() == ITEM_UNCHANGED && !retained.Get());
            assert(item->GetGuidValue(ITEM_FIELD_CONTAINED).GetCounter() == (destination.bag ? destination.bag : 123));
            bool const equipped = (destination.position >> 8) == INVENTORY_SLOT_BAG_0 &&
                (destination.position & 255) < EQUIPMENT_SLOT_END;
            assert(bool(item->GetUInt32Value(ITEM_FIELD_FLAGS) & ITEM_FIELD_FLAG_SOULBOUND) == equipped);
        }
        return published;
    }

    void RetainGrantCustody(std::uint64_t) noexcept { ++holds; }
    void Abandon() noexcept { running = false; }
};

void RunNativeChecks(unsigned& n)
{
    assert(!Item::ReservePB59Grant(2, 103));
    for (auto fault : {HookFault::None, HookFault::DeleteItem, HookFault::Mutate, HookFault::OwnerLost,
            HookFault::Exception, HookFault::ConstructorOwnerLost})
    {
        auto const oldConstructed = scriptMgr.constructed;
        auto const oldNotifications = scriptMgr.notifications;
        auto grant = Item::ReservePB59Grant(2, 101);
        assert(grant && grant->Guid() && scriptMgr.constructed == oldConstructed);
        NativeSession session(*grant);
        PB59::InventoryReservation guard(&session.owner._pb59Equipment, 123, {});
        session.owner.Quarantine();
        scriptMgr.current = &session.current;
        scriptMgr.fault = fault;
        ProtectedGrantWriter writer(session);
        auto result = writer.Run({Scope, Root, Allocator, Original}, Seal(session.guid));
        assert(scriptMgr.constructed == oldConstructed + 1 && grant->Guid() == 0);
        if (fault == HookFault::None)
        {
            assert(result == GrantMaterializationStatus::Committed && session.attachments == 1 && session.saves == 1);
            assert(scriptMgr.notifications == oldNotifications + 2 && !session.retained.Get() && !session.holds);
        }
        else
        {
            assert(result == GrantMaterializationStatus::Unconfirmed && !session.attachments && !session.saves);
            assert(session.holds == 1 && (session.retained.Get() != nullptr) == (fault != HookFault::DeleteItem));
            assert(scriptMgr.notifications == oldNotifications + (fault == HookFault::ConstructorOwnerLost ? 0 : 1));
        }
        scriptMgr.fault = HookFault::None;
        scriptMgr.current = nullptr;
        ++n;
    }

    for (bool missingQuarantine : {false, true})
    {
        auto grant = Item::ReservePB59Grant(2, 101);
        NativeSession wrong(*grant);
        PB59::InventoryReservation guard(&wrong.owner._pb59Equipment, 123, {});
        if (!missingQuarantine)
        {
            wrong.owner.Quarantine();
            ++wrong.owner.session.incarnation;
        }
        auto const constructed = scriptMgr.constructed;
        ProtectedGrantWriter writer(wrong);
        auto result = writer.Run({Scope, Root, Allocator, Original}, Seal(wrong.guid));
        assert(result == GrantMaterializationStatus::Unconfirmed && wrong.holds == 1);
        assert(scriptMgr.constructed == constructed && !wrong.retained.Get() && grant->Guid() == wrong.guid);
        ++n;
    }
}

void RunHandoffChecks(unsigned& n)
{
    for (auto const fault : {HandoffFault::None, HandoffFault::Backpack, HandoffFault::ItemDeleted,
        HandoffFault::ItemChanged,
        HandoffFault::ItemChangedAfterCommit, HandoffFault::ReplacedBag, HandoffFault::SlotChanged,
        HandoffFault::OwnerChanged, HandoffFault::UpdateThrows, HandoffFault::AckLost})
    {
        auto grant = Item::ReservePB59Grant(2, 101);
        assert(grant);
        NativeSession session(*grant);
        session.fault = fault;
        if (fault == HandoffFault::None || fault == HandoffFault::UpdateThrows)
            session.destination = {123, 0, 0xff03, std::nullopt};
        if (fault == HandoffFault::Backpack)
            session.destination = {123, 0, 0xff23, std::nullopt};
        PB59::InventoryReservation guard(&session.owner._pb59Equipment, 123, {});
        session.owner.Quarantine();
        scriptMgr.current = &session.current;
        ProtectedGrantWriter writer(session);
        auto const result = writer.Run({Scope, Root, Allocator, Original}, Seal(session.guid));
        bool const succeeded = fault == HandoffFault::None || fault == HandoffFault::Backpack;
        bool const touched = succeeded || fault == HandoffFault::UpdateThrows;
        assert(result == (succeeded ? GrantMaterializationStatus::Committed : GrantMaterializationStatus::Unconfirmed));
        assert(session.durable == (fault != HandoffFault::ItemChanged && fault != HandoffFault::ItemDeleted));
        assert(session.saves == 1 && session.attachments == unsigned(succeeded) &&
            session.holds == unsigned(!succeeded));
        assert((session.retained.Get() != nullptr) == (!touched && fault != HandoffFault::ItemDeleted));
        assert(bool(session.owner.GetItemByGuid({session.guid})) == touched);
        assert(session.owner._pb59Transaction.recovery == (fault == HandoffFault::UpdateThrows));
        if (fault == HandoffFault::SlotChanged)
            assert(session.owner.carriedBag.m_bagslot[7]->GetGUID().GetCounter() == 701);
        ++n;
    }
    scriptMgr.current = nullptr;
}

void CheckGrantStorage(unsigned& n)
{
    auto item = Item::CreatePB59Detached(3, -201);
    assert(item);
    item->m_text = "grant";
    item->SetGuidValue(ITEM_FIELD_CREATOR, {734});
    GrantStorageRow row;
    row.owner = 123;
    row.item = item->GetGUID().GetCounter();
    assert(item->CapturePB59GrantInstance(row));
    assert(row.entry == 3 && row.creator == 734 && row.randomProperty == -201 && row.durability == 50);
    assert(row.charges == "-3 0 0 0 0 " && row.enchantments.starts_with("0 0 0 91 0 0 ") && row.text == "grant");
    assert(row.owner == 123 && row.item == item->GetGUID().GetCounter());
    n += 4;

    for (auto const field : {ITEM_FIELD_STACK_COUNT, ITEM_FIELD_DURATION, ITEM_FIELD_DURABILITY})
    {
        auto const previous = item->GetUInt32Value(field);
        item->SetUInt32Value(field, std::numeric_limits<uint32>::max());
        assert(!item->CapturePB59GrantInstance(row));
        item->SetUInt32Value(field, previous);
        ++n;
    }
    item->property = std::numeric_limits<int32>::max();
    assert(!item->CapturePB59GrantInstance(row));
    item->property = -201;
    item->m_text.resize(PB59::Recovery::MaximumTextBytes + 1);
    assert(!item->CapturePB59GrantInstance(row));
    item->m_text.clear();
    item->world = true;
    assert(!item->CapturePB59GrantInstance(row));
    n += 3;
}
}

int main(){unsigned n=0;
#define CHECK(x) do {assert(x);++n;}while(false)
auto& ts=objectMgr.templates; ts[1]=ItemTemplate{}; ts[1].Spells[0].SpellCharges=-3;ts[2]=ts[1];ts[2].RandomProperty=10;ts[3]=ts[1];ts[3].RandomSuffix=20;
RandomItemEnch[10]={{101},{102}};RandomItemEnch[20]={{201}};sItemRandomPropertiesStore.ids={101,102,103};sItemRandomSuffixStore.ids={201,202};
{auto a=Item::CreatePB59Detached(1,0);CHECK(a&&a->GetEntry()==1&&a->GetItemRandomPropertyId()==0);CHECK(a->GetCount()==1&&a->GetSlot()==255);CHECK(!a->GetOwnerGUID()&&!a->GetGuidValue(ITEM_FIELD_CONTAINED));CHECK(!a->IsInUpdateQueue()&&!a->IsInWorld()&&a->GetState()==ITEM_NEW);CHECK(a->fields[ITEM_FIELD_DURABILITY]==50&&a->charges[0]==-3);CHECK(scriptMgr.notifications==0);}
CHECK(Item::alive==0);{auto a=Item::CreatePB59Detached(2,101);CHECK(a&&a->GetItemRandomPropertyId()==101);auto b=Item::CreatePB59Detached(2,102);CHECK(b&&b->GetItemRandomPropertyId()==102&&b->GetGUID().id!=a->GetGUID().id);auto c=Item::CreatePB59Detached(3,-201);CHECK(c&&c->GetItemRandomPropertyId()==-201&&c->GetItemSuffixFactor()==25);}
CHECK(Item::alive==0);CHECK(!Item::CreatePB59Detached(2,0));CHECK(!Item::CreatePB59Detached(3,0));CHECK(!Item::CreatePB59Detached(2,103));CHECK(!Item::CreatePB59Detached(3,-202));CHECK(!Item::CreatePB59Detached(2,-201));CHECK(!Item::CreatePB59Detached(3,101));CHECK(!Item::CreatePB59Detached(1,101));CHECK(!Item::CreatePB59Detached(3,std::numeric_limits<int32>::min()));CHECK(!Item::CreatePB59Detached(99,0));CHECK(!HasItemEnchantMod(-1,101));CHECK(!HasItemEnchantMod(0,101));CHECK(!HasItemEnchantMod(10,0));CHECK(!HasItemEnchantMod(999,101));
{auto copy=ts[1];auto refuse=[&](ItemTemplate p){ts[4]=p;CHECK(!Item::CreatePB59Detached(4,0));};copy.InventoryType=INVTYPE_BAG;refuse(copy);copy=ts[1];copy.InventoryType=INVTYPE_TABARD;refuse(copy);copy=ts[1];copy.InventoryType=INVTYPE_BODY;refuse(copy);copy=ts[1];copy.Duration=10;refuse(copy);copy=ts[1];copy.ScalingStatValue=1;refuse(copy);copy=ts[1];copy.Quality=ITEM_QUALITY_HEIRLOOM;refuse(copy);copy=ts[1];copy.stack=2;refuse(copy);copy=ts[1];copy.RandomProperty=10;copy.RandomSuffix=20;refuse(copy);copy=ts[1];copy.RandomProperty=-1;refuse(copy);}
sidecar.cross=true;CHECK(!Item::CreatePB59Detached(1,0));sidecar.cross=false;suffixFactor=0;CHECK(!Item::CreatePB59Detached(3,-201));suffixFactor=25;
sItemRandomPropertiesStore.ids.erase(101);CHECK(!Item::CreatePB59Detached(2,101));sItemRandomPropertiesStore.ids.insert(101);
Item::wrongProperty=true;CHECK(!Item::CreatePB59Detached(2,101));Item::wrongProperty=false;Item::queueUnexpected=true;CHECK(!Item::CreatePB59Detached(1,0));Item::queueUnexpected=false;Item::worldUnexpected=true;CHECK(!Item::CreatePB59Detached(1,0));Item::worldUnexpected=false;CHECK(Item::alive==0);CHECK(scriptMgr.notifications==0);
{Player p;Item i;CHECK(i.Create(999,1,&p));CHECK(scriptMgr.notifications==1&&scriptMgr.owner==&p);CHECK(i.GetOwnerGUID().id==123&&i.GetGuidValue(ITEM_FIELD_CONTAINED).id==123);}
CHECK(Item::alive==0);
RunNativeChecks(n);
RunHandoffChecks(n);
CheckGrantStorage(n);
CHECK(Item::alive==0);
std::cout << n << " checks PASS\n";
}
