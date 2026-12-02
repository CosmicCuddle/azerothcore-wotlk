#include "PreparedStatement.h"
#include "Transaction.h"
#include "DatabaseWorkerPool.h"
#include "PCQueue.h"
#include "PB59InventorySlotFacts.h"
#include "PB59ExpectedInventoryWrites.h"
#include "PB59NativeRecoveryCollection.h"
#include "PB59CharacterSaveObserver.h"
#include "PB59CustodyWriter.h"
#include "PB59InventoryWriteFence.h"
#include "PB59PendingInventoryWrites.h"
#include "PB59TransactionAdmission.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>

#define ASSERT(condition) do { if (!(condition)) std::abort(); } while (false)
#define ABORT() std::abort()
#define LOG_FATAL(...) ((void)0)

enum Statement { CHAR_REP_INVENTORY_ITEM, CHAR_REP_ITEM_INSTANCE, CHAR_UPD_ITEM_INSTANCE, CHAR_UPD_GIFT_OWNER,
    CHAR_DEL_ITEM_INSTANCE, CHAR_DEL_GIFT };

#include "PB59RetainedInventoryReadback.h"
#include "PB59RestartCustody.h"

class CharacterDatabaseConnection
{
public:
    using Statements = Statement;
};

struct MySQLConnectionInfo {};

class MySQLConnection
{
public:
    int code = 0;
    std::size_t statements = 0;
};

static ProducerConsumerQueue<SQLOperation*>* RecoveryQueue;

template<class T>
DatabaseWorkerPool<T>::DatabaseWorkerPool()
    : _queue(std::make_unique<ProducerConsumerQueue<SQLOperation*>>()),
      _async_threads(1), _synch_threads(0), _typedTransactionsReady(true)
{
    RecoveryQueue = _queue.get();
}

template<class T>
DatabaseWorkerPool<T>::~DatabaseWorkerPool()
{
    _queue->Cancel();
}

enum ItemUpdateState { ITEM_UNCHANGED, ITEM_CHANGED, ITEM_NEW, ITEM_REMOVED };
enum FieldIndex { ITEM_FIELD_CREATOR, ITEM_FIELD_GIFTCREATOR, ITEM_FIELD_DURATION, ITEM_FIELD_FLAGS,
    ITEM_FIELD_DURABILITY, ITEM_FIELD_CREATE_PLAYED_TIME, ITEM_FIELD_MAXDURABILITY, ITEM_FIELD_CONTAINED };
enum EnchantmentSlot : uint8 { SlotZero };
constexpr uint8 MAX_ITEM_PROTO_SPELLS = 5;
constexpr uint8 MAX_ENCHANTMENT_SLOT = 12;

enum class HighGuid { Player = 0, Item = 0x4000 };

struct ObjectGuid
{
    using LowType = uint32;
    template<HighGuid Kind>
    static ObjectGuid Create(LowType counter)
    {
        return {counter ? uint64(counter) | (uint64(Kind) << 48) : 0};
    }

    uint64 value = 0;
    uint64 GetRawValue() const { return value; }
    LowType GetCounter() const { return static_cast<LowType>(value); }
    bool IsEmpty() const { return value == 0; }
    auto operator<=>(ObjectGuid const&) const = default;
};

struct InspectTransaction : Transaction<CharacterDatabaseConnection>
{
    PreparedStatementBase const& StatementAt(std::size_t index) const
    {
        return *std::get<PreparedStatementBase*>(m_queries.at(index).element);
    }
};

class TrackedStatement : public CharacterDatabasePreparedStatement
{
public:
    TrackedStatement(Statement statement, uint8 capacity) : CharacterDatabasePreparedStatement(statement, capacity)
    {
        ++Live;
    }

    ~TrackedStatement() override { --Live; }
    inline static unsigned Live = 0;
};

struct FixtureDatabase : DatabaseWorkerPool<CharacterDatabaseConnection>
{
    enum class DispatchFault { None, BeforeQueue, AfterQueue };

    auto BeginTransaction() { return std::make_shared<InspectTransaction>(); }

    CharacterDatabasePreparedStatement* GetPreparedStatement(Statement statement)
    {
        ++preparedCalls;
        if (beforePrepare)
            beforePrepare();
        if (statement == failOn)
            throw std::bad_alloc();
        switch (statement)
        {
            case CHAR_REP_INVENTORY_ITEM:
                return new TrackedStatement(statement, 4);
            case CHAR_REP_ITEM_INSTANCE:
            case CHAR_UPD_ITEM_INSTANCE:
                return new TrackedStatement(statement, 14);
            case CHAR_UPD_GIFT_OWNER:
                return new TrackedStatement(statement, 2);
            case CHAR_DEL_ITEM_INSTANCE:
            case CHAR_DEL_GIFT:
                return new TrackedStatement(statement, 1);
        }
        std::abort();
    }

    void CommitTransaction(CharacterDatabaseTransaction transaction)
    {
        committed = std::static_pointer_cast<InspectTransaction>(std::move(transaction));
    }

    void AsyncCommitPreparedTransactionWithTransferredOutcome(
        PreparedTransactionWithOutcome<CharacterDatabaseConnection> prepared)
    {
        if (dispatchFault == DispatchFault::BeforeQueue)
            throw std::bad_alloc();
        DatabaseWorkerPool<CharacterDatabaseConnection>::AsyncCommitPreparedTransactionWithTransferredOutcome(
            std::move(prepared));
        if (dispatchFault == DispatchFault::AfterQueue)
            throw std::runtime_error("injected loss of admission result");
    }

    DispatchFault dispatchFault = DispatchFault::None;
    int failOn = -1;
    unsigned preparedCalls = 0;
    std::function<void()> beforePrepare;
    std::shared_ptr<InspectTransaction> committed;
} CharacterDatabase;

struct FixtureConfig
{
    template<typename Value>
    Value GetOption(std::string_view, Value fallback) const { return fallback; }
};

static FixtureConfig Config;
static FixtureConfig const* sConfigMgr = &Config;

template<typename... Values>
static void LOG_ERROR(std::string_view, std::string_view, Values const&...)
{
}

class Bag;

class Item
{
public:
    ~Item() { ++Destroyed; }
    bool AppendItemInstanceSave(Transaction<CharacterDatabaseConnection>& transaction,
        PB59::Recovery::InventoryWriteValues* expected = nullptr) const;
    void SaveToDB(CharacterDatabaseTransaction transaction);

    ObjectGuid GetGUID() const { if (guidReads) ++*guidReads; return guid; }
    ObjectGuid GetOwnerGUID() const { return owner; }
    ObjectGuid GetGuidValue(uint16 field) const
    {
        if (field == ITEM_FIELD_CONTAINED)
            return contained;
        return {field == ITEM_FIELD_CREATOR ? 37u : 53u};
    }
    uint32 GetEntry() const { return 73; }
    uint32 GetCount() const { return 19; }
    uint32 GetUInt32Value(FieldIndex field) const { return fields.at(field); }
    int32 GetSpellCharges(uint8 index) const { return charges.at(index); }
    uint32 GetEnchantmentId(EnchantmentSlot slot) const { return 101 + slot; }
    uint32 GetEnchantmentDuration(EnchantmentSlot slot) const { return 201 + slot; }
    uint32 GetEnchantmentCharges(EnchantmentSlot slot) const { return 301 + slot; }
    int32 GetItemRandomPropertyId() const { return -186; }
    uint32 GetItemSuffixFactor() const { return 0; }
    std::string const& GetText() const { return m_text; }
    ItemUpdateState GetState() const { return uState; }
    bool IsWrapped() const { return wrapped; }
    bool IsBag() const { return bagItem; }
    bool IsInTrade() const { return inTrade; }
    bool IsRefundable() const { return refundable; }
    bool IsBOPTradable() const { return tradable; }
    Item const* GetTemplate() const { return this; }
    Bag* ToBag();
    Bag* GetContainer() { return m_container; }
    uint8 GetSlot() const { return slot; }
    uint8 GetBagSlot() const;
    uint16 GetPos() const { return (uint16(GetBagSlot()) << 8) | GetSlot(); }
    bool PB59InventoryMutationAllowed() const { return mutationAllowed; }
    void SetState(ItemUpdateState state) { uState = state; ++stateChanges; }

    static unsigned Destroyed;
    std::array<uint32, 7> fields{0, 0, 91, 103, 126, 137, 158};
    std::array<int32, 5> charges{-7, 0, 2, 9, -12};
    std::string m_text{"rune\0text", 9};
    ItemUpdateState uState = ITEM_CHANGED;
    unsigned stateChanges = 0;
    bool wrapped = false;
    bool mutationAllowed = true;
    ObjectGuid guid{0x4000000000000029};
    ObjectGuid owner{0x1234567800000053};
    ObjectGuid contained = owner;
    Bag* m_container = nullptr;
    uint8 slot = 0;
    int32 uQueuePos = -1;
    unsigned* guidReads = nullptr;
    bool bagItem = false, inTrade = false, refundable = false, tradable = false, m_lootGenerated = false;
};

unsigned Item::Destroyed = 0;

constexpr uint8 INVENTORY_SLOT_BAG_0 = 255, INVENTORY_SLOT_BAG_START = 19, INVENTORY_SLOT_BAG_END = 23;
constexpr uint8 INVENTORY_SLOT_ITEM_START = 23, INVENTORY_SLOT_ITEM_END = 39;
constexpr uint8 EQUIPMENT_SLOT_START = 0, EQUIPMENT_SLOT_BODY = 3, EQUIPMENT_SLOT_TABARD = 18, EQUIPMENT_SLOT_END = 19;
constexpr uint8 BANK_SLOT_BAG_START = 67, BANK_SLOT_BAG_END = 74, BUYBACK_SLOT_START = 74, BUYBACK_SLOT_END = 86;
constexpr uint8 KEYRING_SLOT_START = 86, CURRENCYTOKEN_SLOT_END = 150, MAX_BAG_SIZE = 36;
constexpr uint16 PLAYER_FIELD_INV_SLOT_HEAD = 10, CONTAINER_FIELD_SLOT_1 = 10;

class Bag : public Item
{
public:
    Bag() { bagItem = true; guid = {0x4000000000000041}; }
    Item* GetItemByPos(uint8 slot) const;
    uint32 GetBagSize() const { return size; }
    ObjectGuid GetGuidValue(uint16 field) const
    {
        if (field < CONTAINER_FIELD_SLOT_1)
            return Item::GetGuidValue(field);
        return links.at((field - CONTAINER_FIELD_SLOT_1) / 2);
    }
    uint32 size = 4;
    std::array<Item*, MAX_BAG_SIZE> m_bagslot{};
    std::array<ObjectGuid, MAX_BAG_SIZE> links{};
};

Bag* Item::ToBag() { return IsBag() ? static_cast<Bag*>(this) : nullptr; }

class Player;
struct WorldSession
{
    Player* player;
    Player* GetPlayer() const { return player; }
    uint64 GetPB59SessionIncarnation() const { return incarnation; }
    bool PlayerLoading() const { return loading; }
    bool PlayerLogout() const { return logout; }
    bool IsLoggingOut() const { return logout; }
    uint64 incarnation = 71;
    bool loading = false, logout = false;
};

enum : uint8
{
    ADDITIONAL_SAVING_INVENTORY_AND_GOLD = 1,
    ADDITIONAL_SAVING_QUEST_STATUS = 2,
    ADDITIONAL_SAVING_ACHIEVEMENTS = 4
};

class Player
{
public:
    struct PB59InventorySlotLinks { Item const* item; ObjectGuid fieldGuid; ObjectGuid containerGuid; };
    std::optional<PB59InventorySlotLinks> ReadPB59InventorySlotLinks(uint16 pos,
        bool includeForwardSlots = false) const;
    std::optional<PB59InventorySlotLinks> CheckPB59InventoryItemSave(uint16 pos, Item const* expected) const;
    bool AppendPB59InventoryItemSave(uint16 pos, Item const* expected,
        Transaction<CharacterDatabaseConnection>& transaction,
        PB59::Recovery::InventoryWriteValues* values = nullptr) const;
    bool AppendPB59InventorySaveBatch(PB59::Stamp const& stamp,
        Transaction<CharacterDatabaseConnection>& transaction, PB59::SaveEvidence* membership = nullptr,
        PB59::Recovery::ExpectedInventoryWrites* expectedWrites = nullptr,
        std::optional<std::span<uint32 const>> originalItems = std::nullopt) const;
    class PB59PreparedRecoverySave;
    class PB59PreparedForwardCustody;
    class PB59PendingRecoverySaves;
    class PB59InventorySaveService;
    using PB59RecoveryWriteFence = PB59::InventoryWriteFence<256>;
    using PB59TrackedInventoryWrites = PB59::PendingInventoryWrites<256, 256, CharacterDatabaseConnection>;
    PB59::InventoryWriteSubmission TryPB59TrackedStandaloneSave(
        PB59TrackedInventoryWrites& writes, bool create, bool logout);
    static bool PollPB59TrackedStandaloneSave(PB59TrackedInventoryWrites& writes);
    static bool DrainPB59TrackedStandaloneSavesForShutdown(PB59TrackedInventoryWrites& writes);
    static std::unique_ptr<PB59PreparedRecoverySave> PreparePB59RecoverySavePayload(
        PB59RecoveryWriteFence& fence, Player const* owner, PB59::Recovery::Operation operation,
        PB59::TransactionAdmission::MutationScope const& scope, PB59::Stamp stamp);
    static int CheckRecoveryPayload();
    static int CheckPendingRecoverySaves();
    static int CheckSharedSaveService();
    static int CheckForwardServiceLifetime();
    static int CheckRecoveryMarkerService();
    static int CheckScheduledSaveService();
    static int CheckForwardCustody();
    static int CheckContinuousRecoveryCustody();
    static int CheckSerializedForwardContinuation();
    static int CheckExactRecoveryMembership();
    std::optional<PB59::Stamp> CapturePB59InventoryStamp() const;
    std::optional<PB59::InventorySlotFacts> CapturePB59InventorySlot(uint16 pos) const;
    Item* GetItemByPos(uint16 pos) const;
    Item* GetItemByPos(uint8 bag, uint8 slot) const;
    Bag* GetBagByPos(uint8 bag) const;
    ObjectGuid GetGUID() const { if (ownerReads) ++*ownerReads; return owner; }
    uint64 GetPB59OwnerIncarnation() const { return _pb59Transaction.OwnerIncarnation(); }
    ObjectGuid GetLootGUID() const { return loot; }
    ObjectGuid GetGuidValue(uint16 field) const { return fields.at((field - PLAYER_FIELD_INV_SLOT_HEAD) / 2); }
    WorldSession* GetSession() const { return &session; }
    bool IsInWorld() const { return true; }
    bool IsAlive() const { return true; }
    bool IsInCombat() const { return inCombat; }
    bool IsBeingTeleportedFar() const { return false; }
    bool IsBeingTeleportedNear() const { return false; }
    bool HasPB59UnsettledOriginals() const { return false; }
    bool AdditionalSaveDue(uint32 elapsed);
    void AppendAdditionalSave(CharacterDatabaseTransaction const& transaction);
    void SaveInventoryAndGoldToDB(CharacterDatabaseTransaction const& transaction)
    {
        RecordScheduledSave(1, transaction);
        if (duringAdditionalSave)
            duringAdditionalSave();
    }
    void _SaveQuestStatus(CharacterDatabaseTransaction const& transaction) { RecordScheduledSave(2, transaction); }
    void _SaveDailyQuestStatus(CharacterDatabaseTransaction const& transaction) { RecordScheduledSave(3, transaction); }
    void _SaveWeeklyQuestStatus(CharacterDatabaseTransaction const& transaction)
    {
        RecordScheduledSave(4, transaction);
    }
    void _SaveSeasonalQuestStatus(CharacterDatabaseTransaction const& transaction)
    {
        RecordScheduledSave(5, transaction);
    }
    void _SaveMonthlyQuestStatus(CharacterDatabaseTransaction const& transaction)
    {
        RecordScheduledSave(6, transaction);
    }
    void _SaveSkills(CharacterDatabaseTransaction const& transaction) { RecordScheduledSave(8, transaction); }
    void SaveGoldToDB(CharacterDatabaseTransaction const& transaction) { RecordScheduledSave(9, transaction); }
    void RecordScheduledSave(unsigned category, CharacterDatabaseTransaction const& transaction)
    {
        scheduledTrace.push_back(category);
        transaction->Append(new TrackedStatement(CHAR_REP_INVENTORY_ITEM, 4));
    }
    void SaveToDBWithEvidence(CharacterDatabaseTransaction transaction, bool, bool, PB59::SaveEvidence*)
    {
        transaction->Append(new TrackedStatement(CHAR_REP_INVENTORY_ITEM, 4));
        if (duringStandaloneBuild)
            duringStandaloneBuild();
    }
    bool ArmRecovery(PB59::TransactionAdmission::Ticket ticket)
    {
        if (!_pb59Equipment.PrepareInventoryReservation(owner.value, {}))
            return false;
        _pb59Equipment.SetInventoryQuarantined(true);
        return _pb59Transaction.RequireRecovery(ticket);
    }

    struct Timer { Item* item; EnchantmentSlot slot; uint32 leftduration; };
    ObjectGuid owner{0x1234567800000053}, loot{};
    mutable WorldSession session{this};
    bool inCombat = false;
    bool m_itemUpdateQueueBlocked = false;
    std::vector<Timer> m_enchantDuration;
    std::set<ObjectGuid> m_refundableItems;
    std::vector<Item*> m_itemUpdateQueue;
    PB59::EquipmentCaptureState _pb59Equipment;
    PB59::TransactionAdmission _pb59Transaction;
    uint32 m_additionalSaveTimer = 0;
    uint8 m_additionalSaveMask = 0;
    std::vector<unsigned> scheduledTrace;
    struct AchievementSaveDouble
    {
        Player& owner;
        void SaveToDB(CharacterDatabaseTransaction const& transaction) { owner.RecordScheduledSave(7, transaction); }
    } scheduledAchievements{*this};
    AchievementSaveDouble* m_achievementMgr = &scheduledAchievements;
    std::function<void()> duringAdditionalSave;
    std::function<void()> duringStandaloneBuild;
    unsigned* ownerReads = nullptr;
    std::array<Item*, CURRENCYTOKEN_SLOT_END> m_items{};
    std::array<ObjectGuid, CURRENCYTOKEN_SLOT_END> fields{};
};

struct Inventory
{
    explicit Inventory(bool inBag)
    {
        if (inBag)
        {
            bag.slot = INVENTORY_SLOT_BAG_START;
            player.m_items[bag.slot] = &bag;
            player.fields[bag.slot] = bag.guid;
            item.slot = 1;
            item.m_container = &bag;
            item.contained = bag.guid;
            bag.m_bagslot[item.slot] = &item;
            bag.links[item.slot] = item.guid;
        }
        else
        {
            item.slot = INVENTORY_SLOT_ITEM_START;
            player.m_items[item.slot] = &item;
            player.fields[item.slot] = item.guid;
        }
        position = item.GetPos();
    }
    Player player;
    Bag bag;
    Item item;
    uint16 position;
};

bool TransactionTask::Execute() { std::abort(); }
int TransactionTask::ExecuteWithCode()
{
    m_conn->statements = m_trans->GetSize();
    return m_conn->code;
}

#include "ItemInstanceSaveDefinitions.inc"

static unsigned Checks = 0;
#define ITEM_CHECK(value) do { \
    ++Checks; \
    if (!(value)) \
    { \
        std::cerr << "item instance save line " << __LINE__ << '\n'; \
        return 1; \
    } \
} while (false)

static bool MatchesStatement(PB59::Recovery::InventorySaveStatement const& saved, PreparedStatementBase const& staged)
{
    return saved.index == staged.GetIndex() && std::ranges::equal(saved.parameters, staged.GetParameters(),
        [](auto const& a, auto const& b) { return a.data == b.data; });
}

static int CheckInventoryLinks()
{
    unsigned const before = Checks;
    for (bool inBag : {false, true})
    {
        for (ItemUpdateState state : {ITEM_NEW, ITEM_CHANGED})
        {
            Inventory view(inBag);
            view.item.uState = state;
            auto facts = view.player.CapturePB59InventorySlot(view.position);
            ITEM_CHECK(facts && facts->item && facts->item->guid == view.item.guid.GetRawValue());
            ITEM_CHECK(facts->bag == (inBag ? view.bag.guid.GetRawValue() : 0));
            view.item.wrapped = state == ITEM_CHANGED;
            InspectTransaction transaction;
            ITEM_CHECK(view.player.AppendPB59InventoryItemSave(view.position, &view.item, transaction));
            ITEM_CHECK(transaction.GetSize() == (view.item.wrapped ? 3u : 2u));
            auto const& link = transaction.StatementAt(0);
            auto const& parameters = link.GetParameters();
            ITEM_CHECK(link.GetIndex() == CHAR_REP_INVENTORY_ITEM);
            ITEM_CHECK(std::get<uint64>(parameters.at(0).data) == view.player.owner.value);
            ITEM_CHECK(std::get<uint32>(parameters.at(1).data) == (inBag ? view.bag.guid.GetCounter() : 0));
            ITEM_CHECK(std::get<uint8>(parameters.at(2).data) == view.item.slot);
            ITEM_CHECK(std::get<uint32>(parameters.at(3).data) == view.item.guid.GetCounter());
            ITEM_CHECK(transaction.StatementAt(1).GetIndex() ==
                (state == ITEM_NEW ? CHAR_REP_ITEM_INSTANCE : CHAR_UPD_ITEM_INSTANCE));
            if (view.item.wrapped)
            {
                ITEM_CHECK(transaction.StatementAt(2).GetIndex() == CHAR_UPD_GIFT_OWNER);
                ITEM_CHECK(!view.player.CapturePB59InventorySlot(view.position));
            }
            ITEM_CHECK(view.item.uState == state && !view.item.stateChanges && !CharacterDatabase.committed);
        }
    }
    {
        Inventory view(false);
        view.player.fields[view.item.slot] = {};
        view.player.m_items[view.item.slot] = nullptr;
        view.item.slot = 0;
        view.player.fields[0] = view.item.guid;
        view.player.m_items[0] = &view.item;
        InspectTransaction transaction;
        ITEM_CHECK(view.player.AppendPB59InventoryItemSave(view.item.GetPos(), &view.item, transaction));
        ITEM_CHECK(transaction.GetSize() == 2);
        ITEM_CHECK(std::get<uint8>(transaction.StatementAt(0).GetParameters().at(2).data) == 0);
    }
    for (unsigned fault = 0; fault < 14; ++fault)
    {
        Inventory view(true);
        Bag wrongContainer;
        wrongContainer.slot = view.bag.slot;
        switch (fault)
        {
            case 0: view.bag.m_bagslot[view.item.slot] = nullptr; break;
            case 1: view.bag.links[view.item.slot] = {}; break;
            case 2: view.item.owner = {777}; break;
            case 3: view.item.contained = view.player.owner; break;
            case 4: view.item.m_container = &wrongContainer; break;
            case 5: ++view.item.slot; break;
            case 6: view.bag.size = MAX_BAG_SIZE + 1; break;
            case 7: view.bag.size = view.item.slot; break;
            case 8: view.bag.owner = {777}; break;
            case 9: view.player.fields[view.bag.slot] = {777}; break;
            case 10: view.bag.m_container = &wrongContainer; break;
            case 11: view.bag.uState = ITEM_REMOVED; break;
            case 12: view.bag.contained = {777}; break;
            case 13:
                view.bag.guid = {0x4000000000000000};
                view.player.fields[view.bag.slot] = view.bag.guid;
                view.item.contained = view.bag.guid;
                break;
        }
        InspectTransaction transaction;
        ITEM_CHECK(!view.player.CapturePB59InventorySlot(view.position));
        ITEM_CHECK(!view.player.AppendPB59InventoryItemSave(view.position, &view.item, transaction));
        ITEM_CHECK(transaction.GetSize() == 0 && !view.item.stateChanges);
    }
    for (unsigned fault = 0; fault < 12; ++fault)
    {
        Inventory view(false);
        Item substitute; // Same GUID and no identity at the requested native slot.
        Item const* expected = &view.item;
        switch (fault)
        {
            case 0: expected = &substitute; break;
            case 1: expected = nullptr; break;
            case 2: view.item.uState = ITEM_UNCHANGED; break;
            case 3: view.item.uState = ITEM_REMOVED; break;
            case 4: view.item.refundable = true; break;
            case 5: view.player.m_refundableItems.insert(view.item.guid); break;
            case 6: view.player.m_enchantDuration.push_back({&view.item, SlotZero, 80}); break;
            case 7: view.item.inTrade = true; break;
            case 8: view.player.loot = view.item.guid; break;
            case 9: view.item.tradable = true; break;
            case 10: view.item.wrapped = true; view.item.uState = ITEM_NEW; break;
            case 11: view.player.m_itemUpdateQueueBlocked = true; break;
        }
        InspectTransaction transaction;
        ITEM_CHECK(!view.player.AppendPB59InventoryItemSave(view.position, expected, transaction));
        ITEM_CHECK(transaction.GetSize() == 0 && !view.item.stateChanges);
        if (fault == 6)
        {
            auto facts = view.player.CapturePB59InventorySlot(view.position);
            ITEM_CHECK(facts && facts->item && facts->item->enchants[0].duration == 80);
        }
    }
    {
        Inventory view(false);
        view.player.fields[view.item.slot] = {};
        view.player.m_items[view.item.slot] = nullptr;
        auto const empty = view.player.CapturePB59InventorySlot(view.position);
        ITEM_CHECK(empty && !empty->item);
        InspectTransaction transaction;
        ITEM_CHECK(!view.player.AppendPB59InventoryItemSave(view.position, &view.item, transaction));
        for (uint8 slot : {EQUIPMENT_SLOT_BODY, EQUIPMENT_SLOT_TABARD, BANK_SLOT_BAG_START, BUYBACK_SLOT_START})
            ITEM_CHECK(!view.player.AppendPB59InventoryItemSave(
                (uint16(INVENTORY_SLOT_BAG_0) << 8) | slot, &view.item, transaction));
        ITEM_CHECK(transaction.GetSize() == 0);
    }
    {
        Inventory view(false);
        CharacterDatabase.failOn = CHAR_UPD_ITEM_INSTANCE;
        bool failed = false;
        try
        {
            InspectTransaction prepared;
            (void)view.player.AppendPB59InventoryItemSave(view.position, &view.item, prepared);
        }
        catch (std::bad_alloc const&)
        {
            failed = true;
        }
        CharacterDatabase.failOn = -1;
        ITEM_CHECK(failed && !CharacterDatabase.committed && TrackedStatement::Live == 0);
        ITEM_CHECK(view.item.uState == ITEM_CHANGED && !view.item.stateChanges);
    }
    std::cout << Checks - before << " PB59 inventory-link save checks PASS\n";
    return 0;
}

namespace StoreStatement = PB59::Custody::Statement;
struct FixtureStoreSession
{
    std::uint64_t generation = 0;
    bool durable = true;
    bool abandoned = false;
    std::size_t executions = 0;
    std::function<void()> beforeCommit;
    std::array<uint64, PB59::Custody::MaximumMembers> forwardMembers{};

    bool BeginAttested() noexcept { return !abandoned; }
    bool CommitDurably() noexcept
    {
        if (beforeCommit)
            beforeCommit();
        return durable;
    }
    void Abandon() noexcept { abandoned = true; }

    std::optional<std::uint64_t> ReadInteger(std::string_view sql,
        std::span<PB59::Custody::Parameter const> params) noexcept
    {
        if (sql == StoreStatement::LockStore)
            return generation;
        if (sql == StoreStatement::LockPriorCustody || sql == StoreStatement::CountActive)
            return 0;
        if (sql == StoreStatement::LockRoot)
            return 1;
        if (sql == StoreStatement::LockRootMember)
        {
            auto const item = std::get<std::uint64_t>(params.back());
            return item == 50 || item == 41 ? std::optional<std::uint64_t>(1) : std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<std::uint64_t> Execute(std::string_view sql,
        std::span<PB59::Custody::Parameter const> params) noexcept
    {
        ++executions;
        if (sql == StoreStatement::AdvanceGeneration)
            generation = std::get<std::uint64_t>(params.front());
        if (sql == StoreStatement::InsertMember)
            forwardMembers[std::get<uint64>(params[4])] = std::get<uint64>(params[5]);
        return 1;
    }
};


struct InventoryBatchFixture
{
    explicit InventoryBatchFixture(uint64 guid = 0)
    {
        auto& player = inventory.player;
        if (guid)
        {
            player.owner = {guid};
            base.owner = base.contained = player.owner;
            inventory.bag.owner = inventory.bag.contained = player.owner;
            inventory.item.owner = player.owner;
        }
        inventory.bag.uState = ITEM_UNCHANGED;
        inventory.item.uQueuePos = 2;
        base.guid = {0x4000000000000032};
        base.uState = ITEM_NEW;
        base.slot = INVENTORY_SLOT_ITEM_START;
        base.uQueuePos = 0;
        player.m_items[base.slot] = &base;
        player.fields[base.slot] = base.guid;
        player.m_itemUpdateQueue = {&base, nullptr, &inventory.item};
        player._pb59Equipment.Bind();
        stamp = *player._pb59Equipment.Capture();
    }

    Inventory inventory{true};
    Item base;
    PB59::Stamp stamp;
};

template<class Command>
static bool RunForwardFixture(Player::PB59PreparedForwardCustody& prepared, Player& actor,
    PB59::Custody::AdmissionReceipt&& admission, Command&& command)
{
    return prepared.RunAfterMarker(std::move(admission), [&](ObjectGuid) { return &actor; },
        [](Player const&, Player const&, auto const&) { return std::optional(true); },
        [&](Player& live, Player&, bool) { std::forward<Command>(command)(live); });
}

int Player::CheckForwardCustody()
{
    using namespace PB59::Custody;
    unsigned const before = Checks;
    StoreScope const scope{490, 1, {3}};
    auto place = [](Player& actor, Item& item, uint8 slot, uint32 counter)
    {
        item.guid = ObjectGuid::Create<HighGuid::Item>(counter);
        item.owner = item.contained = actor.owner;
        item.slot = slot;
        actor.m_items[slot] = &item;
        actor.fields[slot] = item.guid;
    };

    // The approved producer includes the cosmetic equipment slots and the
    // bag contents in order, while the bag GUID itself stays out of the store.
    {
        InventoryBatchFixture fixture(83);
        auto& actor = fixture.inventory.player;
        Item shirt, tabard;
        place(actor, shirt, EQUIPMENT_SLOT_BODY, 251);
        place(actor, tabard, EQUIPMENT_SLOT_TABARD, 252);
        PB59RecoveryWriteFence fence;
        FixtureStoreSession session;
        Writer writer(session, scope);
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        auto prepared = PB59PreparedForwardCustody::Prepare(fence, actor, actor, {}, std::move(*reservation));
        ITEM_CHECK(prepared && session.executions == 1 && actor._pb59Transaction.CanBegin());
        ITEM_CHECK(!actor.CapturePB59InventorySlot(shirt.GetPos()));
        ITEM_CHECK(!fence.TryTrackWrite(83) && fence.TryTrackWrite(84));
        auto request = prepared->BeginMarker(actor, actor);
        ITEM_CHECK(request && !prepared->BeginMarker(actor, actor) && session.executions == 1);
        auto result = std::move(*request).Write(writer);
        ITEM_CHECK(result.status == WriteStatus::InsertedDurably && result.admission);
        ITEM_CHECK(result.attempt == (Attempt{1, 1}) && session.executions == 11);
        std::array const expectedMembers{251u, 252u, 50u, 41u, 0u};
        ITEM_CHECK(std::ranges::equal(std::span(session.forwardMembers).first(expectedMembers.size()),
            expectedMembers));
        unsigned calls = 0;
        bool permitted = false;
        auto command = [&](Player& resolved)
        {
            ++calls;
            permitted = &resolved == &actor && resolved._pb59Transaction.CanBegin() && !fence.TryTrackWrite(83);
        };
        ITEM_CHECK(RunForwardFixture(*prepared, actor, std::move(*result.admission), command));
        ITEM_CHECK(calls == 1 && permitted);
        ITEM_CHECK(!RunForwardFixture(*prepared, actor, std::move(*result.admission), command) && calls == 1);
        ITEM_CHECK(!fence.TryTrackWrite(83));
        prepared.reset();
        ITEM_CHECK(!fence.TryTrackWrite(83) && fence.HasUnresolvedCustody());
    }

    enum class Refusal { Equipment, BagLink, Counter, Owner, Session, Combat, BusyWriter, Oversized, StaleReservation };
    for (auto fault : {Refusal::Equipment, Refusal::BagLink, Refusal::Counter, Refusal::Owner, Refusal::Session,
        Refusal::Combat, Refusal::BusyWriter, Refusal::Oversized, Refusal::StaleReservation})
    {
        InventoryBatchFixture fixture(fault == Refusal::Owner ? uint64(83) | (uint64(1) << 32) : 83);
        auto& [actor, bag, member, position] = fixture.inventory;
        PB59RecoveryWriteFence fence;
        std::optional<PB59RecoveryWriteFence::Writer> busy;
        std::array<Item, EQUIPMENT_SLOT_END + INVENTORY_SLOT_ITEM_END - INVENTORY_SLOT_ITEM_START + MAX_BAG_SIZE> full;
        if (fault == Refusal::Equipment)
            actor.fields[EQUIPMENT_SLOT_TABARD] = fixture.base.guid;
        if (fault == Refusal::BagLink)
            bag.links[member.slot] = fixture.base.guid;
        if (fault == Refusal::Counter)
        {
            member.guid.value |= uint64(1) << 32;
            bag.links[member.slot] = member.guid;
        }
        if (fault == Refusal::Session)
            actor.session.incarnation = 0;
        if (fault == Refusal::Combat)
            actor.inCombat = true;
        if (fault == Refusal::BusyWriter)
        {
            auto writer = fence.TryTrackWrite(83);
            ITEM_CHECK(writer);
            busy.emplace(std::move(*writer));
        }
        if (fault == Refusal::Oversized)
        {
            uint32 next = 0;
            for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot, ++next)
                place(actor, full[next], slot, 500 + next);
            for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot, ++next)
                place(actor, full[next], slot, 500 + next);
            bag.size = MAX_BAG_SIZE;
            for (uint8 slot = 0; slot < MAX_BAG_SIZE; ++slot, ++next)
            {
                auto& item = full[next];
                item.guid = ObjectGuid::Create<HighGuid::Item>(500 + next);
                item.owner = actor.owner;
                item.contained = bag.guid;
                item.m_container = &bag;
                item.slot = slot;
                bag.m_bagslot[slot] = &item;
                bag.links[slot] = item.guid;
            }
        }
        FixtureStoreSession session;
        Writer writer(session, scope);
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        if (fault == Refusal::StaleReservation)
            ITEM_CHECK(ForwardReservation(std::move(*reservation)).Describe());
        ITEM_CHECK(!PB59PreparedForwardCustody::Prepare(fence, actor, actor, {}, std::move(*reservation)));
        busy.reset();
        ITEM_CHECK(session.executions == 1 && !fence.HasUnresolvedCustody() && fence.TryTrackWrite(actor.owner.value));
    }

    enum class Reply { Current, BeforeBegin, Dropped, Unconfirmed, WrongScope, WrongAttempt, WrongKind, WrongItems,
        OtherActor, NewSession, ChangedRevision, MovedItem, ReplacedBag, InCombat, StaleBeforeBegin };
    for (auto reply : {Reply::Current, Reply::BeforeBegin, Reply::Dropped, Reply::Unconfirmed, Reply::WrongScope,
        Reply::WrongAttempt, Reply::WrongKind, Reply::WrongItems, Reply::OtherActor, Reply::NewSession,
        Reply::ChangedRevision, Reply::MovedItem, Reply::ReplacedBag, Reply::InCombat, Reply::StaleBeforeBegin})
    {
        InventoryBatchFixture fixture(83), replacement(83);
        auto& actor = fixture.inventory.player;
        PB59RecoveryWriteFence fence;
        FixtureStoreSession session, foreignSession;
        Writer writer(session, scope);
        StoreScope foreignScope = scope;
        if (reply == Reply::WrongScope)
            ++foreignScope.epoch.front();
        Writer foreign(foreignSession, foreignScope);
        ITEM_CHECK(writer.AllocateGeneration() == 1 && foreign.AllocateGeneration() == 1);
        if (reply == Reply::WrongKind)
            ITEM_CHECK(writer.ReserveForwardAttempt());
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        uint64 const ordinal = reservation->ReservedAttempt()->ordinal;
        auto prepared = PB59PreparedForwardCustody::Prepare(fence, actor, actor, {}, std::move(*reservation));
        ITEM_CHECK(prepared);
        if (reply == Reply::StaleBeforeBegin)
        {
            ++actor.session.incarnation;
            ITEM_CHECK(!prepared->BeginMarker(actor, actor));
            prepared.reset();
            ITEM_CHECK(!fence.HasUnresolvedCustody() && session.executions == 1);
            continue;
        }

        std::array<uint32, 2> items{50, 41};
        ItemWriteEvidence evidence{83, actor.GetPB59OwnerIncarnation(), actor.session.incarnation, ordinal,
            fixture.stamp.session, fixture.stamp.revision, items};
        auto foreignReservation = foreign.ReserveForwardAttempt();
        ITEM_CHECK(foreignReservation);
        if (reply == Reply::WrongAttempt)
        {
            // Leave ticket and evidence unchanged, so only the attempt differs.
            auto skipped = std::move(*foreignReservation);
            ITEM_CHECK(skipped.Describe());
            foreignReservation.reset();
            auto wrong = foreign.ReserveForwardAttempt();
            ITEM_CHECK(wrong);
            foreignReservation.emplace(std::move(*wrong));
        }
        if (reply == Reply::WrongItems)
            ++items.back();

        unsigned calls = 0;
        auto command = [&](Player&) { ++calls; };
        if (reply == Reply::BeforeBegin)
        {
            auto result = foreign.InsertForward(std::move(*foreignReservation), evidence);
            ITEM_CHECK(result.admission && !RunForwardFixture(*prepared, actor, std::move(*result.admission), command));
            ITEM_CHECK(!calls);
            prepared.reset();
            ITEM_CHECK(!fence.HasUnresolvedCustody());
            continue;
        }

        auto request = prepared->BeginMarker(actor, actor);
        ITEM_CHECK(request);
        if (reply == Reply::Dropped)
        {
            request.reset();
            prepared.reset();
            ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
            continue;
        }
        session.durable = reply != Reply::Unconfirmed;
        auto result = [&]
        {
            if (reply == Reply::WrongScope || reply == Reply::WrongAttempt || reply == Reply::WrongItems)
                return foreign.InsertForward(std::move(*foreignReservation), evidence);
            if (reply == Reply::WrongKind)
            {
                // Manufacture genuine recovery authority for the same actor.
                // Use the same numeric attempt as the pending forward marker.
                auto const root = foreign.InsertForward(std::move(*foreignReservation), evidence);
                if (root.status != WriteStatus::InsertedDurably)
                    return WriteResult{};
                auto reserved = foreign.ReserveRecoveryAttempt(root.attempt);
                return reserved ? foreign.InsertRecovery(std::move(*reserved), {root.attempt, evidence, 0, 1, 1}) :
                    WriteResult{};
            }
            return std::move(*request).Write(writer);
        }();
        if (reply == Reply::Unconfirmed)
        {
            ITEM_CHECK(result.status == WriteStatus::Unconfirmed && !result.admission && session.abandoned);
            prepared.reset();
            ITEM_CHECK(!calls && fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
            continue;
        }
        if (reply == Reply::NewSession)
            ++actor.session.incarnation;
        if (reply == Reply::ChangedRevision)
            actor._pb59Equipment.Invalidate();
        if (reply == Reply::MovedItem)
        {
            actor.fields[fixture.base.slot] = {};
            actor.m_items[fixture.base.slot] = nullptr;
            place(actor, fixture.base, INVENTORY_SLOT_ITEM_START + 1, 50);
        }
        if (reply == Reply::ReplacedBag)
        {
            auto& bag = fixture.inventory.bag;
            bag.guid = ObjectGuid::Create<HighGuid::Item>(299);
            actor.fields[bag.slot] = bag.guid;
            fixture.inventory.item.contained = bag.guid;
        }
        if (reply == Reply::InCombat)
            actor.inCombat = true;

        ITEM_CHECK(result.admission);
        auto& resolved = reply == Reply::OtherActor ? replacement.inventory.player : actor;
        ITEM_CHECK(RunForwardFixture(*prepared, resolved, std::move(*result.admission), command) ==
            (reply == Reply::Current));
        ITEM_CHECK(calls == (reply == Reply::Current ? 1u : 0u));
        if (reply == Reply::WrongScope || reply == Reply::WrongAttempt || reply == Reply::WrongKind ||
            reply == Reply::WrongItems)
        {
            auto exact = std::move(*request).Write(writer);
            ITEM_CHECK(exact.admission &&
                !RunForwardFixture(*prepared, actor, std::move(*exact.admission), command) && !calls);
        }
        prepared.reset();
        ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
    }

    std::cout << Checks - before << " PB59 forward actor custody checks PASS\n";
    return 0;
}

int Player::CheckSerializedForwardContinuation()
{
    using namespace PB59::Custody;
    using Ledger = PB59::TransactionAdmission;
    unsigned const before = Checks;
    StoreScope const scope{490, 1, {23}};
    enum class Reply
    {
        DirectGrant, StripThenGrant, SenderUnbound, SenderLeftBeforeMarker, LostAcknowledgement,
        MissingBot, MissingSender, ReplacedBot, ReplacedSender, ReloggedSender, Disabled,
        UnknownProgression, SourcesUnavailable, MasterChanged, BotChangesInPlan, SenderChangesInPlan
    };
    for (auto reply : {Reply::DirectGrant, Reply::StripThenGrant, Reply::SenderUnbound,
        Reply::SenderLeftBeforeMarker, Reply::LostAcknowledgement, Reply::MissingBot, Reply::MissingSender,
        Reply::ReplacedBot, Reply::ReplacedSender, Reply::ReloggedSender, Reply::Disabled,
        Reply::UnknownProgression, Reply::SourcesUnavailable, Reply::MasterChanged,
        Reply::BotChangesInPlan, Reply::SenderChangesInPlan})
    {
        InventoryBatchFixture fixture(83), otherBot(83);
        auto& bot = fixture.inventory.player;
        Player sender, otherSender;
        sender.owner = otherSender.owner = ObjectGuid::Create<HighGuid::Player>(84);
        PB59RecoveryWriteFence fence;
        FixtureStoreSession session;
        Writer writer(session, scope);
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        auto reserved = writer.ReserveForwardAttempt();
        ITEM_CHECK(reserved);
        if (reply == Reply::SenderUnbound)
            sender.session.player = &otherSender;

        std::string argument = "progression";
        bool const bis = reply == Reply::StripThenGrant;
        auto prepared = PB59PreparedForwardCustody::Prepare(fence, bot, sender, {argument, bis}, std::move(*reserved));
        if (reply == Reply::SenderUnbound)
        {
            ITEM_CHECK(!prepared && !fence.HasUnresolvedCustody() && session.executions == 1);
            continue;
        }
        ITEM_CHECK(prepared);
        if (reply == Reply::SenderLeftBeforeMarker)
            sender.session.logout = true;
        auto request = prepared->BeginMarker(bot, sender);
        if (reply == Reply::SenderLeftBeforeMarker)
        {
            ITEM_CHECK(!request && session.executions == 1);
            prepared.reset();
            ITEM_CHECK(!fence.HasUnresolvedCustody() && fence.TryTrackWrite(83));
            continue;
        }
        ITEM_CHECK(request && session.executions == 1 && !fence.TryTrackWrite(83));

        session.durable = reply != Reply::LostAcknowledgement;
        auto result = std::move(*request).Write(writer);
        if (reply == Reply::LostAcknowledgement)
        {
            ITEM_CHECK(result.status == WriteStatus::Unconfirmed && !result.admission);
            prepared.reset();
            ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
            continue;
        }
        ITEM_CHECK(result.admission);

        Player* connectedBot = &bot;
        Player* connectedSender = &sender;
        if (reply == Reply::MissingBot || reply == Reply::ReplacedBot)
            connectedBot = reply == Reply::MissingBot ? nullptr : &otherBot.inventory.player;
        if (reply == Reply::MissingSender || reply == Reply::ReplacedSender)
            connectedSender = reply == Reply::MissingSender ? nullptr : &otherSender;
        if (reply == Reply::ReloggedSender)
            ++sender.session.incarnation;

        // These values can change while the durable reply is in flight. The
        // continuation receives the original command values and only the live policies.
        argument.assign("overwritten queue buffer");
        bool const enabled = reply != Reply::Disabled;
        bool const progressionKnown = reply != Reply::UnknownProgression;
        bool const sourcesReady = reply != Reply::SourcesUnavailable;
        Player const* master = reply == Reply::MasterChanged ? &otherSender : &sender;
        struct Plan
        {
            unsigned cap;
            unsigned sourcesVersion;
            bool strip;
        };
        unsigned liveCap = 52;
        unsigned liveSourcesVersion = 2;
        unsigned rebuilds = 0, strips = 0, grants = 0;
        bool correctInput = false, executorReady = false;
        std::vector<ObjectGuid> lookups;
        auto resolve = [&](ObjectGuid guid) -> Player*
        {
            lookups.push_back(guid);
            if (guid == bot.owner)
                return connectedBot;
            if (guid == sender.owner)
                return connectedSender;
            return nullptr;
        };
        auto rebuild = [&](Player const& liveBot, Player const& liveSender,
            PB59PreparedForwardCustody::CommandRequest const& input) -> std::optional<Plan>
        {
            ++rebuilds;
            correctInput = &liveBot == &bot && &liveSender == &sender &&
                input.argument == "progression" && input.bis == bis && !grants && !strips &&
                !fence.TryTrackWrite(83) && session.executions == 7;
            if (!enabled || !progressionKnown || !sourcesReady || &liveSender != master)
                return std::nullopt;
            if (reply == Reply::BotChangesInPlan)
                bot._pb59Equipment.Invalidate();
            if (reply == Reply::SenderChangesInPlan)
                connectedSender = &otherSender;
            return Plan{liveCap, liveSourcesVersion, input.bis};
        };
        auto execute = [&](Player& liveBot, Player& liveSender, Plan plan)
        {
            executorReady = &liveBot == &bot && &liveSender == &sender && liveBot._pb59Transaction.CanBegin() &&
                plan.cap == 64 && plan.sourcesVersion == 3 && !fence.TryTrackWrite(83);
            if (plan.strip)
            {
                Ledger::MutationScope batch(liveBot._pb59Transaction);
                if (batch.GetTicket())
                    ++strips;
            }
            ++grants;
        };
        liveCap = 64;
        liveSourcesVersion = 3;
        bool const accepted = reply == Reply::DirectGrant || reply == Reply::StripThenGrant;
        bool const current = reply != Reply::MissingBot && reply != Reply::MissingSender &&
            reply != Reply::ReplacedBot && reply != Reply::ReplacedSender && reply != Reply::ReloggedSender;
        bool const rebuiltPlan = current && enabled && progressionKnown && sourcesReady && master == &sender;

        ITEM_CHECK(!grants && !strips && !rebuilds);
        ITEM_CHECK(prepared->RunAfterMarker(std::move(*result.admission), resolve, rebuild, execute) == accepted);
        ITEM_CHECK(rebuilds == unsigned(current) && (correctInput || !current));
        ITEM_CHECK(grants == unsigned(accepted) && strips == unsigned(accepted && bis) && executorReady == accepted);
        ITEM_CHECK(lookups.size() == (rebuiltPlan ? 4u : 2u) && lookups[0] == bot.owner && lookups[1] == sender.owner);
        if (rebuiltPlan)
            ITEM_CHECK(lookups[2] == bot.owner && lookups[3] == sender.owner);
        ITEM_CHECK(!prepared->RunAfterMarker(std::move(*result.admission), resolve, rebuild, execute));
        ITEM_CHECK(lookups.size() == (rebuiltPlan ? 4u : 2u) && grants == unsigned(accepted));
        prepared.reset();
        ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
    }
    std::cout << Checks - before << " PB59 serialized forward continuation checks PASS\n";
    return 0;
}

static int CheckInventoryBatch()
{
    unsigned const before = Checks;
    {
        InventoryBatchFixture fixture;
        auto& view = fixture.inventory;
        auto const queue = view.player.m_itemUpdateQueue;
        InspectTransaction transaction;
        view.item.wrapped = true;
        PB59::Recovery::ExpectedInventoryWrites writes;
        ITEM_CHECK(view.player.AppendPB59InventorySaveBatch(fixture.stamp, transaction, nullptr, &writes));
        ITEM_CHECK(transaction.GetSize() == 5);
        ITEM_CHECK(transaction.StatementAt(0).GetIndex() == CHAR_REP_INVENTORY_ITEM);
        ITEM_CHECK(transaction.StatementAt(1).GetIndex() == CHAR_REP_ITEM_INSTANCE);
        ITEM_CHECK(transaction.StatementAt(2).GetIndex() == CHAR_REP_INVENTORY_ITEM);
        ITEM_CHECK(transaction.StatementAt(3).GetIndex() == CHAR_UPD_ITEM_INSTANCE);
        ITEM_CHECK(transaction.StatementAt(4).GetIndex() == CHAR_UPD_GIFT_OWNER);
        ITEM_CHECK(writes.items.size() == 2 && writes.items[0].itemGuid == fixture.base.guid.value &&
            writes.items[1].itemGuid == view.item.guid.value);
        ITEM_CHECK(MatchesStatement(writes.items[0].link, transaction.StatementAt(0)));
        ITEM_CHECK(MatchesStatement(writes.items[0].instance, transaction.StatementAt(1)) &&
            !writes.items[0].giftOwner);
        ITEM_CHECK(MatchesStatement(writes.items[1].link, transaction.StatementAt(2)));
        ITEM_CHECK(MatchesStatement(writes.items[1].instance, transaction.StatementAt(3)));
        ITEM_CHECK(writes.items[1].giftOwner &&
            MatchesStatement(*writes.items[1].giftOwner, transaction.StatementAt(4)));
        ITEM_CHECK(!view.player.AppendPB59InventorySaveBatch(fixture.stamp, transaction) && transaction.GetSize() == 5);
        ITEM_CHECK(view.player.m_itemUpdateQueue == queue && fixture.base.uQueuePos == 0 && view.item.uQueuePos == 2);
        ITEM_CHECK(!fixture.base.stateChanges && !view.item.stateChanges && !CharacterDatabase.committed);
    }
    for (unsigned fault = 0; fault < 17; ++fault)
    {
        InventoryBatchFixture fixture;
        auto& view = fixture.inventory;
        auto& player = view.player;
        Item detached;
        unsigned orphanReads = 0;
        detached.guidReads = &orphanReads;
        switch (fault)
        {
            case 0: view.bag.links[view.item.slot] = {}; break;
            case 1:
                player.m_itemUpdateQueue[2] = &detached;
                view.item.uState = ITEM_UNCHANGED;
                view.item.uQueuePos = -1;
                break;
            case 2: player.m_itemUpdateQueue.push_back(&view.item); break;
            case 3:
                view.item.guid = {0x4001000000000032}; // different native GUID, same database counter
                view.bag.links[view.item.slot] = view.item.guid;
                break;
            case 4: player.m_items[fixture.base.slot + 1] = &fixture.base; break;
            case 5: view.item.uQueuePos = 1; break;
            case 6: player.m_itemUpdateQueue[2] = nullptr; view.item.uQueuePos = -1; break;
            case 7: player.m_refundableItems.insert(detached.guid); break;
            case 8: player.m_enchantDuration.push_back({&detached, SlotZero, 77}); break;
            case 9: player.m_items[BUYBACK_SLOT_START] = &detached; break;
            case 10: player.m_itemUpdateQueueBlocked = true; break;
            case 11: view.bag.uState = ITEM_CHANGED; break;
            case 12: player.m_itemUpdateQueue.clear(); break;
            case 13: player.m_itemUpdateQueue.assign(PB59::Recovery::MaximumQueueObservations + 1, nullptr); break;
            case 14: ++fixture.stamp.revision; break;
            case 15:
                player.m_itemUpdateQueue.assign(3, nullptr);
                fixture.base.uState = view.item.uState = ITEM_UNCHANGED;
                fixture.base.uQueuePos = view.item.uQueuePos = -1;
                break;
            case 16: view.item.refundable = true; break;
        }
        auto const queue = player.m_itemUpdateQueue;
        auto const prepares = CharacterDatabase.preparedCalls;
        InspectTransaction transaction;
        ITEM_CHECK(!player.AppendPB59InventorySaveBatch(fixture.stamp, transaction));
        ITEM_CHECK(transaction.GetSize() == 0 && CharacterDatabase.preparedCalls == prepares && orphanReads == 0);
        ITEM_CHECK(player.m_itemUpdateQueue == queue && !fixture.base.stateChanges && !view.item.stateChanges);
    }
    for (bool driftStamp : {false, true})
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        bool drifted = false;
        CharacterDatabase.beforePrepare = [&]
        {
            if (drifted)
                return;
            drifted = true;
            if (driftStamp)
            {
                PB59::EquipmentCaptureState::Mutation mutate(player._pb59Equipment);
            }
            else
                player.m_itemUpdateQueue.push_back(nullptr);
        };
        {
            InspectTransaction transaction;
            bool const accepted = player.AppendPB59InventorySaveBatch(fixture.stamp, transaction);
            CharacterDatabase.beforePrepare = {};
            ITEM_CHECK(drifted && !accepted && transaction.GetSize() != 0 && !CharacterDatabase.committed);
        }
        ITEM_CHECK(TrackedStatement::Live == 0 && !fixture.base.stateChanges && !fixture.inventory.item.stateChanges);
    }
    std::cout << Checks - before << " PB59 complete inventory queue checks PASS\n";
    return 0;
}

int Player::CheckRecoveryPayload()
{
    using Ledger = PB59::TransactionAdmission;
    using Settlement = PB59RecoveryWriteFence::RecoverySettlement;
    PB59RecoveryWriteFence fence;
    unsigned const before = Checks;
    auto operation = [](Player const& owner, Ledger::MutationScope const& scope)
    {
        return PB59::Recovery::Operation{
            owner.owner.value, owner.GetPB59OwnerIncarnation(), owner.session.incarnation, scope.GetTicket()};
    };
    auto& observer = PB59SaveObserver();
    {
        InventoryBatchFixture fixture;
        auto& view = fixture.inventory;
        auto& player = view.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        auto const queue = player.m_itemUpdateQueue;
        auto payload = Player::PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
        ITEM_CHECK(payload && payload->operation == expected && payload->stamp == fixture.stamp);
        ITEM_CHECK(!fence.TryTrackWrite(expected.owner) && !fence.TryReserveCapture(expected.owner));
        ITEM_CHECK(payload->task->GetTransaction()->GetSize() == 4 && payload->receipt);
        ITEM_CHECK(payload->membership.itemCount == 2 && !payload->membership.incomplete);
        ITEM_CHECK(payload->membership.items[0] == fixture.base.guid.value);
        ITEM_CHECK(payload->membership.items[1] == view.item.guid.value);
        ITEM_CHECK(payload->expectedWrites && payload->expectedWrites->items.size() == 2);
        auto stagedValues = std::move(payload->expectedWrites);
        ITEM_CHECK(!payload->BindCompletion(&player, scope));
        payload->expectedWrites = std::move(stagedValues);
        ITEM_CHECK(player.m_itemUpdateQueue == queue && !CharacterDatabase.committed);
        SaveObserver other;
        ITEM_CHECK(!other.AbandonProtected(*payload->receipt) && !observer.ConsumeProtected(*payload->receipt));
        bool reported = false;
        observer.Drain([&](auto const&) { reported = true; }, true);
        ITEM_CHECK(!reported && observer.AbandonProtected(*payload->receipt));
        auto const record = observer.ConsumeProtected(*payload->receipt);
        ITEM_CHECK(record && record->ticket.identity.guid == expected.owner &&
            record->ticket.identity.player == expected.ownerIncarnation &&
            record->ticket.identity.session == expected.sessionIncarnation);
        ITEM_CHECK(!observer.ConsumeProtected(*payload->receipt));
    }
    {
        InventoryBatchFixture fixture;
        auto& view = fixture.inventory;
        auto& player = view.player;
        view.item.m_text.assign(PB59::Recovery::MaximumTextBytes + 1, 'x');
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        ITEM_CHECK(!PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp));
        ITEM_CHECK(fence.TryTrackWrite(expected.owner) && !TrackedStatement::Live && RecoveryQueue->Empty());
        InspectTransaction ordinary;
        ITEM_CHECK(view.item.AppendItemInstanceSave(ordinary) && ordinary.GetSize() == 1);
    }
    {
        std::unique_ptr<PB59PreparedRecoverySave> pending;
        std::optional<PB59::Recovery::RestartCustodyMarker> marker;
        PB59::Recovery::RestartStoreScope const storeScope{490, 1};
        PB59::Recovery::RestartAttempt const attempt{11, 1};
        PB59::Recovery::Operation expected;
        {
            InventoryBatchFixture fixture;
            auto& player = fixture.inventory.player;
            Ledger::MutationScope scope(player._pb59Transaction);
            ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
            expected = operation(player, scope);
            auto writer = fence.TryTrackWrite(expected.owner);
            ITEM_CHECK(writer && !PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp));
            writer.reset();
            pending = PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
            ITEM_CHECK(pending && !pending->MarkPossiblySubmitted(&player, scope));
            ITEM_CHECK(!pending->DescribePrewriteHold(&player, scope, storeScope, attempt));
            ITEM_CHECK(pending->BindCompletion(&player, scope) && !pending->BindCompletion(&player, scope));
            SaveObserver other;
            ITEM_CHECK(!other.InspectBoundProtected(*pending->receipt));
            marker = pending->DescribePrewriteHold(&player, scope, storeScope, attempt);
            ITEM_CHECK(marker && marker->operation == expected && marker->stamp == fixture.stamp &&
                marker->itemCount == 2 && marker->items == pending->membership.items);
            ++player.session.incarnation;
            ITEM_CHECK(!pending->DescribePrewriteHold(&player, scope, storeScope, attempt) &&
                !pending->MarkPossiblySubmitted(&player, scope));
            --player.session.incarnation;
            ITEM_CHECK(pending->MarkPossiblySubmitted(&player, scope) &&
                !pending->MarkPossiblySubmitted(&player, scope));
            ITEM_CHECK(!pending->DescribePrewriteHold(&player, scope, storeScope, attempt));
            ITEM_CHECK(!pending->PollCompletion() && !fence.TryTrackWrite(expected.owner));
        }
        ITEM_CHECK(!pending->PollCompletion() && !fence.TryTrackWrite(expected.owner));
        pending->task.reset();
        auto const result = pending->PollCompletion();
        ITEM_CHECK(result && result->record.result.status == DatabaseTransactionStatus::CancelledBeforeExecution);
        ITEM_CHECK(marker->receipt == result->record.ticket && marker->stamp == result->stamp);
        ITEM_CHECK(result->record.ticket.identity.session == expected.sessionIncarnation);
        ITEM_CHECK(result->record.evidence.itemCount == 2 && result->settlement == Settlement::NoWrite);
        ITEM_CHECK(!pending->PollCompletion() && !CharacterDatabase.committed && fence.TryTrackWrite(expected.owner));
    }
    for (bool startPrewrite : {false, true})
    {
        PB59RecoveryWriteFence prewriteFence;
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        PB59::Recovery::RestartStoreScope const storeScope{490, 1};
        PB59::Recovery::RestartAttempt const attempt{11, 1};
        auto pending = PreparePB59RecoverySavePayload(prewriteFence, &player, expected, scope, fixture.stamp);
        ITEM_CHECK(pending && !pending->BeginPrewriteHold(&player, scope, storeScope, attempt));
        ITEM_CHECK(pending->BindCompletion(&player, scope));
        ITEM_CHECK(!pending->BeginPrewriteHold(&player, scope, {}, attempt));
        ITEM_CHECK(!pending->BeginPrewriteHold(&player, scope, storeScope, {}));
        ++player.session.incarnation;
        ITEM_CHECK(!pending->BeginPrewriteHold(&player, scope, storeScope, attempt));
        --player.session.incarnation;
        if (startPrewrite)
        {
            auto const description = pending->DescribePrewriteHold(&player, scope, storeScope, attempt);
            auto const marker = pending->BeginPrewriteHold(&player, scope, storeScope, attempt);
            ITEM_CHECK(description && marker && *marker == *description);
            ITEM_CHECK(!pending->BeginPrewriteHold(&player, scope, storeScope, attempt));
            ITEM_CHECK(!pending->DescribePrewriteHold(&player, scope, storeScope, attempt));
            unsigned reads = 0;
            player.ownerReads = &reads;
            ITEM_CHECK(!pending->MarkPossiblySubmitted(&player, scope) && !pending->PollCompletion());
            player.ownerReads = nullptr;
            ITEM_CHECK(!reads);
            ITEM_CHECK(!prewriteFence.TryTrackWrite(expected.owner) && prewriteFence.TryTrackWrite(expected.owner + 1));
        }
        pending.reset();
        auto const next = observer.ReserveProtected(expected.owner, expected.ownerIncarnation, expected.sessionIncarnation);
        ITEM_CHECK(next.receipt && observer.AbandonProtected(*next.receipt) && observer.ConsumeProtected(*next.receipt));
        ITEM_CHECK(!CharacterDatabase.committed && RecoveryQueue->Empty());
        ITEM_CHECK(bool(prewriteFence.TryTrackWrite(expected.owner)) == !startPrewrite);
        ITEM_CHECK(bool(prewriteFence.TryReserveCapture(expected.owner)) == !startPrewrite);
        ITEM_CHECK(prewriteFence.HasUnresolvedCustody() == startPrewrite);
    }
    {
        using namespace PB59::Custody;
        StoreScope const storeScope{490, 1, {12}};
        std::array<uint32, 2> const counters{50, 41};
        for (unsigned fault = 0; fault < 12; ++fault)
        {
            PB59RecoveryWriteFence storeFence;
            FixtureStoreSession session;
            Writer writer(session, storeScope);
            ITEM_CHECK(writer.AllocateGeneration() == 1);
            std::optional<PB59PreparedRecoverySave::StoreRequest> request;
            std::optional<RecoveryEvidence> expectedRecovery;
            uint64 ownerGuid = 83;
            bool const prepared = fault == 0 || fault >= 5;
            {
                if (fault == 3)
                    ownerGuid |= uint64(1) << 32;
                InventoryBatchFixture fixture(ownerGuid);
                auto& player = fixture.inventory.player;
                if (fault == 2)
                {
                    auto& item = fixture.inventory.item;
                    item.guid.value |= uint64(1) << 32;
                    fixture.inventory.bag.links[item.slot] = item.guid;
                }
                Ledger::MutationScope scope(player._pb59Transaction);
                ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
                auto const expected = operation(player, scope);
                ItemWriteEvidence const forward{83, expected.ownerIncarnation, expected.sessionIncarnation,
                    expected.ticket, fixture.stamp.session, fixture.stamp.revision, counters};
                auto forwardReservation = writer.ReserveForwardAttempt();
                ITEM_CHECK(forwardReservation);
                auto root = writer.InsertForward(std::move(*forwardReservation), forward);
                auto reservation = writer.ReserveRecoveryAttempt(root.attempt);
                ITEM_CHECK(root.status == WriteStatus::InsertedDurably && reservation);
                auto const oldExecutions = session.executions;
                auto pending = PreparePB59RecoverySavePayload(storeFence, &player, expected, scope, fixture.stamp);
                ITEM_CHECK(pending && pending->BindCompletion(&player, scope));
                auto const marker = pending->DescribePrewriteHold(&player, scope, {490, 1}, {1, 2});
                ITEM_CHECK(marker);
                expectedRecovery.emplace(RecoveryEvidence{root.attempt, forward, uint16(marker->receipt.slot),
                    marker->receipt.serial, marker->receipt.identity.sequence});
                if (fault == 1)
                    ++player.session.incarnation;
                std::optional<RecoveryReservation> moved;
                if (fault == 4)
                    moved.emplace(std::move(*reservation));
                auto staged = pending->BeginStorePrewriteHold(&player, scope, std::move(*reservation));
                ITEM_CHECK(bool(staged) == prepared && session.executions == oldExecutions);
                if (staged)
                {
                    ITEM_CHECK(!reservation->ReservedAttempt() && !pending->MarkPossiblySubmitted(&player, scope));
                    if (fault < 6)
                        request.emplace(std::move(*staged));
                    else if (fault < 9)
                    {
                        auto result = std::move(*staged).Write(writer);
                        ITEM_CHECK(root.admission && result.admission);
                        if (fault == 7)
                            ++player.session.incarnation;
                        auto& admission = fault == 8 ? *root.admission : *result.admission;
                        ITEM_CHECK(pending->ConfirmStorePrewrite(&player, scope, std::move(admission)) == (fault == 6));
                        ITEM_CHECK(!pending->ConfirmStorePrewrite(&player, scope, std::move(*result.admission)));
                        ITEM_CHECK(!pending->MarkPossiblySubmitted(&player, scope));
                    }
                    else
                    {
                        auto result = std::move(*staged).Write(writer);
                        ITEM_CHECK(root.admission && result.admission);
                        PB59PendingRecoverySaves pendingSaves(storeFence);
                        if (fault == 9)
                            pendingSaves.CloseAdmission();
                        if (fault == 10)
                            ++player.session.incarnation;
                        unsigned submissions = 0;
                        auto& admission = fault == 11 ? *root.admission : *result.admission;
                        auto const status = pendingSaves.TrySubmitStoreRecovery(std::move(pending), &player, scope,
                            std::move(admission), [&](auto&&) { ++submissions; });
                        auto const refusal = fault == 9
                            ? PB59::InventoryWriteAdmission::Closed : PB59::InventoryWriteAdmission::Declined;
                        ITEM_CHECK(status == refusal && !submissions);
                        ITEM_CHECK(pendingSaves.Idle() && !pendingSaves.PollOne());
                        ITEM_CHECK(!std::move(admission).ConsumeRecovery(
                            storeScope, result.attempt, *expectedRecovery));
                    }
                }
                ITEM_CHECK((!pending || !pending->PollCompletion()) && RecoveryQueue->Empty());
            }
            ITEM_CHECK(storeFence.HasUnresolvedCustody() == prepared);
            ITEM_CHECK(bool(storeFence.TryTrackWrite(ownerGuid)) == !prepared);
            if (request)
            {
                session.durable = fault != 5;
                auto result = std::move(*request).Write(writer);
                ITEM_CHECK((result.attempt == Attempt{1, 2}));
                auto const status = session.durable ? WriteStatus::InsertedDurably : WriteStatus::Unconfirmed;
                ITEM_CHECK(result.status == status);
                ITEM_CHECK(bool(result.admission) == session.durable && session.abandoned == !session.durable);
                if (result.admission)
                    ITEM_CHECK(std::move(*result.admission).ConsumeRecovery(
                        storeScope, result.attempt, *expectedRecovery));
                ITEM_CHECK(std::move(*request).Write(writer).status == WriteStatus::Refused);
                ITEM_CHECK(!storeFence.TryTrackWrite(ownerGuid) && RecoveryQueue->Empty());
            }
        }
    }
    for (bool bindBeforeReplacement : {false, true})
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        auto prepared = PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
        ITEM_CHECK(prepared && (!bindBeforeReplacement || prepared->BindCompletion(&player, scope)));
        ++player.session.incarnation;
        ITEM_CHECK(!prepared->BindCompletion(&player, scope) && !prepared->MarkPossiblySubmitted(&player, scope));
        ITEM_CHECK(!fence.TryTrackWrite(expected.owner));
        prepared.reset();
        ITEM_CHECK(fence.TryTrackWrite(expected.owner));
    }
    for (unsigned fault = 0; fault < 12; ++fault)
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(fault == 0 || player.ArmRecovery(scope.GetTicket()));
        auto expected = operation(player, scope);
        auto* owner = &player;
        unsigned reads = 0;
        player.ownerReads = &reads;
        switch (fault)
        {
            case 1: ++expected.ticket; break;
            case 2: ++expected.owner; break;
            case 3: ++expected.ownerIncarnation; break;
            case 4: ++expected.sessionIncarnation; break;
            case 5: ++fixture.stamp.revision; break;
            case 6: player.session.player = nullptr; break;
            case 7: player.session.loading = true; break;
            case 8: player.session.logout = true; break;
            case 9: (void)player._pb59Transaction.Request(Ledger::Work::Logout); break;
            case 10: owner = nullptr; break;
            case 11: fixture.inventory.bag.links[fixture.inventory.item.slot] = {}; break;
        }
        auto const prepares = CharacterDatabase.preparedCalls;
        ITEM_CHECK(!Player::PreparePB59RecoverySavePayload(fence, owner, expected, scope, fixture.stamp));
        ITEM_CHECK(CharacterDatabase.preparedCalls == prepares && !CharacterDatabase.committed);
        if (fault == 0 || fault == 1 || fault == 3 || fault == 10)
            ITEM_CHECK(reads == 0);
    }
    for (bool failAllocation : {false, true})
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto expected = operation(player, scope);
        bool replaced = false;
        if (failAllocation)
            CharacterDatabase.failOn = CHAR_UPD_ITEM_INSTANCE;
        else
            CharacterDatabase.beforePrepare = [&]
            {
                if (!replaced)
                {
                    ++player.session.incarnation;
                    ++expected.sessionIncarnation;
                    replaced = true;
                }
            };
        auto payload = Player::PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
        CharacterDatabase.beforePrepare = {};
        CharacterDatabase.failOn = -1;
        ITEM_CHECK(!payload && (failAllocation || replaced));
        ITEM_CHECK(TrackedStatement::Live == 0 && !CharacterDatabase.committed && fence.TryTrackWrite(expected.owner));
    }
    {
        Player player;
        std::array<Bag, 2> bags;
        std::array<Item, PB59::SaveEvidence::Limit + 1> items;
        for (std::size_t number = 0; number < bags.size(); ++number)
        {
            auto& bag = bags[number];
            bag.guid = {0x4000000000000100 + number};
            bag.uState = ITEM_UNCHANGED;
            bag.size = MAX_BAG_SIZE;
            bag.slot = INVENTORY_SLOT_BAG_START + number;
            player.m_items[bag.slot] = &bag;
            player.fields[bag.slot] = bag.guid;
        }
        for (std::size_t index = 0; index < items.size(); ++index)
        {
            auto& item = items[index];
            auto& bag = bags[index / MAX_BAG_SIZE];
            item.guid = {0x4000000000000200 + index};
            item.m_container = &bag;
            item.contained = bag.guid;
            item.slot = index % MAX_BAG_SIZE;
            item.uQueuePos = index;
            bag.m_bagslot[item.slot] = &item;
            bag.links[item.slot] = item.guid;
            player.m_itemUpdateQueue.push_back(&item);
        }
        player._pb59Equipment.Bind();
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const stamp = *player._pb59Equipment.Capture();
        auto const expected = operation(player, scope);
        auto const prepares = CharacterDatabase.preparedCalls;
        ITEM_CHECK(!Player::PreparePB59RecoverySavePayload(fence, &player, expected, scope, stamp));
        ITEM_CHECK(CharacterDatabase.preparedCalls == prepares && !CharacterDatabase.committed);
    }
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        {
            auto unused = Player::PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
            ITEM_CHECK(unused && unused->receipt && unused->BindCompletion(&player, scope));
            ITEM_CHECK(unused->MarkPossiblySubmitted(&player, scope));
        }
        ITEM_CHECK(fence.TryTrackWrite(expected.owner));
        std::vector<SaveObserver::ProtectedReceipt> held;
        for (unsigned slot = 0; slot < 256; ++slot)
        {
            auto reservation = observer.ReserveProtected(1000 + slot, 7, 8);
            if (!reservation.receipt)
                break;
            held.emplace_back(std::move(*reservation.receipt));
        }
        ITEM_CHECK(held.size() == 256);
        auto const prepares = CharacterDatabase.preparedCalls;
        ITEM_CHECK(!Player::PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp));
        ITEM_CHECK(CharacterDatabase.preparedCalls == prepares && fence.TryTrackWrite(expected.owner));
        bool returned = true;
        for (auto const& receipt : held)
            returned &= observer.AbandonProtected(receipt) && observer.ConsumeProtected(receipt).has_value();
        ITEM_CHECK(returned);
    }
    {
        PB59RecoveryWriteFence isolated;
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        auto pending = PreparePB59RecoverySavePayload(isolated, &player, expected, scope, fixture.stamp);
        ITEM_CHECK(pending && pending->BindCompletion(&player, scope) &&
            pending->MarkPossiblySubmitted(&player, scope));
        auto receipt = std::move(*pending->receipt); // test-only interruption of protected delivery
        {
            auto outstanding = std::move(*pending->task);
            pending.reset();
            ITEM_CHECK(!observer.ConsumeProtected(receipt) && !isolated.TryTrackWrite(expected.owner));
        }
        auto const cancelled = observer.ConsumeProtected(receipt);
        ITEM_CHECK(cancelled && cancelled->result.status == DatabaseTransactionStatus::CancelledBeforeExecution);
        ITEM_CHECK(!isolated.TryTrackWrite(expected.owner) && !isolated.TryReserveCapture(expected.owner));
    }
    std::cout << Checks - before << " PB59 protected recovery payload checks PASS\n";
    return 0;
}

int Player::CheckContinuousRecoveryCustody()
{
    using namespace PB59::Custody;
    using Ledger = PB59::TransactionAdmission;
    using Admission = PB59::InventoryWriteAdmission;
    using Settlement = PB59RecoveryWriteFence::RecoverySettlement;
    unsigned const before = Checks;
    StoreScope const storeScope{490, 1, {17}};
    enum class Finish { Commit, Cancel, MissingForwardReceipt, NewCaptureSession, Markerless,
        LostReply, WrongRecoveryReceipt, ClosedQueue, MixedDirtyQueue };
    for (auto finish : {Finish::Commit, Finish::Cancel, Finish::MissingForwardReceipt, Finish::NewCaptureSession,
        Finish::Markerless, Finish::LostReply, Finish::WrongRecoveryReceipt, Finish::ClosedQueue,
        Finish::MixedDirtyQueue})
    {
        PB59RecoveryWriteFence fence, otherFence;
        PB59PendingRecoverySaves pending(fence);
        FixtureStoreSession session;
        Writer writer(session, storeScope);
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        InventoryBatchFixture fixture(83);
        auto& actor = fixture.inventory.player;
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        auto forward = PB59PreparedForwardCustody::Prepare(fence, actor, actor, {}, std::move(*reservation));
        ITEM_CHECK(forward);
        auto forwardRequest = forward->BeginMarker(actor, actor);
        ITEM_CHECK(forwardRequest);
        auto root = std::move(*forwardRequest).Write(writer);
        ITEM_CHECK(root.admission);
        Item grant;
        if (finish != Finish::MissingForwardReceipt)
            ITEM_CHECK(RunForwardFixture(*forward, actor, std::move(*root.admission), [&](Player& live)
            {
                if (finish == Finish::MixedDirtyQueue)
                {
                    grant.guid = ObjectGuid::Create<HighGuid::Item>(51);
                    grant.owner = grant.contained = live.owner;
                    grant.slot = INVENTORY_SLOT_ITEM_START + 1;
                    grant.uState = ITEM_NEW;
                    grant.uQueuePos = static_cast<int32>(live.m_itemUpdateQueue.size());
                    live.m_items[grant.slot] = &grant;
                    live.fields[grant.slot] = grant.guid;
                    live.m_itemUpdateQueue.push_back(&grant);
                }
                live._pb59Equipment.Invalidate();
            }));
        if (finish == Finish::NewCaptureSession)
            actor._pb59Equipment.Bind();

        Ledger::MutationScope scope(actor._pb59Transaction);
        ITEM_CHECK(actor.ArmRecovery(scope.GetTicket()));
        auto const stamp = *actor._pb59Equipment.Capture();
        PB59::Recovery::Operation const operation{83, actor.GetPB59OwnerIncarnation(), actor.session.incarnation,
            scope.GetTicket()};
        if (finish == Finish::MixedDirtyQueue)
        {
            auto const prepares = CharacterDatabase.preparedCalls;
            auto const queue = actor.m_itemUpdateQueue;
            ITEM_CHECK(queue.size() == 4 && queue.back() == &grant);
            ITEM_CHECK(!forward->PrepareRecovery(fence, &actor, operation, scope, stamp));
            ITEM_CHECK(CharacterDatabase.preparedCalls == prepares && session.executions == 7 && !session.abandoned);
            ITEM_CHECK(actor.m_itemUpdateQueue == queue && !grant.stateChanges && grant.GetState() == ITEM_NEW);
            ITEM_CHECK(actor._pb59Equipment.InventoryQuarantined() && !fence.TryTrackWrite(83) && pending.Idle());
            forward.reset();
            ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83) && RecoveryQueue->Empty());
            continue;
        }
        if (finish == Finish::MissingForwardReceipt || finish == Finish::NewCaptureSession)
        {
            ITEM_CHECK(!forward->PrepareRecovery(fence, &actor, operation, scope, stamp));
            forward.reset();
            ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83) && RecoveryQueue->Empty());
            continue;
        }
        ITEM_CHECK(stamp.session == fixture.stamp.session && stamp.revision != fixture.stamp.revision);
        ITEM_CHECK(!PreparePB59RecoverySavePayload(fence, &actor, operation, scope, stamp));
        ITEM_CHECK(!forward->PrepareRecovery(otherFence, &actor, operation, scope, stamp));
        ITEM_CHECK(otherFence.TryTrackWrite(83) && !fence.TryTrackWrite(83));
        ITEM_CHECK(!forward->PrepareRecovery(fence, &actor, operation, scope, fixture.stamp));

        ++actor.session.incarnation;
        auto replacementSession = operation;
        replacementSession.sessionIncarnation = actor.session.incarnation;
        ITEM_CHECK(!forward->PrepareRecovery(fence, &actor, replacementSession, scope, stamp));
        --actor.session.incarnation;
        auto wrongOwner = operation;
        wrongOwner.owner = 84;
        ITEM_CHECK(!forward->PrepareRecovery(fence, &actor, wrongOwner, scope, stamp));

        bool attemptedReentry = false;
        bool stagingHeldFence = false;
        bool reentryRefused = false;
        CharacterDatabase.beforePrepare = [&]
        {
            if (std::exchange(attemptedReentry, true))
                return;
            stagingHeldFence = !fence.TryTrackWrite(83);
            auto const prepares = CharacterDatabase.preparedCalls;
            reentryRefused = !forward->PrepareRecovery(fence, &actor, operation, scope, stamp) &&
                CharacterDatabase.preparedCalls == prepares;
        };
        CharacterDatabase.failOn = CHAR_UPD_ITEM_INSTANCE;
        auto failed = forward->PrepareRecovery(fence, &actor, operation, scope, stamp);
        CharacterDatabase.beforePrepare = {};
        CharacterDatabase.failOn = -1;
        ITEM_CHECK(!failed && stagingHeldFence && reentryRefused && !fence.TryTrackWrite(83));
        ITEM_CHECK(TrackedStatement::Live == 0 && RecoveryQueue->Empty());

        auto prepared = forward->PrepareRecovery(fence, &actor, operation, scope, stamp);
        ITEM_CHECK(prepared && !forward->PrepareRecovery(fence, &actor, operation, scope, stamp));
        forward.reset();
        ITEM_CHECK(!fence.TryTrackWrite(83) && fence.TryTrackWrite(84));
        if (finish == Finish::Markerless)
        {
            ITEM_CHECK(pending.TrySubmit(std::move(prepared), &actor, scope) == Admission::Declined);
            ITEM_CHECK(pending.Idle() && fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83));
            ITEM_CHECK(RecoveryQueue->Empty() && TrackedStatement::Live == 0);
            continue;
        }

        ITEM_CHECK(prepared->BindCompletion(&actor, scope));
        ITEM_CHECK(!prepared->BeginPrewriteHold(&actor, scope, {storeScope.installation, storeScope.realm}, {1, 2}));
        auto anotherForward = writer.ReserveForwardAttempt();
        ITEM_CHECK(anotherForward);
        auto wrongRoot = writer.ReserveRecoveryAttempt(*anotherForward->ReservedAttempt());
        ITEM_CHECK(wrongRoot && !prepared->BeginStorePrewriteHold(&actor, scope, std::move(*wrongRoot)));
        StoreScope otherScope = storeScope;
        ++otherScope.epoch.front();
        FixtureStoreSession otherSession;
        Writer otherWriter(otherSession, otherScope);
        ITEM_CHECK(otherWriter.AllocateGeneration() == 1 && otherWriter.ReserveForwardAttempt());
        auto wrongEpoch = otherWriter.ReserveRecoveryAttempt(root.attempt);
        ITEM_CHECK(wrongEpoch && !prepared->BeginStorePrewriteHold(&actor, scope, std::move(*wrongEpoch)));
        ITEM_CHECK(session.executions == 7 && otherSession.executions == 1 && RecoveryQueue->Empty());

        auto recovery = writer.ReserveRecoveryAttempt(root.attempt);
        ITEM_CHECK(recovery);
        auto const attempt = *recovery->ReservedAttempt();
        auto request = prepared->BeginStorePrewriteHold(&actor, scope, std::move(*recovery));
        ITEM_CHECK(request && RecoveryQueue->Empty() && !fence.TryTrackWrite(83));
        session.durable = finish != Finish::LostReply;
        auto reply = std::move(*request).Write(writer);
        if (finish == Finish::LostReply)
        {
            ITEM_CHECK(reply.status == WriteStatus::Unconfirmed && !reply.admission);
            prepared.reset();
            ITEM_CHECK(!fence.TryTrackWrite(83) && fence.HasUnresolvedCustody() && RecoveryQueue->Empty());
            ITEM_CHECK(TrackedStatement::Live == 0 && pending.Idle());
            continue;
        }
        ITEM_CHECK(reply.admission);
        if (finish == Finish::ClosedQueue)
            pending.CloseAdmission();
        auto offered = finish == Finish::WrongRecoveryReceipt
            ? otherWriter.InsertRecovery(std::move(*wrongEpoch), prepared->storeBinding->View()).admission
            : std::move(reply.admission);
        ITEM_CHECK(offered);
        bool handedOff = false;
        auto const submitted = pending.TrySubmitStoreRecovery(std::move(prepared), &actor, scope,
            std::move(*offered), [&](auto&& task)
            {
                handedOff = true;
                CharacterDatabase.AsyncCommitPreparedTransactionWithTransferredOutcome(std::move(task));
            });
        if (finish == Finish::ClosedQueue || finish == Finish::WrongRecoveryReceipt)
        {
            auto const refused = finish == Finish::ClosedQueue ? Admission::Closed : Admission::Declined;
            ITEM_CHECK(submitted == refused && !handedOff && pending.Idle() && RecoveryQueue->Empty());
            ITEM_CHECK(!fence.TryTrackWrite(83) && fence.HasUnresolvedCustody() && TrackedStatement::Live == 0);
            continue;
        }

        ITEM_CHECK(submitted == Admission::Tracking && handedOff && RecoveryQueue->Size() == 1 && !pending.PollOne());
        ITEM_CHECK(!fence.TryTrackWrite(83));
        pending.CloseAdmission();
        if (finish == Finish::Cancel)
            RecoveryQueue->Cancel();
        else
        {
            MySQLConnection executor;
            SQLOperation* task = nullptr;
            ITEM_CHECK(RecoveryQueue->Pop(task) && task);
            std::unique_ptr<SQLOperation> owned(task);
            owned->SetConnection(&executor);
            owned->call();
            ITEM_CHECK(executor.statements == 4);
        }
        RecoveryQueue->Reset();
        auto const completed = pending.PollOne();
        ITEM_CHECK(completed && completed->operation == operation && completed->stamp == stamp &&
            completed->storeMarker);
        ITEM_CHECK(completed->storeMarker->scope == storeScope && completed->storeMarker->root == root.attempt &&
            completed->storeMarker->attempt == attempt);
        auto const settled = finish == Finish::Cancel ? Settlement::Uncertain : Settlement::NeedsVerification;
        ITEM_CHECK(completed->settlement == settled && pending.Idle() && !fence.TryTrackWrite(83));
        ITEM_CHECK(pending.CopyRetainedCompletion(operation, stamp, completed->record.ticket));
    }
    std::cout << Checks - before << " PB59 continuous recovery custody checks PASS\n";
    return 0;
}

int Player::CheckExactRecoveryMembership()
{
    using namespace PB59::Custody;
    using Ledger = PB59::TransactionAdmission;
    unsigned const before = Checks;
    StoreScope const storeScope{490, 1, {26}};
    enum class Mutation { MoveOriginal, DeleteOriginal, UnrelatedDirty, OnlyGrant };
    for (auto change : {Mutation::MoveOriginal, Mutation::DeleteOriginal, Mutation::UnrelatedDirty,
        Mutation::OnlyGrant})
    {
        PB59RecoveryWriteFence fence;
        FixtureStoreSession session;
        Writer writer(session, storeScope);
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        InventoryBatchFixture fixture(83);
        auto& actor = fixture.inventory.player;
        if (change == Mutation::OnlyGrant)
        {
            actor.fields.fill({});
            actor.m_items.fill(nullptr);
            actor.m_itemUpdateQueue.clear();
        }
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        auto forward = PB59PreparedForwardCustody::Prepare(fence, actor, actor, {}, std::move(*reservation));
        ITEM_CHECK(forward);
        auto request = forward->BeginMarker(actor, actor);
        ITEM_CHECK(request);
        auto root = std::move(*request).Write(writer);
        ITEM_CHECK(root.admission);
        Item additional;
        ITEM_CHECK(RunForwardFixture(*forward, actor, std::move(*root.admission), [&](Player& live)
        {
            if (change == Mutation::MoveOriginal || change == Mutation::DeleteOriginal)
            {
                live.m_items[fixture.base.slot] = nullptr;
                live.fields[fixture.base.slot] = {};
                if (change == Mutation::MoveOriginal)
                {
                    ++fixture.base.slot;
                    live.m_items[fixture.base.slot] = &fixture.base;
                    live.fields[fixture.base.slot] = fixture.base.guid;
                }
                else
                    fixture.base.uState = ITEM_REMOVED;
            }
            else
            {
                additional.guid = ObjectGuid::Create<HighGuid::Item>(53);
                additional.slot = INVENTORY_SLOT_ITEM_START + 1;
                additional.owner = additional.contained = live.owner;
                additional.uState = change == Mutation::OnlyGrant ? ITEM_NEW : ITEM_CHANGED;
                additional.uQueuePos = static_cast<int32>(live.m_itemUpdateQueue.size());
                live.m_items[additional.slot] = &additional;
                live.fields[additional.slot] = additional.guid;
                live.m_itemUpdateQueue.push_back(&additional);
            }
            live._pb59Equipment.Invalidate();
        }));
        Ledger::MutationScope scope(actor._pb59Transaction);
        ITEM_CHECK(actor.ArmRecovery(scope.GetTicket()));
        PB59::Recovery::Operation const operation{83, actor.GetPB59OwnerIncarnation(), actor.session.incarnation,
            scope.GetTicket()};
        auto const stamp = *actor._pb59Equipment.Capture();
        auto const queue = actor.m_itemUpdateQueue;
        auto const prepares = CharacterDatabase.preparedCalls;
        auto payload = forward->PrepareRecovery(fence, &actor, operation, scope, stamp);
        if (change == Mutation::MoveOriginal)
        {
            ITEM_CHECK(payload && payload->membership.itemCount == 2 && payload->expectedWrites->items.size() == 2);
            auto const& values = payload->expectedWrites->items.front();
            ITEM_CHECK(values.itemGuid == fixture.base.guid.value && payload->membership.items[0] == values.itemGuid);
            ITEM_CHECK(std::get<uint8>(values.link.parameters.at(2).data) == fixture.base.slot);
            auto const transaction = std::static_pointer_cast<InspectTransaction>(payload->task->GetTransaction());
            ITEM_CHECK(MatchesStatement(values.link, transaction->StatementAt(0)));
            ITEM_CHECK(MatchesStatement(values.instance, transaction->StatementAt(1)));
        }
        else
            ITEM_CHECK(!payload && CharacterDatabase.preparedCalls == prepares);
        ITEM_CHECK(actor.m_itemUpdateQueue == queue && session.executions == (change == Mutation::OnlyGrant ? 3u : 7u));
        ITEM_CHECK(!additional.stateChanges && !fixture.base.stateChanges && !fence.TryTrackWrite(83));
        payload.reset();
        forward.reset();
        ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(83) && RecoveryQueue->Empty());
    }
    std::cout << Checks - before << " PB59 exact recovery membership checks PASS\n";
    return 0;
}

int Player::CheckPendingRecoverySaves()
{
    using Ledger = PB59::TransactionAdmission;
    using Result = DatabaseTransactionResult;
    using Settlement = PB59RecoveryWriteFence::RecoverySettlement;
    using Fault = FixtureDatabase::DispatchFault;
    unsigned const before = Checks;
    {
        PreparedTransactionWithOutcome<CharacterDatabaseConnection> unbound(CharacterDatabase.BeginTransaction());
        CharacterDatabase.AsyncCommitPreparedTransactionWithTransferredOutcome(std::move(unbound));
        ITEM_CHECK(RecoveryQueue->Empty());
    }
    auto operation = [](Player const& player, Ledger::MutationScope const& scope)
    {
        return PB59::Recovery::Operation{player.owner.value, player.GetPB59OwnerIncarnation(),
            player.session.incarnation, scope.GetTicket()};
    };
    for (unsigned fault = 0; fault < 3; ++fault)
    {
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        PB59RecoveryWriteFence fence;
        PB59RecoveryWriteFence differentFence;
        PB59PendingRecoverySaves pending(fence);
        auto& stagingFence = fault == 0 ? differentFence : fence;
        auto prepared = PreparePB59RecoverySavePayload(stagingFence, &player, expected, scope, fixture.stamp);
        ITEM_CHECK(prepared);
        if (fault == 1)
            ++player.session.incarnation;
        if (fault == 2)
            pending.CloseAdmission();
        auto const refused = fault == 2
            ? PB59::InventoryWriteAdmission::Closed : PB59::InventoryWriteAdmission::Declined;
        ITEM_CHECK(pending.TrySubmit(std::move(prepared), &player, scope) == refused);
        ITEM_CHECK(pending.Idle() && !pending.PollOne() && RecoveryQueue->Empty());
        ITEM_CHECK(stagingFence.TryTrackWrite(expected.owner) && TrackedStatement::Live == 0);
    }
    struct Scenario
    {
        int code;
        Fault fault = Fault::None;
        bool durable = false;
    };
    for (auto const scenario : {Scenario{0}, Scenario{991}, Scenario{Result::EmptyCode},
             Scenario{Result::NotEnqueuedCode}, Scenario{Result::CancelledBeforeExecutionCode},
             Scenario{Result::CancelledBeforeExecutionCode, Fault::BeforeQueue}, Scenario{0, Fault::AfterQueue},
             Scenario{0, Fault::None, true}, Scenario{991, Fault::None, true},
             Scenario{Result::AmbiguousCode, Fault::None, true}, Scenario{Result::NotStartedCode, Fault::None, true},
             Scenario{Result::EmptyCode, Fault::None, true}, Scenario{Result::NotEnqueuedCode, Fault::None, true},
             Scenario{Result::CancelledBeforeExecutionCode, Fault::None, true},
             Scenario{Result::CancelledBeforeExecutionCode, Fault::BeforeQueue, true},
             Scenario{0, Fault::AfterQueue, true}})
    {
        PB59::Custody::StoreScope const storeScope{490, 1, {12}};
        PB59RecoveryWriteFence fence;
        PB59PendingRecoverySaves pending(fence);
        PB59::Recovery::Operation expected;
        PB59::Stamp expectedStamp;
        uint64 item = 0;
        uint64 base = 0;
        bool const reject = scenario.code == Result::NotEnqueuedCode;
        bool const cancel = scenario.code == Result::CancelledBeforeExecutionCode;
        bool const queued = !reject && scenario.fault != Fault::BeforeQueue;
        {
            InventoryBatchFixture fixture(scenario.durable ? 83 : 0);
            auto& player = fixture.inventory.player;
            Ledger::MutationScope scope(player._pb59Transaction);
            ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
            expected = operation(player, scope);
            expectedStamp = fixture.stamp;
            item = fixture.inventory.item.guid.value;
            base = fixture.base.guid.value;
            auto const queue = player.m_itemUpdateQueue;
            auto prepared = PreparePB59RecoverySavePayload(fence, &player, expected, scope, fixture.stamp);
            ITEM_CHECK(prepared);
            std::optional<PB59::Custody::AdmissionReceipt> storeReceipt;
            if (scenario.durable)
            {
                using namespace PB59::Custody;
                std::array<uint32, 2> const counters{50, 41};
                FixtureStoreSession storeSession;
                Writer writer(storeSession, storeScope);
                ITEM_CHECK(writer.AllocateGeneration() == 1);
                ItemWriteEvidence const forward{83, expected.ownerIncarnation, expected.sessionIncarnation,
                    expected.ticket, expectedStamp.session, expectedStamp.revision, counters};
                auto forwardReservation = writer.ReserveForwardAttempt();
                ITEM_CHECK(forwardReservation);
                auto const root = writer.InsertForward(std::move(*forwardReservation), forward);
                ITEM_CHECK(root.status == WriteStatus::InsertedDurably);
                auto reservation = writer.ReserveRecoveryAttempt(root.attempt);
                ITEM_CHECK(reservation && prepared->BindCompletion(&player, scope));
                auto request = prepared->BeginStorePrewriteHold(&player, scope, std::move(*reservation));
                ITEM_CHECK(request && RecoveryQueue->Empty());
                auto result = std::move(*request).Write(writer);
                ITEM_CHECK(result.admission && RecoveryQueue->Empty());
                storeReceipt.emplace(std::move(*result.admission));
            }
            if (reject)
                RecoveryQueue->Shutdown();
            CharacterDatabase.dispatchFault = scenario.fault;
            auto const submitted = storeReceipt
                ? pending.TrySubmitStoreRecovery(std::move(prepared), &player, scope, std::move(*storeReceipt),
                    [](auto&& task)
                    {
                        CharacterDatabase.AsyncCommitPreparedTransactionWithTransferredOutcome(std::move(task));
                    })
                : pending.TrySubmit(std::move(prepared), &player, scope);
            CharacterDatabase.dispatchFault = Fault::None;
            ITEM_CHECK(submitted == PB59::InventoryWriteAdmission::Tracking && !prepared && !pending.Idle());
            ITEM_CHECK(RecoveryQueue->Size() == (queued ? 1u : 0u));
            ITEM_CHECK(!fence.TryTrackWrite(expected.owner) && !CharacterDatabase.committed);
            ITEM_CHECK(player.m_itemUpdateQueue == queue && !fixture.base.stateChanges &&
                !fixture.inventory.item.stateChanges);
        }
        pending.CloseAdmission();
        MySQLConnection executor;
        if (queued)
        {
            ITEM_CHECK(!pending.PollOne());
            if (cancel)
                RecoveryQueue->Cancel();
            else
            {
                executor.code = scenario.code;
                SQLOperation* task = nullptr;
                ITEM_CHECK(RecoveryQueue->Pop(task) && task);
                std::unique_ptr<SQLOperation> ownedTask(task);
                ownedTask->SetConnection(&executor);
                ownedTask->call();
                ITEM_CHECK(executor.statements == 4);
            }
        }
        RecoveryQueue->Reset();
        ITEM_CHECK(!pending.Idle() && !fence.TryTrackWrite(expected.owner));
        auto const completed = pending.PollOne();
        ITEM_CHECK(completed && completed->operation == expected && completed->stamp == expectedStamp);
        auto const result = Result::FromExecutionCode(scenario.code);
        ITEM_CHECK(completed->record.result.status == result.status &&
            completed->record.result.executionCode == scenario.code);
        ITEM_CHECK(completed->record.ticket.identity.guid == expected.owner &&
            completed->record.ticket.identity.player == expected.ownerIncarnation &&
            completed->record.ticket.identity.session == expected.sessionIncarnation);
        ITEM_CHECK(completed->record.evidence.itemCount == 2 && completed->record.evidence.items[0] == base &&
            completed->record.evidence.items[1] == item);
        auto const settlement = scenario.code == 0 ? Settlement::NeedsVerification :
            (scenario.durable || scenario.code == 991 ? Settlement::Uncertain : Settlement::NoWrite);
        ITEM_CHECK(completed->settlement == settlement && pending.Idle() && !pending.PollOne());
        ITEM_CHECK(bool(fence.TryTrackWrite(expected.owner)) == (settlement == Settlement::NoWrite));
        ITEM_CHECK(bool(completed->storeMarker) == scenario.durable);
        if (completed->storeMarker)
        {
            ITEM_CHECK((completed->storeMarker->scope == storeScope &&
                completed->storeMarker->root == PB59::Custody::Attempt{1, 1} &&
                completed->storeMarker->attempt == PB59::Custody::Attempt{1, 2}));
        }
        auto const ticket = completed->record.ticket;
        auto retained = pending.CopyRetainedCompletion(expected, expectedStamp, ticket);
        ITEM_CHECK(completed->expectedWrites && completed->expectedWrites->items.size() == 2);
        ITEM_CHECK(bool(retained) == (settlement != Settlement::NoWrite));
        if (retained)
        {
            static_assert(std::is_const_v<decltype(retained->expectedWrites)::element_type>);
            ITEM_CHECK(retained->expectedWrites == completed->expectedWrites);
            auto const& rows = retained->expectedWrites->items;
            ITEM_CHECK(rows[0].itemGuid == base && rows[1].itemGuid == item);
            ITEM_CHECK(std::get<uint64>(rows[1].link.parameters.at(0).data) == expected.owner &&
                std::get<uint32>(rows[1].link.parameters.at(3).data) == static_cast<uint32>(item));
            ITEM_CHECK(std::get<std::string>(rows[1].instance.parameters.at(12).data) == std::string("rune\0text", 9));
            ITEM_CHECK(retained->stamp == expectedStamp && retained->operation == expected &&
                retained->settlement == settlement);
            ITEM_CHECK(retained->record.ticket == ticket &&
                retained->record.state == SaveObserver::Store::State::Terminal &&
                retained->record.result.status == result.status &&
                retained->record.result.executionCode == scenario.code);
            ITEM_CHECK(retained->record.evidence.itemCount == 2 && retained->record.evidence.items[0] == base &&
                retained->record.evidence.items[1] == item);

            using Operation = PB59::Recovery::Operation;
            for (auto member : {&Operation::owner, &Operation::ownerIncarnation,
                     &Operation::sessionIncarnation, &Operation::ticket})
            {
                auto different = expected;
                ++(different.*member);
                ITEM_CHECK(!pending.CopyRetainedCompletion(different, expectedStamp, ticket));
            }
            for (auto member : {&PB59::Stamp::session, &PB59::Stamp::revision})
            {
                auto different = expectedStamp;
                ++(different.*member);
                ITEM_CHECK(!pending.CopyRetainedCompletion(expected, different, ticket));
            }
            auto differentTicket = ticket;
            ++differentTicket.slot;
            ITEM_CHECK(!pending.CopyRetainedCompletion(expected, expectedStamp, differentTicket));
            differentTicket = ticket;
            ++differentTicket.serial;
            ITEM_CHECK(!pending.CopyRetainedCompletion(expected, expectedStamp, differentTicket));
            differentTicket = ticket;
            ++differentTicket.identity.sequence;
            ITEM_CHECK(!pending.CopyRetainedCompletion(expected, expectedStamp, differentTicket));

            retained->record.result = Result::FromExecutionCode(Result::NotEnqueuedCode);
            retained->record.evidence.itemCount = 0;
            retained->expectedWrites.reset();
            auto const fresh = pending.CopyRetainedCompletion(expected, expectedStamp, ticket);
            ITEM_CHECK(fresh && fresh->record.result.executionCode == scenario.code &&
                fresh->record.evidence.itemCount == 2 && fresh->expectedWrites == completed->expectedWrites &&
                !fence.TryTrackWrite(expected.owner));
            ITEM_CHECK(bool(fresh->storeMarker) == scenario.durable);
        }
        ITEM_CHECK(std::ranges::any_of(pending._saves, [&](auto const& save)
        {
            return save && save->operation == expected && !save->receipt && !save->task;
        }) == (settlement != Settlement::NoWrite));
        if (scenario.durable)
        {
            for (auto& save : pending._saves)
                save.reset();
            ITEM_CHECK(fence.HasUnresolvedCustody() && !fence.TryTrackWrite(expected.owner));
        }
        ITEM_CHECK(RecoveryQueue->Empty() && TrackedStatement::Live == 0);
    }
    std::cout << Checks - before << " PB59 pending protected recovery checks PASS\n";
    return 0;
}

int Player::CheckForwardServiceLifetime()
{
    using namespace PB59::Custody;
    using Progress = PB59InventorySaveService::ForwardProgress;
    using Ledger = PB59::TransactionAdmission;
    unsigned const before = Checks;
    enum class Phase { Open, BeforeStart, DropAfterClose, DuringCommit, AfterReply, DuringExecutor, LostAck };
    for (auto phase : {Phase::Open, Phase::BeforeStart, Phase::DropAfterClose, Phase::DuringCommit,
        Phase::AfterReply, Phase::DuringExecutor, Phase::LostAck})
    {
        PB59InventorySaveService service, foreign;
        FixtureStoreSession session;
        Writer writer(session, {490, 1, {31}});
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        InventoryBatchFixture fixture(83), other(85);
        auto& actor = fixture.inventory.player;
        auto& otherActor = other.inventory.player;
        Player sender;
        sender.owner = ObjectGuid::Create<HighGuid::Player>(84);
        auto reservation = writer.ReserveForwardAttempt();
        ITEM_CHECK(reservation);
        auto task = service.BeginForwardMarker(actor, sender, {"fresh request", false}, std::move(*reservation));
        ITEM_CHECK(task && !service._fence.TryTrackWrite(83) && service._fence.TryTrackWrite(84));
        auto const handle = task->Handle();
        unsigned resolves = 0, rebuilds = 0, executions = 0;
        bool activeCustody = false, drainedInsideExecutor = true, transferred = false;
        auto resolve = [&](ObjectGuid id) -> Player*
        {
            ++resolves;
            return id == actor.owner ? &actor : (id == sender.owner ? &sender : nullptr);
        };
        auto rebuild = [&](Player const&, Player const&, auto const& command)
        {
            ++rebuilds;
            return command.argument == "fresh request" ? std::optional(60) : std::nullopt;
        };
        auto execute = [&](auto& holder, Player& bot, Player& master, int cap)
        {
            ++executions;
            activeCustody = &bot == &actor && &master == &sender && cap == 60 && !service._fence.TryTrackWrite(83);
            if (phase == Phase::DuringExecutor)
            {
                auto const progress = service.PollShutdown();
                drainedInsideExecutor = progress.drained || !progress.custodyHeld;
                Ledger::MutationScope batch(bot._pb59Transaction);
                if (!bot.ArmRecovery(batch.GetTicket()))
                    return;
                PB59::Recovery::Operation const operation{83, bot.GetPB59OwnerIncarnation(),
                    bot.session.incarnation, batch.GetTicket()};
                auto const stamp = *bot._pb59Equipment.Capture();
                auto payload = holder.PrepareRecovery(service._fence, &bot, operation, batch, stamp);
                transferred = payload && !service._fence.TryTrackWrite(83);
            }
        };
        ITEM_CHECK(foreign.ContinueForward(handle, resolve, rebuild, execute) == Progress::Refused);
        ITEM_CHECK(service.ContinueForward(handle, resolve, rebuild, execute) == Progress::Waiting);
        ITEM_CHECK(!resolves && !rebuilds && !executions);

        bool const closedBeforeStart = phase == Phase::BeforeStart || phase == Phase::DropAfterClose;
        if (closedBeforeStart)
        {
            auto const progress = service.PollShutdown();
            ITEM_CHECK(!progress.drained && progress.custodyHeld && !service._fence.TryTrackWrite(83));
            auto rejected = writer.ReserveForwardAttempt();
            ITEM_CHECK(rejected && !service.BeginForwardMarker(otherActor, sender, {}, std::move(*rejected)));
            ITEM_CHECK(service.ContinueForward(handle, resolve, rebuild, execute) == Progress::Refused);
        }
        bool outstandingInCommit = false;
        if (phase == Phase::DuringCommit)
        {
            session.beforeCommit = [&]
            {
                auto const progress = service.PollShutdown();
                outstandingInCommit = !progress.drained && progress.custodyHeld && !service._fence.TryTrackWrite(83);
            };
        }
        session.durable = phase != Phase::LostAck;
        if (phase == Phase::DropAfterClose)
            task.reset();
        else
        {
            auto detached = std::move(*task);
            task.reset();
            // Dropping the moved-from task cannot publish a fake early result.
            if (phase == Phase::Open)
                ITEM_CHECK(service.ContinueForward(handle, resolve, rebuild, execute) == Progress::Waiting);
            std::move(detached).Write(writer);
            auto const statements = session.executions;
            std::move(detached).Write(writer);
            ITEM_CHECK(session.executions == statements);
        }
        if (phase == Phase::DuringCommit)
            ITEM_CHECK(outstandingInCommit);
        if (phase == Phase::AfterReply || closedBeforeStart || phase == Phase::DuringCommit)
        {
            auto const progress = service.PollShutdown();
            ITEM_CHECK(progress.drained && progress.custodyHeld);
        }
        bool const admitted = phase == Phase::Open || phase == Phase::DuringExecutor;
        auto const observed = service.ContinueForward(handle, resolve, rebuild, execute);
        ITEM_CHECK(observed == (admitted ? Progress::Executed : Progress::Refused));
        ITEM_CHECK(executions == unsigned(admitted) && rebuilds == unsigned(admitted) && resolves == 4u * admitted);
        ITEM_CHECK(activeCustody == admitted);
        if (phase == Phase::DuringExecutor)
            ITEM_CHECK(!drainedInsideExecutor && transferred);
        ITEM_CHECK(service.ContinueForward(handle, resolve, rebuild, execute) == Progress::Refused);
        ITEM_CHECK(executions == unsigned(admitted) && RecoveryQueue->Empty());
        auto const final = service.PollShutdown();
        ITEM_CHECK(final.drained && final.custodyHeld && !service._fence.TryTrackWrite(83));
        if (phase == Phase::DropAfterClose)
            ITEM_CHECK(session.executions == 1);
    }
    std::cout << Checks - before << " PB59 forward service lifetime checks PASS\n";
    return 0;
}

int Player::CheckRecoveryMarkerService()
{
    using namespace PB59::Custody;
    using Ledger = PB59::TransactionAdmission;
    using Admission = PB59::InventoryWriteAdmission;
    using Settlement = PB59RecoveryWriteFence::RecoverySettlement;
    unsigned const before = Checks;
    enum class Phase
    {
        Commit, ClosedBeforeWrite, ClosedDuringWrite, Dropped, LostAck, StaleActor, Rejected, Cancelled
    };
    for (auto phase : {Phase::Commit, Phase::ClosedBeforeWrite, Phase::ClosedDuringWrite, Phase::Dropped,
        Phase::LostAck, Phase::StaleActor, Phase::Rejected, Phase::Cancelled})
    {
        PB59InventorySaveService service, foreign;
        FixtureStoreSession session;
        Writer writer(session, {490, 1, {38}});
        ITEM_CHECK(writer.AllocateGeneration() == 1);
        InventoryBatchFixture fixture(83);
        auto& actor = fixture.inventory.player;
        auto initial = writer.ReserveForwardAttempt();
        ITEM_CHECK(initial);
        auto forward = PB59PreparedForwardCustody::Prepare(service._fence, actor, actor, {}, std::move(*initial));
        ITEM_CHECK(forward);
        auto forwardRequest = forward->BeginMarker(actor, actor);
        ITEM_CHECK(forwardRequest);
        auto root = std::move(*forwardRequest).Write(writer);
        ITEM_CHECK(root.admission && RunForwardFixture(*forward, actor, std::move(*root.admission), [](Player&) {}));

        Ledger::MutationScope scope(actor._pb59Transaction);
        ITEM_CHECK(actor.ArmRecovery(scope.GetTicket()));
        auto const stamp = *actor._pb59Equipment.Capture();
        PB59::Recovery::Operation const operation{83, actor.GetPB59OwnerIncarnation(),
            actor.session.incarnation, scope.GetTicket()};
        auto payload = forward->PrepareRecovery(service._fence, &actor, operation, scope, stamp);
        auto reservation = writer.ReserveRecoveryAttempt(root.attempt);
        ITEM_CHECK(payload && reservation);
        ITEM_CHECK(!foreign.BeginRecoveryMarker(payload, &actor, scope, std::move(*reservation)) && payload);
        auto task = service.BeginRecoveryMarker(payload, &actor, scope, std::move(*reservation));
        ITEM_CHECK(task && !payload && !service._fence.TryTrackWrite(83) && RecoveryQueue->Empty());
        forward.reset();
        auto const handle = task->Handle();
        unsigned submissions = 0;
        bool trackedBeforeQueue = false;
        auto submit = [&](auto&& prepared)
        {
            ++submissions;
            trackedBeforeQueue = !service._fence.TryTrackWrite(83);
            CharacterDatabase.AsyncCommitPreparedTransactionWithTransferredOutcome(std::move(prepared));
        };
        ITEM_CHECK(foreign.ContinueRecovery(handle, &actor, scope, submit) == Admission::Declined);
        ITEM_CHECK(!service.ContinueRecovery(handle, &actor, scope, submit) && !submissions);

        if (phase == Phase::ClosedBeforeWrite || phase == Phase::Dropped)
        {
            auto const pending = service.PollShutdown();
            ITEM_CHECK(!pending.drained && pending.custodyHeld && !pending.recovery);
            ITEM_CHECK(service.ContinueRecovery(handle, &actor, scope, submit) == Admission::Closed);
        }
        bool waitedForCommit = false;
        if (phase == Phase::ClosedDuringWrite)
        {
            session.beforeCommit = [&]
            {
                auto const pending = service.PollShutdown();
                waitedForCommit = !pending.drained && pending.custodyHeld && !pending.recovery;
            };
        }
        session.durable = phase != Phase::LostAck;
        if (phase == Phase::Dropped)
            task.reset();
        else
            std::move(*task).Write(writer);
        if (phase == Phase::ClosedDuringWrite)
            ITEM_CHECK(waitedForCommit);
        if (phase == Phase::StaleActor)
            ++actor.session.incarnation;
        if (phase == Phase::Rejected)
            RecoveryQueue->Shutdown();

        bool const closed = phase == Phase::ClosedBeforeWrite || phase == Phase::ClosedDuringWrite ||
            phase == Phase::Dropped;
        bool const submitted = phase == Phase::Commit || phase == Phase::Rejected || phase == Phase::Cancelled;
        auto const outcome = service.ContinueRecovery(handle, &actor, scope, submit);
        ITEM_CHECK(outcome == (submitted ? Admission::Tracking : (closed ? Admission::Closed : Admission::Declined)));
        ITEM_CHECK(submissions == unsigned(submitted) && trackedBeforeQueue == submitted);
        ITEM_CHECK(service.ContinueRecovery(handle, &actor, scope, submit) ==
            (closed ? Admission::Closed : Admission::Declined));

        if (phase == Phase::Cancelled)
            RecoveryQueue->Cancel();
        if (phase == Phase::Commit)
        {
            MySQLConnection executor;
            SQLOperation* task = nullptr;
            ITEM_CHECK(RecoveryQueue->Pop(task) && task);
            std::unique_ptr<SQLOperation> owned(task);
            owned->SetConnection(&executor);
            owned->call();
            ITEM_CHECK(executor.statements == 4);
        }
        RecoveryQueue->Reset();
        auto const final = service.PollShutdown();
        ITEM_CHECK(final.drained && final.custodyHeld && bool(final.recovery) == submitted);
        if (submitted)
        {
            ITEM_CHECK(final.recovery->storeMarker && final.recovery->storeMarker->root == root.attempt);
            ITEM_CHECK(final.recovery->settlement ==
                (phase == Phase::Commit ? Settlement::NeedsVerification : Settlement::Uncertain));
        }
        ITEM_CHECK(!service._fence.TryTrackWrite(83) && TrackedStatement::Live == 0 && RecoveryQueue->Empty());
    }
    std::cout << Checks - before << " PB59 recovery marker service checks PASS\n";
    return 0;
}

int Player::CheckScheduledSaveService()
{
    using Admission = PB59::InventoryWriteAdmission;
    using Ledger = PB59::TransactionAdmission;
    unsigned const before = Checks;
    {
        PB59InventorySaveService service;
        InventoryBatchFixture fixture(83);
        auto& owner = fixture.inventory.player;
        owner.m_additionalSaveTimer = 3;
        owner.m_additionalSaveMask = 7;
        ITEM_CHECK(service.TryScheduledSave(owner, 2).status == Admission::Declined);
        ITEM_CHECK(owner.m_additionalSaveTimer == 1 && owner.m_additionalSaveMask == 7);
        owner.session.logout = true;
        ITEM_CHECK(service.TryScheduledSave(owner, 1).status == Admission::Declined);
        owner.session.logout = false;
        auto capture = service._fence.TryReserveCapture(83);
        ITEM_CHECK(capture);
        ITEM_CHECK(service.TryScheduledSave(owner, 1).status == Admission::WriterUnavailable);
        capture.reset();
        {
            Ledger::MutationScope mutation(owner._pb59Transaction);
            ITEM_CHECK(mutation.GetTicket() && service.TryScheduledSave(owner, 1).status == Admission::Declined);
        }
        ITEM_CHECK(owner.m_additionalSaveTimer == 1 && owner.m_additionalSaveMask == 7 && owner.scheduledTrace.empty());
        ITEM_CHECK(RecoveryQueue->Empty() && service._standalone.Idle() && TrackedStatement::Live == 0);
        ITEM_CHECK(service.PollShutdown().drained && service.TryScheduledSave(owner, 1).status == Admission::Closed);
        ITEM_CHECK(owner.m_additionalSaveTimer == 1 && owner.m_additionalSaveMask == 7);
    }

    enum class Outcome { Commit, CloseDuringBuild, RejectQueue, CancelQueue, Ambiguous, ThrowInBuild };
    for (auto outcome : {Outcome::Commit, Outcome::CloseDuringBuild, Outcome::RejectQueue,
        Outcome::CancelQueue, Outcome::Ambiguous, Outcome::ThrowInBuild})
    {
        PB59InventorySaveService service;
        bool protectedBuilder = false, closeWaited = false;
        {
            InventoryBatchFixture fixture(83);
            auto& owner = fixture.inventory.player;
            owner.m_additionalSaveTimer = 1;
            owner.m_additionalSaveMask = 7;
            owner.duringAdditionalSave = [&]
            {
                protectedBuilder = !owner._pb59Transaction.CanBegin() && !service._fence.TryReserveCapture(83);
                owner.m_additionalSaveTimer = 2'000;
                owner.m_additionalSaveMask = ADDITIONAL_SAVING_QUEST_STATUS;
                if (outcome == Outcome::CloseDuringBuild)
                {
                    auto const progress = service.PollShutdown();
                    closeWaited = !progress.drained && progress.custodyHeld;
                }
                if (outcome == Outcome::ThrowInBuild)
                    throw std::bad_alloc();
            };
            if (outcome == Outcome::RejectQueue)
                RecoveryQueue->Shutdown();
            auto const submitted = service.TryScheduledSave(owner, 1);
            bool const built = outcome != Outcome::ThrowInBuild;
            ITEM_CHECK(submitted.status == (built ? Admission::Tracking : Admission::Uncertain));
            ITEM_CHECK(submitted.ticket.guid == 83 && submitted.ticket.sequence && protectedBuilder);
            ITEM_CHECK(owner.m_additionalSaveTimer == 2'000 &&
                owner.m_additionalSaveMask == ADDITIONAL_SAVING_QUEST_STATUS);
            std::vector<unsigned> const expected = built ? std::vector<unsigned>{1, 2, 3, 4, 5, 6, 7, 8, 9} :
                std::vector<unsigned>{1};
            ITEM_CHECK(owner.scheduledTrace == expected && !CharacterDatabase.committed);
            ITEM_CHECK(!service._fence.TryReserveCapture(83) && service._fence.TryReserveCapture(84));
            if (outcome == Outcome::CloseDuringBuild)
                ITEM_CHECK(closeWaited && service.TryScheduledSave(owner, 3'000).status == Admission::Closed);
        }

        // The actor is gone. The service still owns the queued task and lease.
        if (outcome == Outcome::CancelQueue)
            RecoveryQueue->Cancel();
        else if (outcome != Outcome::RejectQueue && outcome != Outcome::ThrowInBuild)
        {
            SQLOperation* task = nullptr;
            ITEM_CHECK(RecoveryQueue->Pop(task) && task);
            MySQLConnection executor;
            if (outcome == Outcome::Ambiguous)
                executor.code = DatabaseTransactionResult::AmbiguousCode;
            std::unique_ptr<SQLOperation> owned(task);
            owned->SetConnection(&executor);
            owned->call();
            ITEM_CHECK(executor.statements == 9);
        }
        RecoveryQueue->Reset();
        auto const final = service.PollShutdown();
        bool const certain = outcome == Outcome::Commit || outcome == Outcome::CloseDuringBuild;
        ITEM_CHECK(final.drained && final.custodyHeld == !certain && !final.recovery);
        ITEM_CHECK(bool(service._fence.TryReserveCapture(83)) == certain);
        ITEM_CHECK(TrackedStatement::Live == 0 && RecoveryQueue->Empty());
    }
    std::cout << Checks - before << " PB59 scheduled-save service checks PASS\n";
    return 0;
}

int Player::CheckSharedSaveService()
{
    using Ledger = PB59::TransactionAdmission;
    using Admission = PB59::InventoryWriteAdmission;
    using Settlement = PB59RecoveryWriteFence::RecoverySettlement;
    unsigned const before = Checks;
    auto operation = [](Player const& player, Ledger::MutationScope const& scope)
    {
        return PB59::Recovery::Operation{player.owner.value, player.GetPB59OwnerIncarnation(),
            player.session.incarnation, scope.GetTicket()};
    };
    auto runNextTask = []
    {
        SQLOperation* task = nullptr;
        if (!RecoveryQueue->Pop(task))
            return std::size_t{0};
        std::unique_ptr<SQLOperation> ownedTask(task);
        MySQLConnection executor;
        task->SetConnection(&executor);
        task->call();
        return executor.statements;
    };
    {
        PB59InventorySaveService service;
        PB59::Recovery::Operation expected;
        uint64 standaloneGuid = 0;
        {
            InventoryBatchFixture conflict;
            auto& ordinary = conflict.inventory.player;
            standaloneGuid = ordinary.owner.value;
            ITEM_CHECK(service.TryStandalone(ordinary, false, false).status == Admission::Tracking);
            Ledger::MutationScope ordinaryScope(ordinary._pb59Transaction);
            ITEM_CHECK(ordinary.ArmRecovery(ordinaryScope.GetTicket()));
            ITEM_CHECK(service.TryRecovery(&ordinary, operation(ordinary, ordinaryScope),
                ordinaryScope, conflict.stamp) == Admission::Declined);

            InventoryBatchFixture recovery(401);
            auto& player = recovery.inventory.player;
            Ledger::MutationScope scope(player._pb59Transaction);
            ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
            expected = operation(player, scope);
            ITEM_CHECK(service.TryRecovery(&player, expected, scope, recovery.stamp) == Admission::Tracking);
            auto const progress = service.PollShutdown();
            ITEM_CHECK(!progress.drained && !progress.recovery && RecoveryQueue->Size() == 2);
            Player newOwner;
            ITEM_CHECK(service.TryStandalone(newOwner, false, false).status == Admission::Closed);
            ITEM_CHECK(service.TryStandalone(newOwner, true, false).status == Admission::Closed);
            ITEM_CHECK(service.TryRecovery(&player, expected, scope, recovery.stamp) == Admission::Closed);
        }
        ITEM_CHECK(runNextTask() == 1);
        auto progress = service.PollShutdown();
        ITEM_CHECK(!progress.drained && !progress.recovery && service._fence.TryTrackWrite(standaloneGuid));
        ITEM_CHECK(runNextTask() == 4);
        progress = service.PollShutdown();
        ITEM_CHECK(progress.drained && progress.custodyHeld && progress.recovery &&
            progress.recovery->operation == expected);
        ITEM_CHECK(progress.recovery->record.result.IsCommitted() &&
            progress.recovery->settlement == Settlement::NeedsVerification);
        ITEM_CHECK(!service._fence.TryTrackWrite(expected.owner) && !service.PollShutdown().recovery);
        ITEM_CHECK(RecoveryQueue->Empty() && TrackedStatement::Live == 0);
    }
    {
        PB59InventorySaveService service;
        InventoryBatchFixture fixture;
        auto& player = fixture.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const expected = operation(player, scope);
        bool entered = false;
        bool waitedForProducer = false;
        CharacterDatabase.beforePrepare = [&]
        {
            if (entered)
                return;
            entered = true;
            auto const progress = service.PollShutdown();
            waitedForProducer = !progress.drained && !progress.recovery && RecoveryQueue->Empty();
        };
        auto const result = service.TryRecovery(&player, expected, scope, fixture.stamp);
        CharacterDatabase.beforePrepare = {};
        ITEM_CHECK(entered && waitedForProducer && result == Admission::Closed);
        ITEM_CHECK(service.PollShutdown().drained && service._fence.TryTrackWrite(expected.owner));
        ITEM_CHECK(RecoveryQueue->Empty() && TrackedStatement::Live == 0);
    }
    {
        PB59InventorySaveService service;
        Player owner;
        bool pendingDuringBuild = false;
        owner.duringStandaloneBuild = [&]
        {
            auto const progress = service.PollShutdown();
            pendingDuringBuild = !progress.drained && !progress.recovery && RecoveryQueue->Empty();
        };
        auto const sent = service.TryStandalone(owner, false, false);
        ITEM_CHECK(pendingDuringBuild && sent.status == Admission::Tracking);
        ITEM_CHECK(!service.PollShutdown().drained && RecoveryQueue->Size() == 1);
        ITEM_CHECK(runNextTask() == 1 && service.PollShutdown().drained && RecoveryQueue->Empty());
    }
    for (bool fail : {false, true})
    {
        PB59InventorySaveService service;
        Player first, second;
        second.owner.value = 72;
        auto build = [&](auto const& transaction)
        {
            if (fail)
                throw std::runtime_error("two-character builder failed after admission");
            transaction->Append(new TrackedStatement(CHAR_REP_INVENTORY_ITEM, 4));
        };
        second.session.loading = true;
        ITEM_CHECK(service.TryPairedInventoryWrite(first, second, build).status == Admission::Declined);
        second.session.loading = false;
        auto const sent = service.TryPairedInventoryWrite(first, second, build);
        ITEM_CHECK(sent.status == (fail ? Admission::Uncertain : Admission::Tracking) &&
            sent.ticket.guid == first.owner.value && sent.ticket.secondGuid == second.owner.value);
        auto progress = service.PollShutdown();
        ITEM_CHECK(progress.custodyHeld && progress.drained == fail);
        ITEM_CHECK(service.TryPairedInventoryWrite(first, second, build).status == Admission::Closed);
        if (!fail)
        {
            ITEM_CHECK(runNextTask() == 1);
            progress = service.PollShutdown();
        }
        ITEM_CHECK(progress.drained && progress.custodyHeld == fail && RecoveryQueue->Empty());
    }
    {
        PB59InventorySaveService service;
        std::optional<PB59InventorySaveService::RecoveryCompletion> first;
        std::optional<PB59InventorySaveService::RecoveryCompletion> untouched;
        std::optional<PB59InventorySaveService::RecoveryCompletion> last;
        for (uint64 guid = 1; guid <= 256; ++guid)
        {
            InventoryBatchFixture fixture(guid);
            auto& player = fixture.inventory.player;
            Ledger::MutationScope scope(player._pb59Transaction);
            ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
            auto const expected = operation(player, scope);
            ITEM_CHECK(service.TryRecovery(&player, expected, scope, fixture.stamp) == Admission::Tracking);
            ITEM_CHECK(runNextTask() == 4);
            auto const result = service.PollReady();
            ITEM_CHECK(result && result->operation == expected && result->settlement == Settlement::NeedsVerification);
            if (guid == 1)
                first = result;
            if (guid == 2)
                untouched = result;
            if (guid == 256)
                last = result;
        }
        InventoryBatchFixture extra(257);
        auto& player = extra.inventory.player;
        Ledger::MutationScope scope(player._pb59Transaction);
        ITEM_CHECK(player.ArmRecovery(scope.GetTicket()));
        auto const preparedCalls = CharacterDatabase.preparedCalls;
        ITEM_CHECK(service.TryRecovery(&player, operation(player, scope), scope, extra.stamp) == Admission::Full);
        ITEM_CHECK(RecoveryQueue->Empty() && CharacterDatabase.preparedCalls == preparedCalls);
        Player held;
        held.owner = {1};
        ITEM_CHECK(service.TryStandalone(held, false, false).status == Admission::WriterUnavailable);
        using Readback = PB59PendingRecoverySaves::Readback;
        ITEM_CHECK(first && untouched && last);
        Readback::Identity untouchedKey{untouched->operation, untouched->stamp, untouched->record.ticket};
        Readback::Identity firstKey{first->operation, first->stamp, first->record.ticket};
        Readback::Identity lastKey{last->operation, last->stamp, last->record.ticket};
        auto crossed = firstKey; crossed.ticket = lastKey.ticket;
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(crossed));
        auto different = firstKey; ++different.stamp.revision;
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(different));
        auto request = service._recovery.BeginRetainedReadback(firstKey);
        ITEM_CHECK(request && request->Key() && *request->Key() == firstKey);
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(firstKey));
        // The other completion can begin independently, but the request cannot be replayed.
        auto other = service._recovery.BeginRetainedReadback(lastKey);
        ITEM_CHECK(other);
        ITEM_CHECK(service._recovery.FinishRetainedReadback(std::move(*request), std::nullopt).outcome ==
            Readback::Outcome::ReadbackUnavailable);
        ITEM_CHECK(service._recovery.FinishRetainedReadback(std::move(*request), std::nullopt).outcome ==
            Readback::Outcome::Refused);
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(firstKey));
        ITEM_CHECK(!service._fence.TryTrackWrite(1) && !service._fence.TryTrackWrite(256));
        ITEM_CHECK(service.PollShutdown().drained && !service._fence.TryTrackWrite(1) &&
            !service._fence.TryTrackWrite(256) && TrackedStatement::Live == 0);
        ITEM_CHECK(first && last && first->record.ticket.slot == last->record.ticket.slot &&
            first->record.ticket.serial != last->record.ticket.serial);
        auto const firstCopy = service.CopyRetainedRecoveryCompletion(
            first->operation, first->stamp, first->record.ticket);
        auto const lastCopy = service.CopyRetainedRecoveryCompletion(last->operation, last->stamp, last->record.ticket);
        ITEM_CHECK(firstCopy && firstCopy->record.ticket == first->record.ticket &&
            firstCopy->record.result.IsCommitted());
        ITEM_CHECK(lastCopy && lastCopy->record.ticket == last->record.ticket && lastCopy->record.result.IsCommitted());
        ITEM_CHECK(!service.CopyRetainedRecoveryCompletion(first->operation, first->stamp, last->record.ticket));
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(lastKey));
        // Unlike lastKey, this completion has never had a readback request.
        // A closed pool must reject it independently of the one-shot gate.
        ITEM_CHECK(!service._recovery.BeginRetainedReadback(untouchedKey));
        ITEM_CHECK(!service._fence.TryTrackWrite(2));
        ITEM_CHECK(service._recovery.FinishRetainedReadback(std::move(*other), std::nullopt).outcome ==
            Readback::Outcome::ReadbackUnavailable);
        ITEM_CHECK(!service._fence.TryTrackWrite(256));
    }
    {
        auto& original = PB59InventorySaveService::ProcessOwner();
        PB59::Recovery::Operation expected;
        {
            InventoryBatchFixture fixture(701);
            auto& oldOwner = fixture.inventory.player;
            Ledger::MutationScope scope(oldOwner._pb59Transaction);
            ITEM_CHECK(oldOwner.ArmRecovery(scope.GetTicket()));
            expected = operation(oldOwner, scope);
            ITEM_CHECK(original.TryRecovery(&oldOwner, expected, scope, fixture.stamp) == Admission::Tracking);
        }
        ITEM_CHECK(runNextTask() == 4);
        auto const progress = original.PollShutdown();
        ITEM_CHECK(progress.drained && progress.custodyHeld && progress.recovery);

        auto& afterRelog = PB59InventorySaveService::ProcessOwner();
        Player replacement;
        replacement.owner.value = expected.owner;
        ITEM_CHECK(&afterRelog == &original && afterRelog.PollShutdown().custodyHeld);
        ITEM_CHECK(afterRelog.TryStandalone(replacement, false, false).status == Admission::Closed);
        auto const retained = afterRelog.CopyRetainedRecoveryCompletion(expected, progress.recovery->stamp,
            progress.recovery->record.ticket);
        ITEM_CHECK(retained && retained->record.result.IsCommitted() &&
            !afterRelog._fence.TryTrackWrite(expected.owner));
    }
    std::cout << Checks - before << " PB59 shared save lifecycle checks PASS\n";
    return 0;
}

int main()
{
    using Value = decltype(PreparedStatementData::data);
    std::array<Value, 14> const expected{
        uint32{73}, uint64{0x1234567800000053}, uint32{37}, uint32{53}, uint32{19}, uint32{91},
        std::string("-7 0 2 9 -12 "), uint32{103},
        std::string("101 201 301 102 202 302 103 203 303 104 204 304 105 205 305 106 206 306 "
            "107 207 307 108 208 308 109 209 309 110 210 310 111 211 311 112 212 312 "),
        int32{-186}, uint32{126}, uint32{137}, std::string("rune\0text", 9), uint32{41}
    };
    for (ItemUpdateState state : {ITEM_NEW, ITEM_CHANGED})
    {
        for (bool wrapped : {false, true})
        {
            InspectTransaction transaction;
            {
                Item item;
                item.uState = state;
                item.wrapped = wrapped;
                item.mutationAllowed = false;
                Item const& source = item;
                ITEM_CHECK(source.AppendItemInstanceSave(transaction));
                ITEM_CHECK(item.uState == state && item.stateChanges == 0 &&
                    item.m_text == std::get<std::string>(expected[12]));
                item.m_text.assign(1024, '?');
                item.charges.fill(0);
            }
            bool const gift = state == ITEM_CHANGED && wrapped;
            ITEM_CHECK(transaction.GetSize() == (gift ? 2u : 1u));
            auto const& instance = transaction.StatementAt(0);
            ITEM_CHECK(instance.GetIndex() == (state == ITEM_NEW ? CHAR_REP_ITEM_INSTANCE : CHAR_UPD_ITEM_INSTANCE));
            auto const& fields = instance.GetParameters();
            ITEM_CHECK(fields.size() == expected.size());
            for (std::size_t index = 0; index < fields.size(); ++index)
                ITEM_CHECK(fields[index].data == expected[index]);
            if (gift)
            {
                auto const& owner = transaction.StatementAt(1);
                ITEM_CHECK(owner.GetIndex() == CHAR_UPD_GIFT_OWNER);
                ITEM_CHECK(owner.GetParameters().at(0).data == expected[1]);
                ITEM_CHECK(owner.GetParameters().at(1).data == expected[13]);
            }
            ITEM_CHECK(!CharacterDatabase.committed);
        }
    }
    ITEM_CHECK(TrackedStatement::Live == 0);
    for (ItemUpdateState state : {ITEM_UNCHANGED, ITEM_REMOVED})
    {
        Item item;
        item.uState = state;
        InspectTransaction transaction;
        ITEM_CHECK(!item.AppendItemInstanceSave(transaction) && transaction.GetSize() == 0);
        ITEM_CHECK(item.uState == state && !item.stateChanges);
    }
    {
        Item item;
        item.wrapped = true;
        InspectTransaction transaction;
        CharacterDatabase.failOn = CHAR_UPD_GIFT_OWNER;
        bool failed = false;
        try
        {
            (void)item.AppendItemInstanceSave(transaction);
        }
        catch (std::bad_alloc const&)
        {
            failed = true;
        }
        CharacterDatabase.failOn = -1;
        ITEM_CHECK(failed && transaction.GetSize() == 0 && TrackedStatement::Live == 0);
        ITEM_CHECK(item.uState == ITEM_CHANGED && !item.stateChanges && !CharacterDatabase.committed);
    }
    {
        Item item;
        item.wrapped = true;
        auto transaction = CharacterDatabase.BeginTransaction();
        item.mutationAllowed = false;
        item.SaveToDB(transaction);
        ITEM_CHECK(transaction->GetSize() == 0 && item.uState == ITEM_CHANGED && !item.stateChanges);
        item.mutationAllowed = true;
        item.SaveToDB(transaction);
        ITEM_CHECK(transaction->GetSize() == 2 && item.uState == ITEM_UNCHANGED && item.stateChanges == 1);
        ITEM_CHECK(!CharacterDatabase.committed);
        item.SaveToDB(transaction);
        ITEM_CHECK(transaction->GetSize() == 2 && item.stateChanges == 2);
    }
    {
        Item item;
        item.uState = ITEM_NEW;
        item.SaveToDB(nullptr);
        ITEM_CHECK(item.stateChanges == 1 && item.uState == ITEM_UNCHANGED);
        ITEM_CHECK(CharacterDatabase.committed && CharacterDatabase.committed->GetSize() == 1);
        ITEM_CHECK(CharacterDatabase.committed->StatementAt(0).GetIndex() == CHAR_REP_ITEM_INSTANCE);
        CharacterDatabase.committed.reset();
    }
    {
        auto* item = new Item;
        item->uState = ITEM_REMOVED;
        item->wrapped = true;
        unsigned const before = Item::Destroyed;
        item->SaveToDB(nullptr);
        ITEM_CHECK(Item::Destroyed == before + 1);
        ITEM_CHECK(CharacterDatabase.committed && CharacterDatabase.committed->GetSize() == 2);
        ITEM_CHECK(CharacterDatabase.committed->StatementAt(0).GetIndex() == CHAR_DEL_ITEM_INSTANCE);
        ITEM_CHECK(CharacterDatabase.committed->StatementAt(1).GetIndex() == CHAR_DEL_GIFT);
        ITEM_CHECK(CharacterDatabase.committed->StatementAt(0).GetParameters().at(0).data == expected[13]);
        CharacterDatabase.committed.reset();
    }
    ITEM_CHECK(TrackedStatement::Live == 0);
    std::cout << Checks << " PB59 item-instance save checks PASS\n";
    if (auto const status = CheckInventoryLinks())
        return status;
    if (auto const status = CheckInventoryBatch())
        return status;
    if (auto const status = Player::CheckForwardCustody())
        return status;
    if (auto const status = Player::CheckSerializedForwardContinuation())
        return status;
    if (auto const status = Player::CheckRecoveryPayload())
        return status;
    if (auto const status = Player::CheckContinuousRecoveryCustody())
        return status;
    if (auto const status = Player::CheckExactRecoveryMembership())
        return status;
    if (auto const status = Player::CheckPendingRecoverySaves())
        return status;
    if (auto const status = Player::CheckForwardServiceLifetime())
        return status;
    if (auto const status = Player::CheckRecoveryMarkerService())
        return status;
    if (auto const status = Player::CheckScheduledSaveService())
        return status;
    return Player::CheckSharedSaveService();
}
