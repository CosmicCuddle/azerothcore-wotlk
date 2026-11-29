// Reuse the pinned same-session C API doubles without duplicating a fixture.
// The retained holder/request below are test doubles, not the native gate.
#define main same_session_regression_main
#include "same_session_readback_checks.cpp"
#undef main
#include "PB59LocalBoundReadback.h"
#include <stdexcept>

namespace {
using PB59::Recovery::InventoryReadbackRows;
struct ReadbackDouble
{
    struct Request
    {
        std::unique_ptr<unsigned> key;
        std::vector<std::uint64_t> keys;
        Request(unsigned id, std::span<std::uint64_t const> source)
            : key(std::make_unique<unsigned>(id)), keys(source.begin(),source.end()) {}
        Request(Request&&) noexcept = default;
        Request(Request const&) = delete;
        unsigned const* Key() const noexcept { return key.get(); }
        std::span<std::uint64_t const> Items() const noexcept { return key ? std::span<std::uint64_t const>(keys) : std::span<std::uint64_t const>{}; }
    };
    enum class Outcome { Refused, Unavailable, Observed };
    struct Observation { Outcome outcome; std::optional<int> comparison; };
};
using Job=BoundSnapshotReadback<ReadbackDouble>;
using O=ReadbackDouble::Outcome;
struct Holder
{
    unsigned expected=7, calls=0;
    bool throws=false, clean=false;
    std::optional<InventoryReadbackRows> observed;
    ReadbackDouble::Observation FinishRetainedReadback(ReadbackDouble::Request request, std::optional<InventoryReadbackRows> const& rows)
    {
        ++calls;
        clean=closes==1 && !active && !bad;
        if(throws) throw std::runtime_error("fictional holder failure");
        if(!request.Key() || *request.Key()!=expected) return {O::Refused,std::nullopt};
        observed=rows;
        return {rows?O::Observed:O::Unavailable,std::nullopt};
    }
};
}
int main()
{
    if(same_session_regression_main()) return 1;
    unsigned checks=0,failures=0;
    auto check=[&](bool ok,char const* msg){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<msg<<'\n';}};
    auto run=[&](bool expected,unsigned n){auto rows=ExecuteLocalDecodedReadback(settings,items);check(bool(rows)==expected,"decode outcome");check(queries==n,"query count");check(closes==1&&!active&&!bad&&frees<=stores,"cleanup");return rows;};
    Reset();auto rows=run(true,13);check(rows&&rows->links.size()==1&&rows->links[0].item==7&&rows->links[0].owner==42,"link decoded");check(rows&&rows->instances.size()==1&&rows->instances[0].entry==123&&rows->instances[0].durability==10&&!rows->instances[0].charges&&rows->instances[0].enchantments.empty()&&!rows->instances[0].text,"instance decoded");check(rows&&rows->gifts.empty(),"empty gifts");
    Reset();data[7][0][13]=std::string("x\0y",3);rows=run(true,13);check(rows&&rows->instances.size()==1&&rows->instances[0].text==std::string("x\0y",3),"embedded NUL preserved");
    Reset();data[7][0][7]="";data[7][0][8].reset();rows=run(true,13);check(rows&&rows->instances.size()==1&&rows->instances[0].charges==""&&!rows->instances[0].flags,"empty and null distinct");
    Reset();data[6].clear();data[7].clear();rows=run(true,13);check(rows&&rows->links.empty()&&rows->instances.empty(),"missing rows preserved");
    Reset();data[6][0][3]="8";data[7][0][0]="8";rows=run(true,13);check(rows&&rows->links.size()==1&&rows->instances.size()==1&&rows->links[0].item==8&&rows->instances[0].guid==8,"unexpected keys preserved for comparator");
    Reset();data[8]={{"7","42","123","0"}};rows=run(true,13);check(rows&&rows->gifts.size()==1&&rows->gifts[0].item==7,"gift decoded");
    // All malformed mandatory fields must invalidate the whole result.
    for(auto table:{6u,7u,8u}){auto width=table==7?14u:4u;for(unsigned col=0;col<width;++col){if(table==7&&(col==1||col==7||col==8||col==13))continue;Reset();if(table==8)data[8]={{"7","42","123","0"}};data[table][0][col].reset();run(false,13);}}
    for(auto const* value:{"01","+1","-1","4294967296"," 1",""}){Reset();data[6][0][3]=value;run(false,13);}
    for(auto const* value:{"256","-1","01"}){Reset();data[6][0][2]=value;run(false,13);}
    for(auto const* value:{"65536","-1","01"}){Reset();data[7][0][11]=value;run(false,13);}
    for(auto const* value:{"32768","-32769","-0"}){Reset();data[7][0][10]=value;run(false,13);}
    for(auto const* value:{"\xc0\x80","\xed\xa0\x80","\xf4\x90\x80\x80","\xe2\x82"}){Reset();data[7][0][13]=value;run(false,13);}
    Reset();data[7][0][13]=std::string(513,'x');run(false,8);
    Reset();data[9][0][3]="MyISAM";run(false,12);
    Reset();data[12][0][1]="foreign@localhost";run(false,13);
    Reset();check(!ExecuteLocalDecodedReadback(settings,{}),"empty plan");check(!inits&&!queries,"empty plan no connect");
    std::array<std::uint64_t,20> excessive{};Reset();check(!ExecuteLocalDecodedReadback(settings,excessive),"too many items");check(!inits&&!queries,"too many no connect");
    // Exercise the actual completion type with a moved test request.
    Reset();Holder h;ReadbackDouble::Request request(7,items);auto job=Job::RunLocal(std::move(request),settings);check(!request.Key()&&closes==1&&queries==13,"request consumed and session closed before delivery");auto moved=std::move(job);check(std::move(job).DeliverTo(h).outcome==O::Refused&&!h.calls,"moved-from refusal");check(std::move(moved).DeliverTo(h).outcome==O::Observed&&h.calls==1&&h.clean&&h.observed&&h.observed->links.size()==1&&h.observed->links[0].item==7,"bound delivery");check(std::move(moved).DeliverTo(h).outcome==O::Refused&&h.calls==1,"no replay");
    Reset();h=Holder{};h.expected=8;auto wrong=Job::RunLocal(ReadbackDouble::Request(7,items),settings);check(std::move(wrong).DeliverTo(h).outcome==O::Refused&&h.calls==1&&!h.observed,"wrong holder refusal");h.expected=7;check(std::move(wrong).DeliverTo(h).outcome==O::Refused&&h.calls==1,"wrong holder cannot retry");
    Reset();h=Holder{};data[7][0][11]="65536";auto invalid=Job::RunLocal(ReadbackDouble::Request(7,items),settings);check(std::move(invalid).DeliverTo(h).outcome==O::Unavailable&&h.calls==1&&!h.observed,"decode failure stays unavailable");check(std::move(invalid).DeliverTo(h).outcome==O::Refused&&h.calls==1,"failed result cannot retry");
    Reset();h=Holder{};h.throws=true;auto thrown=Job::RunLocal(ReadbackDouble::Request(7,items),settings);bool caught=false;try{(void)std::move(thrown).DeliverTo(h);}catch(std::runtime_error const&){caught=true;}check(caught&&h.calls==1,"holder exception");h.throws=false;check(std::move(thrown).DeliverTo(h).outcome==O::Refused&&h.calls==1,"exception consumes request");
    Reset();ReadbackDouble::Request empty(7,items);auto kept=std::move(empty);(void)kept;auto skipped=Job::RunLocal(std::move(empty),settings);h=Holder{};check(!queries&&!inits&&std::move(skipped).DeliverTo(h).outcome==O::Refused&&!h.calls,"invalid capability no query");
    // Different request item forces different SQL. The fixture checks exact
    // SQL and refuses the first unexpected item read rather than accepting it.
    Reset();std::array<std::uint64_t,1> other{0x4000000000000008ULL};h=Holder{};auto altered=Job::RunLocal(ReadbackDouble::Request(7,other),settings);check(bad&&queries==6&&closes==1,"different request keys actually used");check(std::move(altered).DeliverTo(h).outcome==O::Unavailable&&!h.observed,"foreign plan failure unavailable");
    std::cout<<checks-failures<<'/'<<checks<<" local bound readback checks passed\n";return failures?1:0;
}
