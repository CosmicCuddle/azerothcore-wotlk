#include "PB59RestartCustody.h"
#include <iostream>
#include <latch>
#include <thread>
#include <vector>

using namespace PB59::Recovery;
using Prewrite = PrewriteCustodyAssessment;
using Startup = RestartCustodyAssessment;
using Ack = RestartMarkerStatus;
using Scan = RestartScanStatus;

int main()
{
    unsigned checks = 0;
#define CHECK(value) do { \
    ++checks; \
    if (!(value)) \
    { \
        std::cerr << "restart custody line " << __LINE__ << '\n'; \
        return 1; \
    } \
} while (false)

    RestartStoreScope const scope{581, 1};
    RestartCustodyMarker const marker{
        RestartCustodyMarker::Version, scope, {7, 11}, {19, 31, 41, 61}, {47, 67},
        {17, 59, {19, 31, 41, 71}}, 2, {0x4000000000010071, 0x4000000000010072}};
    auto scan = [&](Scan status, std::span<RestartCustodyMarker const> rows)
    {
        return AssessRestartCustody(scope, status, RestartCustodyMarker::Version, scope, rows);
    };

    CHECK(marker.Valid());
    CHECK(scan(Scan::Unavailable, {}) == Startup::HoldUnconfirmed);
    CHECK(scan(Scan::Incomplete, {}) == Startup::HoldUnconfirmed);
    CHECK(scan(static_cast<Scan>(99), {}) == Startup::HoldUnconfirmed);
    CHECK(scan(Scan::Complete, {}) == Startup::EmptyForReview);
    CHECK(AssessRestartCustody(scope, Scan::Complete, 0, scope, {}) == Startup::HoldInvalid);
    CHECK(AssessRestartCustody(scope, Scan::Complete, 2, scope, {}) == Startup::HoldInvalid);
    CHECK(AssessRestartCustody(scope, Scan::Complete, 1, {582, 1}, {}) == Startup::HoldInvalid);
    CHECK(AssessRestartCustody({}, Scan::Complete, 1, {}, {}) == Startup::HoldInvalid);
    CHECK(scan(Scan::Complete, std::span(&marker, 1)) == Startup::HoldUnresolved);
    CHECK(scan(Scan::Incomplete, std::span(&marker, 1)) == Startup::HoldUnconfirmed);

    for (auto status : {Ack::Unavailable, Ack::Refused, Ack::Ambiguous})
    {
        RestartPrewriteAttempt attempt(marker);
        CHECK(attempt.Observe(status, &marker) == Prewrite::HoldUnconfirmed);
        CHECK(attempt.Observe(Ack::InsertedDurably, &marker) == Prewrite::HoldConsumed);
    }
    {
        RestartPrewriteAttempt attempt(marker);
        CHECK(attempt.Observe(Ack::InsertedDurably) == Prewrite::HoldInvalid);
        CHECK(attempt.Observe(Ack::InsertedDurably, &marker) == Prewrite::HoldConsumed);
    }
    {
        RestartPrewriteAttempt attempt(marker);
        CHECK(attempt.Observe(Ack::AlreadyPresent, &marker) == Prewrite::HoldExisting);
        CHECK(attempt.Observe(Ack::InsertedDurably, &marker) == Prewrite::HoldConsumed);
    }
    {
        RestartPrewriteAttempt attempt(marker);
        CHECK(attempt.Observe(Ack::InsertedDurably, &marker) == Prewrite::NewMarkerForReview);
        CHECK(attempt.Observe(Ack::InsertedDurably, &marker) == Prewrite::HoldConsumed);
        CHECK(scan(Scan::Complete, std::span(&marker, 1)) == Startup::HoldUnresolved);
    }
    {
        auto changed = marker;
        ++changed.attempt.generation;
        RestartPrewriteAttempt newProcess(changed);
        CHECK(newProcess.Observe(Ack::InsertedDurably, &marker) == Prewrite::HoldInvalid);
        CHECK(scan(Scan::Complete, std::span(&marker, 1)) == Startup::HoldUnresolved);
    }

    for (auto edit : {
             +[](RestartCustodyMarker& a) { ++a.scope.realm; },
             +[](RestartCustodyMarker& a) { ++a.attempt.ordinal; },
             +[](RestartCustodyMarker& a) { ++a.operation.ticket; },
             +[](RestartCustodyMarker& a) { ++a.stamp.session; },
             +[](RestartCustodyMarker& a) { ++a.stamp.revision; },
             +[](RestartCustodyMarker& a) { ++a.receipt.slot; },
             +[](RestartCustodyMarker& a) { ++a.receipt.serial; },
             +[](RestartCustodyMarker& a) { ++a.receipt.identity.sequence; },
             +[](RestartCustodyMarker& a) { std::swap(a.items[0], a.items[1]); }})
    {
        auto changed = marker;
        edit(changed);
        RestartPrewriteAttempt attempt(marker);
        CHECK(attempt.Observe(Ack::InsertedDurably, &changed) == Prewrite::HoldInvalid);
    }
    for (auto edit : {
             +[](RestartCustodyMarker& a) { a.format = 99; },
             +[](RestartCustodyMarker& a) { a.attempt.generation = 0; },
             +[](RestartCustodyMarker& a) { a.attempt.ordinal = 0; },
             +[](RestartCustodyMarker& a) { a.operation.ticket = 0; },
             +[](RestartCustodyMarker& a) { a.stamp.revision = 0; },
             +[](RestartCustodyMarker& a) { a.receipt.slot = RestartCustodyMarker::Capacity; },
             +[](RestartCustodyMarker& a) { a.receipt.serial = 0; },
             +[](RestartCustodyMarker& a) { ++a.receipt.identity.guid; },
             +[](RestartCustodyMarker& a) { ++a.receipt.identity.player; },
             +[](RestartCustodyMarker& a) { ++a.receipt.identity.session; },
             +[](RestartCustodyMarker& a) { a.itemCount = 0; },
             +[](RestartCustodyMarker& a) { a.itemCount = PB59::SaveEvidence::Limit + 1; },
             +[](RestartCustodyMarker& a) { a.items[0] = 0; },
             +[](RestartCustodyMarker& a) { a.items[1] = a.items[0]; },
             +[](RestartCustodyMarker& a) { a.items[2] = 17; }})
    {
        auto invalid = marker;
        edit(invalid);
        CHECK(!invalid.Valid());
        RestartPrewriteAttempt attempt(invalid);
        CHECK(attempt.Observe(Ack::InsertedDurably, &invalid) == Prewrite::HoldInvalid);
        CHECK(scan(Scan::Complete, std::span(&invalid, 1)) == Startup::HoldInvalid);
    }
    {
        std::array rows{marker, marker};
        ++rows[1].operation.owner;
        ++rows[1].receipt.identity.guid;
        CHECK(scan(Scan::Complete, rows) == Startup::HoldInvalid);
        ++rows[1].attempt.ordinal;
        CHECK(scan(Scan::Complete, rows) == Startup::HoldUnresolved);
        rows[1].operation.owner = marker.operation.owner;
        rows[1].receipt.identity.guid = marker.receipt.identity.guid;
        CHECK(scan(Scan::Complete, rows) == Startup::HoldInvalid);
        ++rows[1].scope.realm;
        CHECK(scan(Scan::Complete, std::span(rows).last(1)) == Startup::HoldInvalid);
        std::vector tooMany(RestartCustodyMarker::Capacity + 1, marker);
        CHECK(scan(Scan::Complete, tooMany) == Startup::HoldInvalid);
    }
    {
        RestartPrewriteAttempt attempt(marker);
        std::latch start(1);
        std::array<Prewrite, 2> results{};
        auto receive = [&](Prewrite& out)
        {
            start.wait();
            out = attempt.Observe(Ack::InsertedDurably, &marker);
        };
        std::thread first(receive, std::ref(results[0]));
        std::thread second(receive, std::ref(results[1]));
        start.count_down();
        first.join();
        second.join();
        CHECK(std::ranges::count(results, Prewrite::NewMarkerForReview) == 1);
        CHECK(std::ranges::count(results, Prewrite::HoldConsumed) == 1);
    }
    std::cout << checks << " PB59 restart custody checks PASS\n";
}
