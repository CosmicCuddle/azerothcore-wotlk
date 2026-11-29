#include "PB59ExecuteMetadataQueries.h"
#include <iostream>
#include <vector>
using namespace PB59::Recovery::ReadbackWire;
namespace {
using Cell=std::optional<std::string>;
using Row=std::vector<Cell>;
MYSQL conn{};
MYSQL_RES res{};
std::array<std::vector<Row>,3> data;
std::array<MYSQL_FIELD,8> fields{};
std::array<char*,8> pointers{};
std::array<unsigned long,8> lengths{};
unsigned queries,stores,frees,closes,pos,width,error,warnings;
unsigned long thread;
bool more,active,orderBad;
int target, fault;
MetadataQueryPlan plan;
// Faults injected at each of the three actual C API query/capture stages.
enum Fault { None,Query,QueryThread,StoreNull,StoreThread,WrongWidth,WrongAlias,WrongCharset,
    OverflowRows,OverflowBytes,ShortRows,ExtraRows,FetchError,EofWarning,FreeThread,FreeWarning,MoreResults,MissingCell };
void Reset(int stage=-1,int what=None)
{
    queries=stores=frees=closes=pos=width=error=warnings=0;thread=77;
    more=active=orderBad=false; target=stage;fault=what;plan=BuildMetadataQueryPlan();
    data={};
    auto I="character_inventory",N="item_instance",G="character_gifts";
    for(auto table:{I,N,G})data[0].push_back({"fixture",table,"BASE TABLE","InnoDB"});
    auto add=[&](char const* table,char const* name,char const* type,char const* full,
        char const* nullable="NO",Cell charset=std::nullopt){data[1].push_back({"fixture",table,name,type,full,nullable,"",charset});};
    add(I,"guid","int","int unsigned");add(I,"bag","int","int unsigned");add(I,"slot","tinyint","tinyint unsigned");add(I,"item","int","int unsigned");
    add(N,"guid","int","int unsigned");add(N,"itemEntry","int","int unsigned","YES");add(N,"owner_guid","int","int unsigned");
    add(N,"creatorGuid","int","int unsigned");add(N,"giftCreatorGuid","int","int unsigned");add(N,"count","int","int unsigned");
    add(N,"duration","int","int");add(N,"charges","tinytext","tinytext","YES","utf8mb4");add(N,"flags","int","int unsigned","YES");
    add(N,"enchantments","text","text","NO","utf8mb4");add(N,"randomPropertyId","smallint","smallint");
    add(N,"durability","smallint","smallint unsigned");add(N,"playedTime","int","int unsigned");add(N,"text","text","text","YES","utf8mb4");
    for(auto name:{"guid","item_guid","entry","flags"})add(G,name,"int","int unsigned");
    data[2]={{"fixture",I,"PRIMARY","1","0","item",std::nullopt},{"fixture",N,"PRIMARY","1","0","guid",std::nullopt},{"fixture",G,"PRIMARY","1","0","item_guid",std::nullopt}};
    if(stage>=0&&what==OverflowBytes)data[stage][0][0]=std::string(257,'x');
    if(stage>=0&&what==MissingCell)data[stage][0][0].reset();
}
bool hit(int f){return queries>0 && static_cast<int>(queries-1)==target && fault==f;}
void CheckConn(MYSQL* c){if(c!=&conn||closes)orderBad=true;}
void CheckRes(MYSQL_RES* r){if(r!=&res||!active||closes)orderBad=true;}
template<std::size_t N>void Fields(std::array<MetadataProjection,N> const& p){width=N;fields={};for(unsigned i=0;i<N;++i){fields[i].name=const_cast<char*>(p[i].name.data());fields[i].name_length=p[i].name.size();fields[i].charsetnr=63;fields[i].type=MYSQL_TYPE_VAR_STRING;}}
}
extern "C" {
unsigned long STDCALL mysql_thread_id(MYSQL* c){CheckConn(c);return thread;}
unsigned int STDCALL mysql_errno(MYSQL* c){CheckConn(c);return error;}
unsigned int STDCALL mysql_warning_count(MYSQL* c){CheckConn(c);return warnings;}
using More=decltype(mysql_more_results(static_cast<MYSQL*>(nullptr)));
More STDCALL mysql_more_results(MYSQL* c){CheckConn(c);return more;}
int STDCALL mysql_real_query(MYSQL* c,char const* sql,unsigned long len){CheckConn(c);if(active||queries>=3){orderBad=true;return 1;}std::array expected{plan.tables,plan.columns,plan.primary};if(std::string_view(sql,len)!=expected[queries])orderBad=true;++queries;pos=0;if(hit(QueryThread))++thread;if(hit(MoreResults))more=true;return hit(Query)?1:0;}
MYSQL_RES* STDCALL mysql_store_result(MYSQL* c){CheckConn(c);++stores;if(active)orderBad=true;if(hit(StoreNull))return nullptr;active=true;if(queries==1)Fields(MetadataTablesProjection);else if(queries==2)Fields(MetadataColumnsProjection);else Fields(MetadataPrimaryProjection);if(hit(StoreThread))++thread;if(hit(WrongAlias))fields[0].name=const_cast<char*>("WRONG_SCHEMA");if(hit(WrongCharset))fields[0].charsetnr=45;return &res;}
unsigned int STDCALL mysql_field_count(MYSQL* c){CheckConn(c);return width;}
unsigned int STDCALL mysql_num_fields(MYSQL_RES* r){CheckRes(r);return width+(hit(WrongWidth)?1:0);}
my_ulonglong STDCALL mysql_num_rows(MYSQL_RES* r){CheckRes(r);return data[queries-1].size()+(hit(OverflowRows)?1:0);}
MYSQL_FIELD* STDCALL mysql_fetch_fields(MYSQL_RES* r){CheckRes(r);return fields.data();}
MYSQL_ROW STDCALL mysql_fetch_row(MYSQL_RES* r){CheckRes(r);auto& rows=data[queries-1];if(hit(FetchError)&&pos==1){error=1;return nullptr;}if((hit(ShortRows)&&pos+1==rows.size())||pos>=rows.size()){if(hit(ExtraRows)&&pos++==rows.size())return pointers.data();if(hit(EofWarning))++warnings;return nullptr;}auto& row=rows[pos++];for(unsigned i=0;i<width;++i){pointers[i]=row[i]?row[i]->data():nullptr;lengths[i]=row[i]?row[i]->size():0;}return pointers.data();}
unsigned long* STDCALL mysql_fetch_lengths(MYSQL_RES* r){CheckRes(r);return lengths.data();}
void STDCALL mysql_free_result(MYSQL_RES* r){CheckRes(r);active=false;++frees;if(hit(FreeThread))++thread;if(hit(FreeWarning))++warnings;}
void STDCALL mysql_close(MYSQL* c){CheckConn(c);if(active)orderBad=true;++closes;}
}
int main(){unsigned checks=0,failures=0;auto check=[&](bool b,char const* msg){++checks;if(!b){++failures;std::cerr<<"FAIL "<<msg<<" stage="<<target<<" fault="<<fault<<'\n';}};
    auto run=[&](std::string_view schema="fixture",unsigned long id=77){OwnedReadbackConnection owned(&conn);bool observed=false;bool v=InspectDedicatedReadbackMetadata(std::move(owned),id,schema) ? (observed=closes==1,true) : false;check(!owned&&closes==1&&!active&&!orderBad&&(!v||observed),"ownership and cleanup");return v;};
    Reset();check(run(),"valid metadata");check(queries==3&&stores==3&&frees==3,"all three queries");
    Reset();check(!run("other"),"wrong schema");check(queries==3&&frees==3,"wrong schema cleaned");
    Reset();check(!run(""),"empty schema");check(queries==0,"no empty schema query");
    Reset();check(!run("fixture",0),"zero thread");check(queries==0,"no zero thread query");
    Reset();check(!run("fixture",78),"wrong thread");check(queries==0,"no wrong thread query");
    Reset();error=1;check(!run(),"existing error");check(queries==0,"no existing error query");
    Reset();check(!InspectDedicatedReadbackMetadata({},77,"fixture"),"null connection");check(closes==0&&queries==0,"no null close");
    for(int stage=0;stage<3;++stage)for(int f=Query;f<=MissingCell;++f){Reset(stage,f);check(!run(),"fault refused");unsigned expectedQueries=f==MissingCell?3:stage+1;check(queries==expectedQueries,"stop after capture failure");check(stores==(f==MissingCell?3u:static_cast<unsigned>(stage+(f==Query||f==QueryThread||f==MoreResults?0:1))),"no store after query refusal");check(frees==stores-(f==StoreNull?1:0),"every acquired result freed");}
    Reset();data[0][0][3]="MyISAM";check(!run(),"real validator engine rejection");
    Reset();data[1][0][7]="";check(!run(),"null vs empty rejection");
    Reset();data[2][0][6]="1";check(!run(),"prefix key rejection");
    std::cout<<checks-failures<<'/'<<checks<<" metadata execution checks passed\n";return failures?1:0;}
