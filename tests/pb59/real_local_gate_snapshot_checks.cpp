// Test-only composition of the exact Core138 local diagnostic, real retained
// gate and value comparator. Simulated C API; no native PlayerStorage caller.
#define main same_session_regression_main
#include "same_session_readback_checks.cpp"
#undef main
#include "PB59LocalBoundReadback.h"
#include "PB59RetainedInventoryReadback.h"
#include "PB59InventoryWriteFence.h"
#include <stdexcept>

namespace {
using namespace PB59::Recovery;
struct TestStamp
{
    uint64 revision=11, generation=12;
    bool operator==(TestStamp const&) const = default;
};
using Readback = RetainedInventoryReadback<8, TestStamp>;
using Store = PB59::CharacterSaveEvidence<8>;
using Job = BoundSnapshotReadback<Readback>;
using O = Readback::Outcome;
using V = InventoryValueOutcome;
template<typename T> PreparedStatementData Param(T value)
{
    PreparedStatementData p;
    p.data = std::move(value);
    return p;
}

struct RealGateHolder
{
    Store store;
    Readback retained;
    Readback::Identity key{{42,8,9,10},{},{}};
    std::optional<Store::Record> record;
    ExpectedInventoryWrites expected;
    unsigned deliveries=0;
    bool cleaned=false;

    explicit RealGateHolder(DatabaseTransactionResult result={DatabaseTransactionStatus::Committed,0})
    {
        auto reserved=store.Reserve({42,8,9,14});
        if(reserved.status!=Store::Admission::Accepted)
            throw std::runtime_error("fixture reserve failed");
        key.ticket=reserved.ticket;
        InventoryWriteValues e;
        e.itemGuid=InventoryComparisonDetail::ItemPrefix | 7;
        e.link={CHAR_REP_INVENTORY_ITEM,{Param(uint64(42)),Param(uint32(0)),Param(uint8(1)),Param(uint32(7))}};
        e.instance={CHAR_UPD_ITEM_INSTANCE,{Param(uint32(123)),Param(uint64(42)),Param(uint32(0)),Param(uint32(0)),
            Param(uint32(1)),Param(uint32(0)),Param(std::string("")),Param(uint32(0)),Param(std::string("")),
            Param(int32(0)),Param(uint32(10)),Param(uint32(0)),Param(std::string("")),Param(uint32(7))}};
        expected.items.push_back(e);
        PB59::SaveEvidence membership;
        membership.AddItem(e.itemGuid);
        if(!store.Seal(key.ticket,membership)||!store.Complete(key.ticket,result))
            throw std::runtime_error("fixture receipt transition failed");
        record=store.Inspect(key.ticket);
        if(!record)
            throw std::runtime_error("fixture receipt missing");
    }
    auto Begin() { return retained.Begin(key,*record,expected); }
    Readback::Observation FinishRetainedReadback(Readback::Request&& request,
        std::optional<InventoryReadbackRows> const& rows)
    {
        ++deliveries;
        cleaned=closes==1&&!active&&!bad;
        return retained.Finish(std::move(request),rows);
    }
};
void MatchingRows()
{
    Reset();
    // The comparator expects non-NULL saved strings, even when empty.
    data[7][0][7]="";
    data[7][0][13]="";
}
}
int main()
{
    using namespace PB59::Recovery;
    if(same_session_regression_main()) return 1;
    unsigned checks=0,failures=0;
    auto check=[&](bool ok,char const* label){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    auto scenario=[&](auto alter,O outcome,std::optional<V> value,unsigned queryCount)
    {
        RealGateHolder h;
        MatchingRows();
        alter();
        auto request=h.Begin();
        check(bool(request),"real gate issues request");
        if(!request)return;
        check(!h.Begin(),"second request refused");
        auto job=Job::RunLocal(std::move(*request),settings);
        check(!request->Key()&&closes==1&&!active&&!bad&&queries==queryCount,"same session and ownership");
        // The gate owns a frozen copy, not the mutable fixture capture.
        h.expected.items[0].instance.parameters[10]=Param(uint32(999));
        auto observation=std::move(job).DeliverTo(h);
        check(observation.outcome==outcome,"observation outcome");
        check(value ? (observation.comparison&&observation.comparison->outcome==*value) : !observation.comparison,
            "real comparator outcome");
        check(h.deliveries==1&&h.cleaned&&!h.Begin(),"retained gate remains one-shot");
        check(std::move(job).DeliverTo(h).outcome==O::Refused&&h.deliveries==1,"delivery replay refused");
        auto receipt=h.store.Inspect(h.key.ticket);
        check(receipt&&receipt->state==Store::State::Terminal,"diagnostic does not acknowledge receipt");
    };
    scenario([]{},O::ComparedValues,V::Match,13);
    scenario([]{data[6][0][0]="43";},O::ComparedValues,V::Mismatch,13);
    scenario([]{data[7][0][11]="9";},O::ComparedValues,V::Mismatch,13);
    scenario([]{data[7][0][7].reset();},O::ComparedValues,V::Mismatch,13);
    scenario([]{data[7].clear();},O::ComparedValues,V::Missing,13);
    scenario([]{data[8]={{"7","42","123","0"}};},O::ComparedValues,V::Unexpected,13);
    scenario([]{data[7][0][11]="65536";},O::ReadbackUnavailable,std::nullopt,13);
    scenario([]{data[9][0][3]="MyISAM";},O::ReadbackUnavailable,std::nullopt,12);
    scenario([]{data[12][0][1]="other@localhost";},O::ReadbackUnavailable,std::nullopt,13);
    {
        RealGateHolder a,b;
        auto ra=a.Begin(),rb=b.Begin();
        check(ra&&rb,"independent real requests");
        if(ra&&rb)
        {
            MatchingRows();
            auto wrong=Job::RunLocal(std::move(*ra),settings);
            check(std::move(wrong).DeliverTo(b).outcome==O::Refused,"foreign gate even with same value identity");
            check(std::move(wrong).DeliverTo(a).outcome==O::Refused&&!a.deliveries,"no retry after foreign delivery");
            MatchingRows();
            auto right=Job::RunLocal(std::move(*rb),settings);
            auto observation=std::move(right).DeliverTo(b);
            check(observation.outcome==O::ComparedValues&&observation.comparison&&observation.comparison->outcome==V::Match,
                "right gate remains usable");
        }
    }
    {
        MatchingRows();
        RealGateHolder h({DatabaseTransactionStatus::Ambiguous,DatabaseTransactionResult::AmbiguousCode});
        check(!h.Begin()&&!queries&&!inits,"ambiguous receipt never issues request");
        h.record->result={DatabaseTransactionStatus::Committed,0};
        check(!h.Begin(),"refusal cannot be rearmed by changed copy");
    }
    {
        MatchingRows();
        RealGateHolder h;
        ++h.key.ticket.serial;
        check(!h.Begin()&&!queries&&!inits,"wrong retained ticket refused before connect");
    }
    {
        MatchingRows();
        PB59::InventoryWriteFence<8> fence;
        auto capture=fence.TryReserveCapture(42);
        check(bool(capture),"capture reserved");
        if(capture)
        {
            auto hold=fence.TryPromoteCapture(*capture,42);
            check(bool(hold),"capture promoted");
            if(hold)
            {
                check(hold->MarkPossiblySubmitted(),"hold marked");
                check(hold->Settle({DatabaseTransactionStatus::Committed,0})==
                    PB59::InventoryWriteFence<8>::RecoverySettlement::NeedsVerification,"commit retains hold");
                RealGateHolder h;
                auto request=h.Begin();
                check(bool(request),"held request issued");
                if(request)
                {
                    auto job=Job::RunLocal(std::move(*request),settings);
                    auto observation=std::move(job).DeliverTo(h);
                    check(observation.outcome==O::ComparedValues&&observation.comparison&&observation.comparison->outcome==V::Match,
                        "matching values are diagnostic");
                    check(!fence.TryTrackWrite(42)&&!fence.TryReserveCapture(42),"matching comparison cannot release hold");
                }
            }
        }
        check(!fence.TryTrackWrite(42),"submitted hold remains blocked after diagnostic owner scope");
    }
    std::cout<<checks-failures<<'/'<<checks<<" real local gate checks passed\n";
    return failures?1:0;
}
