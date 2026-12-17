// Deferred real database regression. Never compile/run without approval.
// Use fresh disposable ip_paid_harness and a least-privilege harness account.
#include "DatabaseEnv.h"
#include "MySQLThreading.h"
#include "MySQLConnection.h"
#include "MySQLPreparedStatement.h"
#include <mysql.h>
#include <chrono>
#include <future>
#include <thread>
#include "QueryResult.h"
#include "QueryHolder.h"
#include "Field.h"
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

static unsigned failures=0;
static void Check(bool ok,char const* text)
{
    std::printf("%s: %s\n",ok?"PASS":"FAIL",text);
    if (!ok) ++failures;
}
static bool SafeConnection(std::string const& connection)
{
    std::istringstream in(connection);
    std::vector<std::string> fields;
    std::string field;
    while (std::getline(in,field,';')) fields.push_back(field);
    return fields.size()==5 && fields[0]=="127.0.0.1" &&
        fields[2]=="harness" && fields[4]=="ip_paid_harness";
}
static bool Predicate(std::string const& sql)
{
    auto r=CharacterDatabase.Query("SELECT IF(({}),1,0)",sql);
    return r && r->Fetch()[0].Get<uint32>()==1;
}
static bool Once(CharacterDatabaseTransaction tx)
{
    return CharacterDatabase.AsyncCommitTransactionOnce(std::move(tx)).m_future.get();
}
static void Gold(CharacterDatabaseTransaction& tx,uint32 amount)
{
    auto* stmt=CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
    stmt->SetData(0,amount);
    stmt->SetData(1,1220u);
    tx->Append(stmt);
}
static bool State(uint32 money,uint32 value)
{
    return Predicate(Acore::StringFormat(
        "EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money={})"
        " AND EXISTS (SELECT 1 FROM harness_checked_transaction WHERE id=1 AND value={})",
        money,value));
}
// Exact statement catalogue from LoginQueryHolder::Initialize at 8e22c9b1.
// Include the optional declined-name query; Playerbots inherits this holder.
// Keep this fixture in sync with the runtime holder (not a WorldSession test).
static void CheckFullLoginCatalogue()
{
    Check(Predicate(
        "(SELECT COUNT(*) FROM information_schema.tables WHERE table_schema=DATABASE() AND engine='InnoDB' AN"
        "D table_name IN ('characters','character_aura','character_spell','character_queststatus','character_"
        "queststatus_daily','character_queststatus_weekly','character_queststatus_monthly','character_questst"
        "atus_seasonal','character_reputation','character_inventory','item_instance','character_action','char"
        "acter_social','character_homebind','character_spell_cooldown','character_declinedname','character_ac"
        "hievement','character_achievement_progress','character_equipmentsets','character_entry_point','chara"
        "cter_glyphs','character_talent','character_skills','character_battleground_random','character_banned"
        "','character_queststatus_rewarded','account_instance_times','character_brew_of_the_month','mail_item"
        "s','mail','character_account_data','corpse','character_achievement_offline_updates','character_pet',"
        "'character_settings'))=35"
        ),"all 35 login source tables are InnoDB in disposable schema");

    struct Entry { CharacterDatabaseStatements statement; uint32 key; };
    Entry const queries[] = {
        {CHAR_SEL_CHARACTER, 1220u},
        {CHAR_SEL_CHARACTER_AURAS, 1220u},
        {CHAR_SEL_CHARACTER_SPELL, 1220u},
        {CHAR_SEL_CHARACTER_QUESTSTATUS, 1220u},
        {CHAR_SEL_CHARACTER_DAILYQUESTSTATUS, 1220u},
        {CHAR_SEL_CHARACTER_WEEKLYQUESTSTATUS, 1220u},
        {CHAR_SEL_CHARACTER_MONTHLYQUESTSTATUS, 1220u},
        {CHAR_SEL_CHARACTER_SEASONALQUESTSTATUS, 1220u},
        {CHAR_SEL_CHARACTER_REPUTATION, 1220u},
        {CHAR_SEL_CHARACTER_INVENTORY, 1220u},
        {CHAR_SEL_CHARACTER_ACTIONS, 1220u},
        {CHAR_SEL_MAIL, 1220u},
        {CHAR_SEL_MAILITEMS, 1220u},
        {CHAR_SEL_CHARACTER_SOCIALLIST, 1220u},
        {CHAR_SEL_CHARACTER_HOMEBIND, 1220u},
        {CHAR_SEL_CHARACTER_SPELLCOOLDOWNS, 1220u},
        {CHAR_SEL_CHARACTER_DECLINEDNAMES, 1220u},
        {CHAR_SEL_CHARACTER_ACHIEVEMENTS, 1220u},
        {CHAR_SEL_CHARACTER_CRITERIAPROGRESS, 1220u},
        {CHAR_SEL_CHARACTER_EQUIPMENTSETS, 1220u},
        {CHAR_SEL_CHARACTER_ENTRY_POINT, 1220u},
        {CHAR_SEL_CHARACTER_GLYPHS, 1220u},
        {CHAR_SEL_CHARACTER_TALENTS, 1220u},
        {CHAR_SEL_PLAYER_ACCOUNT_DATA, 1220u},
        {CHAR_SEL_CHARACTER_SKILLS, 1220u},
        {CHAR_SEL_CHARACTER_RANDOMBG, 1220u},
        {CHAR_SEL_CHARACTER_BANNED, 1220u},
        {CHAR_SEL_CHARACTER_QUESTSTATUSREW, 1220u},
        {CHAR_SEL_BREW_OF_THE_MONTH, 1220u},
        {CHAR_SEL_ACCOUNT_INSTANCELOCKTIMES, 1u},
        {CHAR_SEL_CORPSE_LOCATION, 1220u},
        {CHAR_SEL_CHAR_SETTINGS, 1220u},
        {CHAR_SEL_CHAR_PETS, 1220u},
        {CHAR_SEL_CHAR_ACHIEVEMENT_OFFLINE_UPDATES, 1220u},
    };
    auto holder = std::make_shared<CharacterDatabaseQueryHolder>();
    holder->SetSize(sizeof(queries)/sizeof(queries[0]));
    for (std::size_t i=0; i<sizeof(queries)/sizeof(queries[0]); ++i)
    {
        auto* stmt = CharacterDatabase.GetPreparedStatement(queries[i].statement);
        stmt->SetData(0,queries[i].key);
        if (!holder->SetPreparedQuery(i,stmt))
        {
            Check(false,"full login catalogue configuration");
            return;
        }
    }
    auto read = CharacterDatabase.DelayQueryHolderSnapshotOnce(holder);
    read.m_future.get();
    auto row = holder->GetPreparedResult(0);
    Check(holder->HasCompletedReadOnlySnapshot() &&
        holder->GetBufferStatus()==QueryHolderBufferStatus::Complete &&
        row && row->GetRowCount()==1 && row->Fetch()[0].Get<uint32>()==1220u &&
        row->Fetch()[1].Get<uint32>()==1u && row->Fetch()[8].Get<uint32>()==1000000u,
        "full 34-query login catalogue snapshot and character money preimage");
}

// Test-only prepared catalogue. Named locks are deterministic inter-connection
// barriers, never part of a real login query. The production statement catalogue
// and production snapshot API are unchanged.
class SnapshotProbeConnection final : public MySQLConnection
{
public:
    explicit SnapshotProbeConnection(MySQLConnectionInfo& info) : MySQLConnection(info) {}
    void DoPrepareStatements() override
    {
        if (!m_reconnecting)
            m_stmts.resize(5);
        PrepareStatement(0,"SELECT money FROM characters WHERE guid=1220 AND account=1",CONNECTION_SYNCH);
        PrepareStatement(1,"SELECT CAST(GET_LOCK('cosmic_alt_probe_ready',0) AS UNSIGNED)",CONNECTION_SYNCH);
        PrepareStatement(2,"SELECT CAST(GET_LOCK('cosmic_alt_probe_gate',20) AS UNSIGNED)",CONNECTION_SYNCH);
        PrepareStatement(3,"SELECT money FROM characters WHERE guid=1220 AND account=1",CONNECTION_SYNCH);
        PrepareStatement(4,"SELECT value FROM harness_checked_transaction WHERE id=1",CONNECTION_SYNCH);
    }
};

static uint64 Scalar(MySQLConnection& connection, std::string const& sql)
{
    std::unique_ptr<ResultSet> row(connection.Query(sql));
    // Direct MySQLConnection::Query returns an unpositioned text result.
    // Unlike DatabaseWorkerPool::Query, it does not call NextRow().
    return row && row->GetRowCount()==1 && row->NextRow() ? row->Fetch()[0].Get<uint64>() : 0;
}
static bool ProbeValue(SQLQueryHolder<SnapshotProbeConnection> const& holder,
                       std::size_t index,uint32 expected)
{
    auto row=holder.GetPreparedResult(index);
    return row && row->GetRowCount()==1 && row->Fetch()[0].Get<uint32>()==expected;
}
static bool ProbeLock(SQLQueryHolder<SnapshotProbeConnection> const& holder,std::size_t index)
{
    auto row=holder.GetPreparedResult(index);
    return row && row->GetRowCount()==1 && row->Fetch()[0].Get<uint64>()==1;
}

struct ProbeResult { bool expectedOutcome=false; bool subsequentRead=false; };
static ProbeResult RunSnapshotReader(std::string const& connection,
                                    std::promise<uint64>& identity,bool interrupt)
{
    // Every connection is constructed, used and destroyed on its own thread.
    if (mysql_thread_init())
    {
        identity.set_value(0);
        return {};
    }
    struct ThreadEnd { ~ThreadEnd() { mysql_thread_end(); } } end;
    MySQLConnectionInfo info(connection);
    SnapshotProbeConnection reader(info);
    if (reader.Open() || !reader.PrepareStatements())
    {
        identity.set_value(0);
        return {};
    }
    uint64 const id=Scalar(reader,"SELECT CONNECTION_ID()");
    identity.set_value(id);
    if (!id) return {};

    SQLQueryHolder<SnapshotProbeConnection> holder;
    holder.SetSize(5);
    for (uint32 i=0;i<5;++i)
        if (!holder.SetPreparedQuery(i,new PreparedStatement<SnapshotProbeConnection>(i,0)))
            return {};
    bool const completed=reader.ReadQueryHolderSnapshotOnce(holder);
    bool expected=false;
    if (interrupt)
    {
        expected=!completed && !holder.HasCompletedReadOnlySnapshot() &&
            holder.GetBufferStatus()==QueryHolderBufferStatus::Failed;
        for (uint32 i=0;i<5;++i)
            expected=expected && !holder.GetPreparedResult(i);
    }
    else
    {
        expected=completed && holder.HasCompletedReadOnlySnapshot() &&
            holder.GetBufferStatus()==QueryHolderBufferStatus::Complete &&
            ProbeValue(holder,0,1000000) && ProbeLock(holder,1) && ProbeLock(holder,2) &&
            ProbeValue(holder,3,1000000) && ProbeValue(holder,4,10);
        // Named locks survive COMMIT. Release on this test connection only.
        expected=Scalar(reader,"SELECT RELEASE_LOCK('cosmic_alt_probe_gate')")==1 && expected;
        expected=Scalar(reader,"SELECT RELEASE_LOCK('cosmic_alt_probe_ready')")==1 && expected;
    }

    // A second snapshot on the same connection object must see fresh data,
    // or recover cleanly after the deliberately lost connection.
    SQLQueryHolder<SnapshotProbeConnection> fresh;
    fresh.SetSize(2);
    bool const configured=fresh.SetPreparedQuery(0,new PreparedStatement<SnapshotProbeConnection>(0,0)) &&
        fresh.SetPreparedQuery(1,new PreparedStatement<SnapshotProbeConnection>(4,0));
    bool const next=configured && reader.ReadQueryHolderSnapshotOnce(fresh) &&
        fresh.HasCompletedReadOnlySnapshot() &&
        ProbeValue(fresh,0,interrupt?1000000u:900000u) &&
        ProbeValue(fresh,1,interrupt?10u:11u);
    return {expected,next && (!interrupt || Scalar(reader,"SELECT CONNECTION_ID()")!=id)};
}

static void CheckInterleavedSnapshot(std::string const& connection,bool interrupt)
{
    // main() already checked the exact disposable connection string/schema
    // and preimage. The named locks and optional KILL are fixture-only.
    MySQLConnectionInfo info(connection);
    SnapshotProbeConnection writer(info);
    if (writer.Open())
    {
        Check(false,"snapshot probe opens dedicated connection");
        return;
    }
    if (!writer.PrepareStatements())
    {
        Check(false,"snapshot probe prepares dedicated catalogue");
        return;
    }
    if (Scalar(writer,"SELECT IF(DATABASE()='ip_paid_harness',1,0)")!=1)
    {
        Check(false,"snapshot probe confirms exact disposable schema");
        return;
    }
    if (Scalar(writer,"SELECT GET_LOCK('cosmic_alt_probe_gate',0)")!=1)
    {
        Check(false,"snapshot probe acquires test gate");
        return;
    }
    std::promise<uint64> identity;
    auto idFuture=identity.get_future();
    auto worker=std::async(std::launch::async,RunSnapshotReader,
                           std::cref(connection),std::ref(identity),interrupt);
    uint64 const readerId=idFuture.get();
    bool ready=false;
    auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (readerId && std::chrono::steady_clock::now()<deadline)
    {
        if (Scalar(writer,"SELECT IS_USED_LOCK('cosmic_alt_probe_ready')")==readerId)
        {
            ready=true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Reader holds the ready lock only after its first gold SELECT, while
    // this connection still holds the gate. No timing-only race assumption.
    Check(ready,"reader reached deterministic snapshot barrier");
    bool effect=false;
    if (ready && interrupt)
    {
        // Kill ONLY the exact dedicated reader connection owned by the
        // synthetic harness user, never a pool worker or an arbitrary ID.
        effect=readerId!=Scalar(writer,"SELECT CONNECTION_ID()") &&
            writer.Execute("KILL CONNECTION "+std::to_string(readerId));
    }
    else if (ready)
    {
        effect=writer.Execute("START TRANSACTION") &&
            writer.Execute("UPDATE characters SET money=900000 WHERE guid=1220 AND account=1 AND money=1000000") &&
            writer.Execute("UPDATE harness_checked_transaction SET value=11 WHERE id=1 AND value=10") &&
            writer.Execute("COMMIT") && State(900000,11);
        if (!effect) writer.Execute("ROLLBACK");
    }
    Check(effect,interrupt?"dedicated reader connection killed":"concurrent writer committed gold and marker");
    Check(Scalar(writer,"SELECT RELEASE_LOCK('cosmic_alt_probe_gate')")==1,"writer releases test gate");
    auto const result=worker.get();
    Check(ready && effect && result.expectedOutcome,
          interrupt?"lost connection discards entire partial snapshot":"snapshot retains pre-commit gold and marker");
    Check(result.subsequentRead,
          interrupt?"same connection object reconnects and reads fresh snapshot":"next snapshot sees committed gold and marker");
    if (!interrupt)
    {
        // Restore only this exact synthetic fixture for existing tests.
        bool const restored=writer.Execute("START TRANSACTION") &&
            writer.Execute("UPDATE characters SET money=1000000 WHERE guid=1220 AND account=1 AND money=900000") &&
            writer.Execute("UPDATE harness_checked_transaction SET value=10 WHERE id=1 AND value=11") &&
            writer.Execute("COMMIT") && State(1000000,10);
        if (!restored) writer.Execute("ROLLBACK");
        Check(restored,"restore exact synthetic fixture preimage");
    }
    else
        Check(State(1000000,10),"interrupted read leaves gold and marker unchanged");
}

// Real pool boundary regression on the existing disposable schema only.
using IdleResult=decltype(CharacterDatabase)::ExclusiveIdleResult;

static IdleResult IdleAttempt(std::string_view before,CharacterDatabaseTransaction const& tx,std::string_view after)
{
    auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    do
    {
        auto const result=CharacterDatabase.TryExclusiveIdleTransactionOnce(before,tx,after);
        if (result!=IdleResult::Busy) return result;
        // Only Busy permits another attempt: no SQL has been submitted.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now()<deadline);
    return IdleResult::Busy;
}

static void CheckExclusiveIdleBoundary(std::string const& connection)
{
    auto const before="EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=750000)"
        " AND EXISTS (SELECT 1 FROM harness_checked_transaction WHERE id=1 AND value=30)";
    auto const after="EXISTS (SELECT 1 FROM characters WHERE guid=1220 AND account=1 AND money=700000)"
        " AND EXISTS (SELECT 1 FROM harness_checked_transaction WHERE id=1 AND value=31)";
    auto tx=CharacterDatabase.BeginTransaction();
    tx->Append("UPDATE characters SET money=700000 WHERE guid=1220 AND account=1 AND money=750000");
    tx->Append("UPDATE harness_checked_transaction SET value=31 WHERE id=1 AND value=30");
    auto asyncOnly=CharacterDatabase.BeginTransaction();
    Gold(asyncOnly,1);
    Check(CharacterDatabase.TryExclusiveIdleTransactionOnce(before,asyncOnly,after)==IdleResult::Unavailable,
        "exclusive idle refuses prepared statements from asynchronous catalogue");

    // A separate disposable connection holds a row lock, forcing the
    // pool's worker to be executing even when the queue is empty.
    MySQLConnectionInfo info(connection);
    SnapshotProbeConnection blocker(info);
    if (blocker.Open() || !blocker.Execute("START TRANSACTION") ||
        !blocker.Execute("UPDATE characters SET money=money WHERE guid=1220"))
    {
        Check(false,"exclusive idle fixture holds character row lock");
        return;
    }
    auto pending=CharacterDatabase.BeginTransaction();
    pending->Append("UPDATE characters SET money=money WHERE guid=1220");
    auto running=CharacterDatabase.AsyncCommitTransactionOnce(pending);
    auto const deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (CharacterDatabase.QueueSize()!=0 && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    bool const inFlight=CharacterDatabase.QueueSize()==0 &&
        running.m_future.wait_for(std::chrono::seconds(0))!=std::future_status::ready;
    Check(inFlight && CharacterDatabase.TryExclusiveIdleTransactionOnce(before,tx,after)==IdleResult::Busy,
        "exclusive idle boundary refuses a popped but executing transaction");
    Check(blocker.Execute("ROLLBACK"),"exclusive idle fixture releases row lock");
    Check(running.m_future.get() && State(750000,30),"prior ordinary writer completes without loss");

    Check(IdleAttempt(before,tx,after)==IdleResult::VerifiedCommit && State(700000,31),
        "exclusive idle checks preimage, commits once and verifies both effects");
    Check(IdleAttempt(before,tx,after)==IdleResult::PreconditionRejected && State(700000,31),
        "stale preimage cannot resubmit an already committed purchase");
    auto fail=CharacterDatabase.BeginTransaction();
    fail->Append("UPDATE characters SET money=1 WHERE guid=1220 AND account=1");
    fail->Append("INSERT INTO harness_checked_transaction(id,value) VALUES (1,999)");
    Check(IdleAttempt(after,fail,"0")==IdleResult::Uncertain && State(700000,31),
        "failed effect without positive proof is uncertain; no legacy retry");
    auto restore=CharacterDatabase.BeginTransaction();
    Gold(restore,750000);
    restore->Append("UPDATE harness_checked_transaction SET value=30 WHERE id=1");
    Check(Once(restore) && State(750000,30),"ordinary transactions still work after exclusive idle boundary");
}

int main(int argc,char** argv)
{
    if (argc!=2 || !SafeConnection(argv[1])) return 2;
    MySQL::Library_Init();
    // A single worker ensures subsequent tests exercise the same connection.
    CharacterDatabase.SetConnectionInfo(argv[1],1,1);
    if (CharacterDatabase.Open() || !CharacterDatabase.PrepareStatements()) return 2;
    if (!Predicate("BINARY DATABASE()=BINARY 'ip_paid_harness'") || !State(1000000,10))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }

    // The checked holder distinguishes successful empty SELECTs from a
    // missing/failed buffer. This is not a durable login snapshot test.
    auto holder = std::make_shared<CharacterDatabaseQueryHolder>();
    holder->SetSize(3);
    auto* present = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    present->SetData(0,1220u);
    auto* absent = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
    absent->SetData(0,0u);
    bool const configured = holder->SetPreparedQuery(0,present) &&
        holder->SetPreparedQuery(2,absent);
    if (!configured) { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto checked = CharacterDatabase.DelayQueryHolderChecked(holder);
    checked.m_future.get();
    Check(holder->GetBufferStatus()==QueryHolderBufferStatus::Complete &&
        holder->GetPreparedResult(0) && holder->GetPreparedResult(0)->IsFullyBuffered() &&
        !holder->GetPreparedResult(1) && !holder->GetPreparedResult(2),
        "checked holder accepts populated and empty SELECTs and unused index");
    auto empty = std::make_shared<CharacterDatabaseQueryHolder>();
    empty->SetSize(1);
    auto emptyChecked = CharacterDatabase.DelayQueryHolderChecked(empty);
    emptyChecked.m_future.get();
    Check(empty->GetBufferStatus()==QueryHolderBufferStatus::Failed &&
        !empty->GetPreparedResult(0),"checked holder rejects no submitted queries");
    auto refused = std::make_shared<CharacterDatabaseQueryHolder>();
    refused->SetSize(2);
    auto* before = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    before->SetData(0,1220u);
    auto* write = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
    write->SetData(0,1u);
    write->SetData(1,1220u);
    if (!refused->SetPreparedQuery(0,before) || !refused->SetPreparedQuery(1,write))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto refusedRead = CharacterDatabase.DelayQueryHolderChecked(refused);
    refusedRead.m_future.get();
    Check(refused->GetBufferStatus()==QueryHolderBufferStatus::Failed &&
        !refused->GetPreparedResult(0) && !refused->GetPreparedResult(1) &&
        State(1000000,10),"checked holder refuses DML before executing any query");

    auto legacyHolder = std::make_shared<CharacterDatabaseQueryHolder>();
    legacyHolder->SetSize(1);
    auto* legacyQuery = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    legacyQuery->SetData(0,1220u);
    if (!legacyHolder->SetPreparedQuery(0,legacyQuery))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto legacyRead = CharacterDatabase.DelayQueryHolder(legacyHolder);
    legacyRead.m_future.get();
    Check(legacyHolder->GetBufferStatus()==QueryHolderBufferStatus::NotChecked &&
        legacyHolder->GetPreparedResult(0),"legacy holder remains available");

    auto snapshot = std::make_shared<CharacterDatabaseQueryHolder>();
    snapshot->SetSize(2);
    auto* snapshotChar = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    snapshotChar->SetData(0,1220u);
    auto* snapshotEmpty = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
    snapshotEmpty->SetData(0,0u);
    if (!snapshot->SetPreparedQuery(0,snapshotChar) || !snapshot->SetPreparedQuery(1,snapshotEmpty))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto snapshotRead = CharacterDatabase.DelayQueryHolderSnapshotOnce(snapshot);
    snapshotRead.m_future.get();
    Check(snapshot->HasCompletedReadOnlySnapshot() &&
        snapshot->GetBufferStatus()==QueryHolderBufferStatus::Complete &&
        snapshot->GetPreparedResult(0) && !snapshot->GetPreparedResult(1),
        "read-only consistent snapshot returns populated and empty results");
    Check(!holder->HasCompletedReadOnlySnapshot() && !legacyHolder->HasCompletedReadOnlySnapshot(),
        "ordinary and checked holders never attest a snapshot");

    auto deniedSnapshot = std::make_shared<CharacterDatabaseQueryHolder>();
    deniedSnapshot->SetSize(1);
    auto* deniedWrite = CharacterDatabase.GetPreparedStatement(CHAR_UDP_CHAR_MONEY);
    deniedWrite->SetData(0,1u);
    deniedWrite->SetData(1,1220u);
    if (!deniedSnapshot->SetPreparedQuery(0,deniedWrite))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto deniedRead = CharacterDatabase.DelayQueryHolderSnapshotOnce(deniedSnapshot);
    deniedRead.m_future.get();
    Check(!deniedSnapshot->HasCompletedReadOnlySnapshot() &&
        deniedSnapshot->GetBufferStatus()==QueryHolderBufferStatus::Failed &&
        State(1000000,10),"snapshot refuses DML without touching gold");

    // Callback delivery is single-use and observes broken futures.
    auto callbackHolder = std::make_shared<CharacterDatabaseQueryHolder>();
    callbackHolder->SetSize(1);
    auto* callbackStmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHARACTER);
    callbackStmt->SetData(0,1220u);
    if (!callbackHolder->SetPreparedQuery(0,callbackStmt))
    { CharacterDatabase.Close(); MySQL::Library_End(); return 2; }
    auto callback = CharacterDatabase.DelayQueryHolderSnapshotOnce(callbackHolder);
    unsigned deliveries=0;
    bool deliveredSnapshot=false;
    callback.AfterComplete([&](SQLQueryHolderBase const& loaded)
    {
        ++deliveries;
        deliveredSnapshot=loaded.HasCompletedReadOnlySnapshot() &&
            loaded.GetBufferStatus()==QueryHolderBufferStatus::Complete;
    });
    callback.m_future.wait();
    Check(callback.InvokeIfReady() && !callback.InvokeIfReady() &&
        deliveries==1 && deliveredSnapshot,"snapshot callback consumes successful future once");

    auto abandoned = std::make_shared<CharacterDatabaseQueryHolder>();
    abandoned->SetSize(1);
    QueryResultHolderFuture abandonedFuture;
    {
        QueryResultHolderPromise promise;
        abandonedFuture=promise.get_future();
    }
    SQLQueryHolderCallback abandonedCallback(std::move(abandoned),std::move(abandonedFuture),
        QueryHolderMode::ReadOnlySnapshot);
    unsigned failuresDelivered=0;
    bool deliveredFailure=false;
    abandonedCallback.AfterComplete([&](SQLQueryHolderBase const& loaded)
    {
        ++failuresDelivered;
        deliveredFailure=!loaded.HasCompletedReadOnlySnapshot() &&
            loaded.GetBufferStatus()==QueryHolderBufferStatus::Failed &&
            !loaded.GetPreparedResult(0);
    });
    Check(abandonedCallback.InvokeIfReady() && !abandonedCallback.InvokeIfReady() &&
        failuresDelivered==1 && deliveredFailure,"broken snapshot promise delivered as failure once");

    CheckFullLoginCatalogue();
    CheckInterleavedSnapshot(argv[1],false);
    CheckInterleavedSnapshot(argv[1],true);

    Check(!Once(CharacterDatabase.BeginTransaction()),"empty transaction refused");
    auto ddl=CharacterDatabase.BeginTransaction();
    Gold(ddl,1);
    ddl->Append("CREATE TABLE harness_forbidden_ddl (id INT PRIMARY KEY) ENGINE=InnoDB");
    Check(!Once(std::move(ddl)) && State(1000000,10),"DDL preflight refuses whole transaction");
    Check(Predicate("NOT EXISTS (SELECT 1 FROM information_schema.tables"
        " WHERE table_schema=DATABASE() AND table_name='harness_forbidden_ddl')"),"no forbidden table");
    auto multi=CharacterDatabase.BeginTransaction();
    Gold(multi,1);
    multi->Append("UPDATE harness_checked_transaction SET value=0 WHERE id=1; COMMIT");
    Check(!Once(std::move(multi)) && State(1000000,10),"multi-statement SQL refused");

    auto fail=CharacterDatabase.BeginTransaction();
    Gold(fail,500000);
    fail->Append("UPDATE harness_checked_transaction SET value=20 WHERE id=1");
    fail->Append("INSERT INTO harness_checked_transaction(id,value) VALUES (1,999)");
    Check(!Once(std::move(fail)) && State(1000000,10),"duplicate-key failure rolls back both effects");
    auto success=CharacterDatabase.BeginTransaction();
    Gold(success,500000);
    success->Append("UPDATE harness_checked_transaction SET value=20 WHERE id=1");
    Check(Once(std::move(success)) && State(500000,20),"checked lane usable after rollback");

    auto legacy=CharacterDatabase.BeginTransaction();
    Gold(legacy,750000);
    legacy->Append("UPDATE harness_checked_transaction SET value=30 WHERE id=1");
    Check(CharacterDatabase.AsyncCommitTransaction(std::move(legacy)).m_future.get() &&
        State(750000,30),"ordinary transaction still works on same connection");
    CheckExclusiveIdleBoundary(argv[1]);
    CharacterDatabase.Close(); MySQL::Library_End();
    return failures?1:0;
}
