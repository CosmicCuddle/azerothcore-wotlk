#include "PB59LocalMetadataCheckedReadback.h"
#include <iostream>
using namespace PB59::Recovery::ReadbackWire;
namespace {
using Cell=std::optional<std::string>;
using Row=std::vector<Cell>;
MYSQL conn{}; MYSQL_RES result{};
std::array<char*,14> pointers{};
std::array<unsigned long,14> lengths{};
std::array<std::vector<Row>,13> data;
std::array<std::string,13> sql;
std::array<unsigned,13> widths{};
std::array<std::array<MYSQL_FIELD,14>,13> projections{};
std::string socket="/fictional/db.sock",user="fixture",password="fictional-secret",schema="fixture_db";
LocalReadbackSettings settings{socket,user,password,schema,"fixture@localhost","fixture@localhost",5};
constexpr std::array<std::uint64_t,1> items{0x4000000000000007ULL};
unsigned queries,stores,frees,closes,inits,connects,pos,error,warnings;
unsigned long thread;
bool active,bad,more,tx;
int stage, fault;
enum Fault { None, QueryError, ThreadChange, Warning, ExtraResult, BadCommandRows, BadCommandFields, NullResult, FetchError, FreeThread };
template<class Projection> void Define(unsigned i,Projection const& p)
{
    widths[i]=p.size();
    for(unsigned j=0;j<p.size();++j){auto& f=projections[i][j];f={};f.name=const_cast<char*>(p[j].name.data());f.name_length=p[j].name.size();f.charsetnr=63;f.type=MYSQL_TYPE_VAR_STRING;}
}
void Reset(int s=-1,int f=None)
{
    queries=stores=frees=closes=inits=connects=pos=error=warnings=0;thread=77;active=bad=more=tx=false;stage=s;fault=f;data={};widths={};projections={};
    auto m=BuildMetadataQueryPlan();auto p=BuildReadbackQueryPlan(items);
    sql={std::string(SessionIdentityDetail::IdentitySQL),m.tables,m.columns,m.primary,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ","START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY",p->links,p->instances,p->gifts,m.tables,m.columns,m.primary,std::string(SessionIdentityDetail::IdentitySQL)};
    for(auto i:{0u,12u}){Define(i,SessionIdentityDetail::IdentityProjection);data[i]={{schema,"fixture@localhost","fixture@localhost","77"}};}
    for(auto i:{1u,9u}){
        Define(i,MetadataTablesProjection);Define(i+1,MetadataColumnsProjection);Define(i+2,MetadataPrimaryProjection);
        for(auto const& t:SchemaContractDetail::Expected){data[i].push_back({schema,std::string(t.name),"BASE TABLE","InnoDB"});for(auto const& c:t.columns)data[i+1].push_back({schema,std::string(t.name),std::string(c.name),std::string(c.type),std::string(c.type)+(c.isUnsigned?" unsigned":""),c.nullable?"YES":"NO","",c.charset.empty()?std::nullopt:Cell(std::string(c.charset))});data[i+2].push_back({schema,std::string(t.name),"PRIMARY","1","0",std::string(t.primary),std::nullopt});}
    }
    Define(6,LinkProjection);Define(7,InstanceProjection);Define(8,GiftProjection);
    data[6]={{"42","0","1","7"}};
    data[7]={{"7","123","42","0","0","1","0",std::nullopt,"0","","0","10","0",std::nullopt}};
}
bool Hit(int f){return queries&&static_cast<int>(queries-1)==stage&&fault==f;}
void Conn(MYSQL* c){if(c!=&conn||closes)bad=true;}
void Res(MYSQL_RES* r){if(r!=&result||!active||closes)bad=true;}
}
extern "C" {
MYSQL* STDCALL mysql_init(MYSQL* c){if(c)bad=true;++inits;return &conn;}
int STDCALL mysql_options(MYSQL* c,enum mysql_option,void const*){Conn(c);return 0;}
MYSQL* STDCALL mysql_real_connect(MYSQL* c,char const*,char const*,char const*,char const*,unsigned int,char const*,unsigned long){Conn(c);++connects;return c;}
unsigned long STDCALL mysql_thread_id(MYSQL* c){Conn(c);return thread;}
unsigned int STDCALL mysql_errno(MYSQL* c){Conn(c);return error;}
unsigned int STDCALL mysql_warning_count(MYSQL* c){Conn(c);return warnings;}
using More=decltype(mysql_more_results(static_cast<MYSQL*>(nullptr)));
More STDCALL mysql_more_results(MYSQL* c){Conn(c);return more;}
int STDCALL mysql_real_query(MYSQL* c,char const* s,unsigned long len){Conn(c);if(active||queries>=sql.size()||std::string_view(s,len)!=sql[queries]){bad=true;return 1;}++queries;pos=0;if(Hit(ThreadChange))++thread;if(Hit(Warning))++warnings;if(Hit(ExtraResult))more=true;if(Hit(QueryError))return 1;if(queries==6)tx=true;if(queries>=7&&!tx)bad=true;return 0;}
MYSQL_RES* STDCALL mysql_store_result(MYSQL* c){Conn(c);++stores;if(active||!widths[queries-1])bad=true;if(Hit(NullResult))return nullptr;active=true;return &result;}
unsigned int STDCALL mysql_field_count(MYSQL* c){Conn(c);return widths[queries-1]+(Hit(BadCommandFields)?1:0);}
my_ulonglong STDCALL mysql_affected_rows(MYSQL* c){Conn(c);return Hit(BadCommandRows)?1:0;}
unsigned int STDCALL mysql_num_fields(MYSQL_RES* r){Res(r);return widths[queries-1];}
my_ulonglong STDCALL mysql_num_rows(MYSQL_RES* r){Res(r);return data[queries-1].size();}
MYSQL_FIELD* STDCALL mysql_fetch_fields(MYSQL_RES* r){Res(r);return projections[queries-1].data();}
MYSQL_ROW STDCALL mysql_fetch_row(MYSQL_RES* r){Res(r);if(Hit(FetchError)){error=1;return nullptr;}auto& rows=data[queries-1];if(pos>=rows.size())return nullptr;auto& row=rows[pos++];for(unsigned i=0;i<widths[queries-1];++i){pointers[i]=row[i]?row[i]->data():nullptr;lengths[i]=row[i]?row[i]->size():0;}return pointers.data();}
unsigned long* STDCALL mysql_fetch_lengths(MYSQL_RES* r){Res(r);return lengths.data();}
void STDCALL mysql_free_result(MYSQL_RES* r){Res(r);active=false;++frees;if(Hit(FreeThread))++thread;}
void STDCALL mysql_close(MYSQL* c){Conn(c);if(active)bad=true;++closes;}
}
int main(){unsigned checks=0,failures=0;auto check=[&](bool ok,char const* label){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<label<<" stage="<<stage<<" fault="<<fault<<'\n';}};
    auto run=[&](bool expected,unsigned n){auto rows=ExecuteLocalMetadataCheckedReadback(settings,items);check(bool(rows)==expected,"result");check(queries==n,"query count");check(inits==1&&connects==1&&closes==1&&!active&&!bad&&frees<=stores,"single connection and cleanup");if(rows){check(rows->links.size()==1&&rows->links[0][3]=="7","link retained");check(rows->instances.size()==1&&!rows->instances[0][7],"instance NULL retained");check(rows->gifts.empty(),"empty gifts retained");}};
    Reset();run(true,13);check(stores==11&&frees==11,"all result owners freed");
    Reset();check(!ExecuteLocalMetadataCheckedReadback(settings,{}),"invalid item plan refused");check(!inits&&!queries,"before connection");
    for(int i=0;i<13;++i){for(int f:{QueryError,ThreadChange,Warning,ExtraResult}){Reset(i,f);run(false,i+1);}if(i==4||i==5){for(int f:{BadCommandRows,BadCommandFields}){Reset(i,f);run(false,i+1);}}else{for(int f:{NullResult,FetchError,FreeThread}){Reset(i,f);run(false,i+1);}}}
    Reset();data[1][0][3]="MyISAM";run(false,4);
    Reset();data[9][0][3]="MyISAM";run(false,12);
    Reset();data[12][0][1]="other@localhost";run(false,13);
    Reset();data[6].push_back(data[6][0]);run(false,7);
    Reset();data[7][0][13]=std::string(513,'x');run(false,8);
    Reset();data[9][0][0]="different_schema";run(false,12);
    std::cout<<checks-failures<<'/'<<checks<<" same-session checks passed\n";return failures?1:0;}
