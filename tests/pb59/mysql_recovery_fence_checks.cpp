#include "PB59MySqlRecoveryFence.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;

constexpr ExecutionLease Execution{{{21}, 61, 36}, {37}, {39}};
MySqlRecoveryPrimary const Primary{Execution.timeline, "e2450afe-08dc-4e40-80e8-e5ac8e731ba9"};

unsigned checks = 0, failures = 0;
void Check(bool passing, char const* expression, int line)
{
    ++checks;
    if (!passing)
    {
        ++failures;
        std::cerr << "MySQL recovery fence line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct Fixture
{
    MYSQL worker, observer;
    MySqlCustodyConnection connection{MySqlCustodyConnection::Connection(&worker)};
    MySqlRecoveryFence fence{MySqlCustodyConnection::Connection(&observer), Primary};

    Fixture()
    {
        worker.thread = 61;
        worker.physicalThread = 101;
        observer.thread = 63;
        observer.physicalThread = 103;
        observer.visibleThreads = {{101, 61}, {103, 63}};
    }

    [[nodiscard]] bool Bind() { return fence.Bind(connection, Execution, Primary); }
    [[nodiscard]] bool Confirm() { return fence.ConfirmTerminated(Execution, Primary); }

    void WorkerGone()
    {
        connection.Close();
        observer.visibleThreads = {{103, 63}};
    }
};

template<class Change>
void RejectBind(Change change)
{
    Fixture fixture;
    change(fixture);
    CHECK(!fixture.Bind());
    CHECK(!fixture.connection.Begin(Execution.transaction.connection));
    fixture.WorkerGone();
    CHECK(!fixture.Confirm());
    CHECK(fixture.worker.starts == 0 && fixture.observer.starts == 0);
}

void BindPreconditions()
{
    RejectBind([](Fixture& f) { f.worker.physicalThread = 0; });
    RejectBind([](Fixture& f) { f.observer.physicalThread = 0; });
    RejectBind([](Fixture& f) { f.worker.thread = 62; });
    RejectBind([](Fixture& f) { f.observer.thread = 61; });
    RejectBind([](Fixture& f) { f.worker.reconnect = true; });
    RejectBind([](Fixture& f) { f.observer.reconnect = true; });
    RejectBind([](Fixture& f) { f.worker.server_status |= SERVER_STATUS_IN_TRANS; });
    RejectBind([](Fixture& f) { f.observer.server_status |= SERVER_STATUS_IN_TRANS; });
    RejectBind([](Fixture& f) { f.worker.serverUuid[0] = 'f'; });
    RejectBind([](Fixture& f) { f.observer.serverUuid[0] = 'f'; });
    RejectBind([](Fixture& f) { f.observer.visibleThreads.erase(f.observer.visibleThreads.begin()); });
    RejectBind([](Fixture& f) { ++f.observer.visibleThreads.front().thread; });
    RejectBind([](Fixture& f) { f.observer.visibleThreads.front().foreground = false; });
    RejectBind([](Fixture& f) { f.observer.visibleThreads.push_back({102, 61}); });
}

template<class Change>
void RejectClosure(Change change)
{
    Fixture fixture;
    CHECK(fixture.Bind());
    fixture.WorkerGone();
    change(fixture.observer);
    CHECK(!fixture.Confirm());
    CHECK(fixture.worker.commits == 0 && fixture.observer.commits == 0);
}

void FenceContinuity()
{
    Fixture fixture;
    CHECK(!fixture.Confirm());
    CHECK(fixture.Bind());
    CHECK(!fixture.Bind());
    CHECK(fixture.connection.Begin(Execution.transaction.connection));
    CHECK(!fixture.Confirm());
    CHECK(fixture.connection.Commit());
    CHECK(fixture.worker.closes == 1);
    CHECK(!fixture.Confirm()); // Local close can precede server cleanup.
    fixture.observer.visibleThreads = {{103, 63}};
    CHECK(fixture.Confirm());
    CHECK(fixture.observer.starts == 0 && fixture.observer.commits == 0);

    auto execution = Execution;
    ++execution.transaction.serial;
    CHECK(!fixture.fence.ConfirmTerminated(execution, Primary));
    execution = Execution;
    ++execution.executor[0];
    CHECK(!fixture.fence.ConfirmTerminated(execution, Primary));
    auto primary = Primary;
    ++primary.timeline[0];
    CHECK(!fixture.fence.ConfirmTerminated(Execution, primary));
    primary = Primary;
    primary.serverUuid[0] = 'f';
    CHECK(!fixture.fence.ConfirmTerminated(Execution, primary));
    CHECK(fixture.Confirm());

    RejectClosure([](MYSQL& db) { db.performanceSchema = false; });
    RejectClosure([](MYSQL& db) { db.visibleThreads.clear(); });
    RejectClosure([](MYSQL& db) { db.visibleThreads.front().foreground = false; });
    RejectClosure([](MYSQL& db) { db.visibleThreads.push_back({104, 61}); });
    RejectClosure([](MYSQL& db) { db.visibleThreads.push_back({101, 64}); });
    RejectClosure([](MYSQL& db) { db.serverUuid[0] = 'f'; });
    RejectClosure([](MYSQL& db) { ++db.physicalThread; });
    RejectClosure([](MYSQL& db) { ++db.thread; });
    RejectClosure([](MYSQL& db) { db.reconnect = true; });
    RejectClosure([](MYSQL& db) { db.fault = MYSQL::Fault::ReadMultiple; });
    RejectClosure([](MYSQL& db) { db.warnings = 1; });

    Fixture observerLost;
    CHECK(observerLost.Bind());
    observerLost.WorkerGone();
    observerLost.observer.visibleThreads.clear();
    CHECK(!observerLost.Confirm());
    CHECK(observerLost.observer.closes == 1);
    observerLost.observer.visibleThreads = {{103, 63}};
    CHECK(!observerLost.Confirm());
}

void WorkerContinuity()
{
    Fixture beginMismatch;
    CHECK(beginMismatch.Bind());
    ++beginMismatch.worker.physicalThread;
    CHECK(!beginMismatch.connection.Begin(Execution.transaction.connection));
    CHECK(beginMismatch.worker.starts == 0 && beginMismatch.worker.closes == 1);

    Fixture commitMismatch;
    CHECK(commitMismatch.Bind());
    CHECK(commitMismatch.connection.Begin(Execution.transaction.connection));
    ++commitMismatch.worker.physicalThread;
    CHECK(!commitMismatch.connection.Commit());
    CHECK(commitMismatch.worker.commits == 0 && commitMismatch.worker.closes == 1);

    Fixture uninstrumented;
    CHECK(uninstrumented.Bind());
    CHECK(uninstrumented.connection.Begin(Execution.transaction.connection));
    uninstrumented.worker.physicalThread = 0;
    CHECK(!uninstrumented.connection.Commit());
    CHECK(uninstrumented.worker.commits == 0);
}

void TerminalObservation()
{
    Fixture fixture;
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary));
    CHECK(fixture.Bind());
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary));
    fixture.WorkerGone();
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary, fixture.observer.thread));

    auto const expected = PhysicalRecoveryIdentity{Execution, Primary, 101, 63, 103};
    auto const observed = fixture.fence.ObserveTermination(Execution, Primary);
    CHECK(observed == expected && observed->Valid());

    fixture.observer.visibleThreads.push_back({104, 61});
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary));
    fixture.observer.visibleThreads = {{103, 63}};
    fixture.observer.fault = MYSQL::Fault::ReadNull;
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary));
    fixture.observer.fault = MYSQL::Fault::None;
    CHECK(!fixture.fence.ObserveTermination(Execution, Primary));
    CHECK(fixture.observer.closes == 1);

    Fixture replacement;
    replacement.WorkerGone();
    CHECK(!replacement.fence.ObserveTermination(Execution, Primary));
}

void RestartWorkerContinuity()
{
    Fixture stable;
    CHECK(stable.connection.BeginRestartRecovery(Execution.transaction.connection));
    CHECK(stable.connection.Commit());
    CHECK(stable.worker.commits == 1 && stable.worker.closes == 1);

    Fixture missingThread;
    missingThread.worker.performanceSchema = false;
    CHECK(!missingThread.connection.BeginRestartRecovery(Execution.transaction.connection));
    CHECK(missingThread.worker.starts == 0 && missingThread.worker.closes == 1);

    Fixture changedAtBegin;
    changedAtBegin.worker.physicalThreadOnBegin = 104;
    CHECK(!changedAtBegin.connection.BeginRestartRecovery(Execution.transaction.connection));
    CHECK(changedAtBegin.worker.starts == 2 && changedAtBegin.worker.commits == 0 && changedAtBegin.worker.closes == 1);

    Fixture changedBeforeMutation;
    CHECK(changedBeforeMutation.connection.BeginRestartRecovery(Execution.transaction.connection));
    ++changedBeforeMutation.worker.physicalThread;
    CHECK(!changedBeforeMutation.connection.ExecuteMutation("DELETE FROM fixture_custody WHERE root = 19", {}));
    CHECK(changedBeforeMutation.worker.inserts.empty() && !changedBeforeMutation.connection.Current());
    CHECK(!changedBeforeMutation.connection.Commit() && changedBeforeMutation.worker.commits == 0);

    Fixture changedBeforeCommit;
    CHECK(changedBeforeCommit.connection.BeginRestartRecovery(Execution.transaction.connection));
    ++changedBeforeCommit.worker.physicalThread;
    CHECK(!changedBeforeCommit.connection.Commit());
    CHECK(changedBeforeCommit.worker.commits == 0 && changedBeforeCommit.worker.closes == 1);

    Fixture changedAfterCommit;
    CHECK(changedAfterCommit.connection.BeginRestartRecovery(Execution.transaction.connection));
    changedAfterCommit.worker.physicalThreadOnCommit = 104;
    CHECK(!changedAfterCommit.connection.Commit());
    CHECK(changedAfterCommit.worker.commits == 1 && changedAfterCommit.worker.closes == 1);
}
}

int main()
{
    BindPreconditions();
    FenceContinuity();
    WorkerContinuity();
    TerminalObservation();
    RestartWorkerContinuity();
    std::cout << "MySQL recovery fence: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
