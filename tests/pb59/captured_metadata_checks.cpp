#include "PB59CapturedMetadata.h"
#include <algorithm>
#include <iostream>
using namespace PB59::Recovery::ReadbackWire;
using T = CompleteReadbackResult<4>;
using C = CompleteReadbackResult<8>;
using P = CompleteReadbackResult<7>;
struct Fixture
{
    T::Rows tables{{"fixture","character_inventory","BASE TABLE","InnoDB"},
        {"fixture","item_instance","BASE TABLE","InnoDB"},{"fixture","character_gifts","BASE TABLE","InnoDB"}};
    C::Rows columns;
    P::Rows keys{{"fixture","character_inventory","PRIMARY","1","0","item",std::nullopt},
        {"fixture","item_instance","PRIMARY","1","0","guid",std::nullopt},
        {"fixture","character_gifts","PRIMARY","1","0","item_guid",std::nullopt}};
    Fixture()
    {
        // Independently specified pinned schema, not generated from expected arrays.
        auto add=[&](char const* table,char const* name,char const* type,char const* full,
            char const* nullable="NO",std::optional<std::string> charset=std::nullopt)
        { columns.push_back({"fixture",table,name,type,full,nullable,"",std::move(charset)}); };
        auto I="character_inventory", N="item_instance", G="character_gifts";
        add(I,"guid","int","int unsigned"); add(I,"bag","int","int unsigned");
        add(I,"slot","tinyint","tinyint unsigned"); add(I,"item","int","int unsigned");
        add(N,"guid","int","int unsigned"); add(N,"itemEntry","int","int unsigned","YES");
        add(N,"owner_guid","int","int unsigned"); add(N,"creatorGuid","int","int unsigned");
        add(N,"giftCreatorGuid","int","int unsigned"); add(N,"count","int","int unsigned");
        add(N,"duration","int","int"); add(N,"charges","tinytext","tinytext","YES","utf8mb4");
        add(N,"flags","int","int unsigned","YES"); add(N,"enchantments","text","text","NO","utf8mb4");
        add(N,"randomPropertyId","smallint","smallint"); add(N,"durability","smallint","smallint unsigned");
        add(N,"playedTime","int","int unsigned"); add(N,"text","text","text","YES","utf8mb4");
        for(auto name:{"guid","item_guid","entry","flags"}) add(G,name,"int","int unsigned");
    }
};
template<std::size_t N> bool Feed(CompleteReadbackResult<N>& capture,
    typename CompleteReadbackResult<N>::Rows const& rows, bool end=true)
{
    for(auto const& row:rows)
    {
        std::array<FetchedCell,N> cells{};
        for(std::size_t i=0;i<N;++i)
            if(row[i]) cells[i]={std::span<char const>(*row[i]),row[i]->size(),false,false};
            else cells[i]={{},0,true,false};
        if(!capture.Observe(FetchStatus::Row,cells))return false;
    }
    return !end || capture.Observe(FetchStatus::End);
}
int main()
{
    unsigned checks=0, failures=0;
    auto check=[&](bool b,char const* label){++checks;if(!b){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    auto run=[&](Fixture const& f,bool want,bool end=true,std::string_view schema="fixture")
    {
        // Deliberately permissive capture limits: bridge must independently
        // enforce the fixed projection limits and counts, even on such input.
        T t(f.tables.size(),100,{1000,1000,1000,1000});
        C c(f.columns.size(),100,{1000,1000,1000,1000,1000,1000,1000,1000});
        P p(f.keys.size(),100,{1000,1000,1000,1000,1000,1000,1000});
        check(Feed(t,f.tables,end)&&Feed(c,f.columns)&&Feed(p,f.keys),"feed fixture");
        check(ValidateCapturedMetadata(schema,t,c,p)==want,"verdict");
        check(!t.Take()&&!c.Take()&&!p.Take(),"captures consumed");
        check(!ValidateCapturedMetadata(schema,t,c,p),"cannot replay");
    };
    Fixture f; run(f,true);run(f,false,true,"other");run(f,false,false);
    std::reverse(f.tables.begin(),f.tables.end());std::reverse(f.columns.begin(),f.columns.end());
    std::reverse(f.keys.begin(),f.keys.end());run(f,true);
    f=Fixture{};
    for(auto& row:f.tables)for(auto& cell:row){auto old=cell;cell.reset();run(f,false);cell=old;}
    for(auto& row:f.columns)for(std::size_t i=0;i<7;++i){auto old=row[i];row[i].reset();run(f,false);row[i]=old;}
    for(auto& row:f.keys)for(std::size_t i=0;i<6;++i){auto old=row[i];row[i].reset();run(f,false);row[i]=old;}
    // Optional fields: present empty differs from SQL NULL.
    f.columns[0][7]="";run(f,false);f=Fixture{};
    f.keys[0][6]="";run(f,false);f=Fixture{};
    f.columns[11][7].reset();run(f,false);f=Fixture{};
    f.columns[0][6]="VIRTUAL GENERATED";run(f,false);f=Fixture{};
    f.tables[0][3]="MyISAM";run(f,false);f=Fixture{};
    f.tables[0][0]=std::string("fixture\0tail",12);run(f,false);f=Fixture{};
    f.columns.push_back(f.columns[0]);run(f,false);f=Fixture{};
    f.columns.pop_back();run(f,false);f=Fixture{};
    f.keys.push_back(f.keys[0]);run(f,false);f=Fixture{};
    f.tables.pop_back();run(f,false);f=Fixture{};
    f.columns[1]=f.columns[0];run(f,false);f=Fixture{};
    // Exercise every fixed byte bound directly, including optional fields.
    auto bounds=[&](auto const& projection,std::size_t mandatory)
    {
        constexpr std::size_t N=std::tuple_size_v<std::decay_t<decltype(projection)>>;
        typename CompleteReadbackResult<N>::OwnedRow row;
        for(std::size_t i=0;i<N;++i)row[i]=std::string(projection[i].bytes,'x');
        check(CapturedMetadataDetail::ValidRow(row,projection,mandatory),"exact byte limits");
        for(std::size_t i=0;i<N;++i){row[i]->push_back('x');check(!CapturedMetadataDetail::ValidRow(row,projection,mandatory),"overflow sentinel");row[i]->pop_back();}
    };
    bounds(MetadataTablesProjection,4);bounds(MetadataColumnsProjection,7);bounds(MetadataPrimaryProjection,6);
    // Earlier Take or fetch failure invalidates the entire batch.
    T t(3,3,{256,64,32,32}); C c(22,22,{256,64,64,32,64,3,128,32});P p(3,3,{256,64,64,10,1,64,10});
    check(Feed(t,f.tables)&&Feed(c,f.columns)&&Feed(p,f.keys),"complete captures");
    check(t.Take().has_value(),"pre-consumed table capture");
    check(!ValidateCapturedMetadata("fixture",t,c,p),"preconsumed refusal");
    check(!c.Take()&&!p.Take(),"other captures consumed on refusal");
    std::cout<<"checks="<<checks<<" failures="<<failures<<'\n';return failures?1:0;
}
