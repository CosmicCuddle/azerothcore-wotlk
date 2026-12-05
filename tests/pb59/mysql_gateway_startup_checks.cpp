#include "PB59MySqlGatewayStartup.h"
#include <iostream>

namespace
{
using namespace PB59::Custody;
using namespace PB59::Custody::RecoveryProof;
StartupFence constexpr Fence{{3, 1, {4}}, {5}, 6};

unsigned checks = 0, failures = 0;
void Check(bool passed, char const* expression, int line)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::cerr << "MySQL gateway startup line " << line << ' ' << expression << '\n';
    }
}
#define CHECK(...) Check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct Authority
{
    std::optional<StartupFence> held = Fence;
    GrantIsolation grant = GrantIsolation::Accepted;
    std::optional<ExecutionDisposition> disposition = ExecutionDisposition::AllReconciled;
    bool revokeAtAudit = false;
    unsigned audits = 0, reads = 0;

    std::optional<StartupFence> CurrentStartupFence() noexcept { return held; }

    GrantIsolation CheckReadOnlyGrantAndSchema(MySqlGatewayStartupSettings const& settings) noexcept
    {
        ++audits;
        CHECK(settings.fence == Fence && settings.connectionId == 61);
        if (revokeAtAudit)
            held.reset();
        return grant;
    }

    std::optional<ExecutionDisposition> ReadExecutionDisposition(StartupFence const& fence) noexcept
    {
        ++reads;
        CHECK(held == fence);
        return disposition;
    }
};

struct Fixture
{
    MYSQL mysql;
    Authority authority;
    MySqlGatewayStartupSession<Authority> startup{MySqlCustodyConnection::Connection(&mysql),
        {Fence, 61, "test_custody", mysql.serverUuid, "fixture_writer@localhost", "fixture_write_role"}, authority};

    Fixture()
    {
        mysql.startupReader = true;
        mysql.physicalThread = 11;
    }

    bool Open()
    {
        return startup.CheckGrantIsolation(Fence.scope) == GrantIsolation::Accepted && startup.BeginReadOnlyAttested();
    }
};

template<class Modify>
void Expect(Modify modify, BootStatus status, unsigned queries, unsigned dispositionReads, unsigned rollbacks)
{
    Fixture fixture;
    modify(fixture);
    CHECK(InspectGatewayStartup(fixture.startup, fixture.authority, Fence.scope) == status);
    CHECK(fixture.mysql.commits == 0 && fixture.mysql.starts <= 3);
    CHECK(fixture.mysql.startupReads == queries && fixture.authority.reads == dispositionReads);
    CHECK(fixture.mysql.closes == 1 && fixture.mysql.rollbacks == rollbacks);
}

void StartupOutcomes()
{
    Expect([](auto&) {}, BootStatus::Ready, 3, 1, 1);
    Expect([](auto& f) { f.mysql.startupUnresolved = 1; }, BootStatus::Unresolved, 3, 0, 1);
    Expect([](auto& f) { f.authority.disposition = ExecutionDisposition::PendingOrUnknown; },
        BootStatus::Unresolved, 3, 1, 1);
    Expect([](auto& f) { f.authority.disposition.reset(); }, BootStatus::Unconfirmed, 3, 1, 1);
    Expect([](auto& f) { f.authority.grant = GrantIsolation::Refused; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.authority.revokeAtAudit = true; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.account += 'x'; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.role += 'x'; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.defaultSchema += 'x'; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.serverUuid[0] = '0'; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.thread = 62; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.reconnect = true; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.server_status |= SERVER_STATUS_IN_TRANS; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.performanceSchema = false; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.physicalThread = 0; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.missingReadOnlyFlag = true; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.startupEngines = 3; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.startupStores = 2; }, BootStatus::Unconfirmed, 1, 0, 0);
    Expect([](auto& f) { f.mysql.startupUnresolved = 2; }, BootStatus::Unconfirmed, 3, 0, 0);
    Expect([](auto& f) { f.mysql.rollbackFails = true; }, BootStatus::Unconfirmed, 3, 0, 1);
    Expect([](auto& f) { f.mysql.fault = MYSQL::Fault::ReadMultiple; }, BootStatus::Unconfirmed, 0, 0, 0);
    Expect([](auto& f) { f.mysql.fault = MYSQL::Fault::ReadNull; }, BootStatus::Unconfirmed, 1, 0, 0);
    Expect([](auto& f) { f.mysql.fault = MYSQL::Fault::ReadTruncated; }, BootStatus::Unconfirmed, 1, 0, 0);
}

void ExclusiveSnapshot()
{
    Fixture premature;
    CHECK(!premature.startup.BeginReadOnlyAttested());
    CHECK(!premature.Open());
    CHECK(premature.mysql.closes == 1 && premature.mysql.starts == 0);

    Fixture switched;
    CHECK(switched.startup.CheckGrantIsolation(Fence.scope) == GrantIsolation::Accepted);
    ++switched.mysql.physicalThread;
    CHECK(!switched.startup.BeginReadOnlyAttested());

    Fixture wrongOrder;
    CHECK(wrongOrder.Open());
    CHECK(!wrongOrder.startup.ReadInteger(Statement::HasUnresolvedCustody, {}));
    CHECK(!wrongOrder.startup.AttestedTimeline() && wrongOrder.mysql.startupReads == 0);

    Fixture wrongParameters;
    CHECK(wrongParameters.Open());
    CHECK(wrongParameters.startup.ReadInteger(Statement::CountStores, {}) == 1);
    std::array const invalidParams{Parameter(Fence.scope.installation), Parameter(Fence.scope.realm),
        Parameter(Format), Parameter(RestoreEpoch{12})};
    CHECK(!wrongParameters.startup.ReadInteger(Statement::ReadStore, invalidParams));
    CHECK(wrongParameters.mysql.startupReads == 1);

    Fixture lost;
    CHECK(lost.Open());
    lost.authority.held.reset();
    CHECK(!lost.startup.ReadInteger(Statement::CountStores, {}));
    CHECK(lost.mysql.closes == 1 && lost.mysql.startupReads == 0);

    Fixture changed;
    CHECK(changed.Open());
    CHECK(changed.startup.ReadInteger(Statement::CountStores, {}) == 1);
    std::array const params{Parameter(Fence.scope.installation), Parameter(Fence.scope.realm),
        Parameter(Format), Parameter(Fence.scope.epoch)};
    CHECK(changed.startup.ReadInteger(Statement::ReadStore, params) == 0);
    CHECK(changed.startup.ReadInteger(Statement::HasUnresolvedCustody, {}) == 0);
    ++changed.mysql.physicalThread;
    CHECK(!changed.startup.FinishReadOnly() && changed.mysql.rollbacks == 0 && changed.mysql.closes == 1);
}
}

int main()
{
    StartupOutcomes();
    ExclusiveSnapshot();
    std::cout << "MySQL gateway startup: " << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
