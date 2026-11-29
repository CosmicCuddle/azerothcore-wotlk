#include "PB59ReadbackSessionIdentity.h"
#include <iostream>
#include <vector>
using namespace PB59::Recovery::ReadbackWire;
namespace {
MYSQL conn{};
MYSQL_RES res{};
std::array<MYSQL_FIELD,8> fields{};
std::array<std::optional<std::string>,4> cells;
std::array<char*,8> pointers{};
std::array<unsigned long,8> lengths{};
using Row=std::vector<std::optional<std::string>>;
std::array<std::vector<Row>,3> metadata;
unsigned width;
std::string socket="/fictional/db.sock", user="fixture", password="fictional-secret", schema="fixture_db";
std::string effective="fixture@localhost", login="fixture@localhost";
LocalReadbackSettings settings{socket,user,password,schema,effective,login,5};
unsigned inits,options,connects,queries,stores,frees,closes,pos,error,warnings;
unsigned long thread;
int failOption;
bool initFail,connectFail,identityQueryFail,metadataQueryFail,active,orderBad,more,freeChangesThread;
unsigned long long rowCount;
template<std::size_t N>void Fields(std::array<MetadataProjection,N> const& projection)
{
    width=N;fields={};
    for(unsigned i=0;i<N;++i){auto p=projection[i];fields[i].name=const_cast<char*>(p.name.data());fields[i].name_length=p.name.size();fields[i].charsetnr=63;fields[i].type=MYSQL_TYPE_VAR_STRING;}
}
void Reset()
{
    inits=options=connects=queries=stores=frees=closes=pos=error=warnings=0;thread=77;
    failOption=-1;initFail=connectFail=identityQueryFail=active=orderBad=more=freeChangesThread=false;
    metadataQueryFail=true;rowCount=1;
    cells={schema,effective,login,"77"};Fields(SessionIdentityDetail::IdentityProjection);
    // Integration fixture only; the earlier independent DDL fixtures test the contract itself.
    metadata={};
    for(auto const& table:SchemaContractDetail::Expected)
    {
        metadata[0].push_back({schema,std::string(table.name),"BASE TABLE","InnoDB"});
        for(auto const& c:table.columns)
            metadata[1].push_back({schema,std::string(table.name),std::string(c.name),std::string(c.type),
                std::string(c.type)+(c.isUnsigned?" unsigned":""),c.nullable?"YES":"NO","",
                c.charset.empty()?std::nullopt:std::optional<std::string>(c.charset)});
        metadata[2].push_back({schema,std::string(table.name),"PRIMARY","1","0",std::string(table.primary),std::nullopt});
    }
}
void CheckConn(MYSQL* c){if(c!=&conn||closes)orderBad=true;}
void CheckRes(MYSQL_RES* r){if(r!=&res||!active||closes)orderBad=true;}
}
extern "C" {
MYSQL* STDCALL mysql_init(MYSQL* c){++inits;if(c)orderBad=true;return initFail?nullptr:&conn;}
int STDCALL mysql_options(MYSQL* c,enum mysql_option opt,void const* arg){CheckConn(c);using B=decltype(mysql_more_results(c));unsigned i=options++;if(!arg){orderBad=true;return 1;}switch(i){case 0:if(opt!=MYSQL_OPT_RECONNECT||*static_cast<B const*>(arg)!=false)orderBad=true;break;case 1:if(opt!=MYSQL_OPT_LOCAL_INFILE||*static_cast<unsigned const*>(arg)!=0)orderBad=true;break;case 2:if(opt!=MYSQL_OPT_PROTOCOL||*static_cast<unsigned const*>(arg)!=MYSQL_PROTOCOL_SOCKET)orderBad=true;break;case 3:case 4:case 5:if(opt!=(i==3?MYSQL_OPT_CONNECT_TIMEOUT:i==4?MYSQL_OPT_READ_TIMEOUT:MYSQL_OPT_WRITE_TIMEOUT)||*static_cast<unsigned const*>(arg)!=5)orderBad=true;break;case 6:if(opt!=MYSQL_SET_CHARSET_NAME||std::string_view(static_cast<char const*>(arg))!="utf8mb4")orderBad=true;break;default:orderBad=true;}return static_cast<int>(i)==failOption?1:0;}
MYSQL* STDCALL mysql_real_connect(MYSQL* c,char const* h,char const* u,char const* p,char const* db,unsigned int port,char const* sock,unsigned long flags){CheckConn(c);++connects;if(options!=7||std::string_view(h)!="localhost"||u!=user||p!=password||db!=schema||port||sock!=socket||flags)orderBad=true;return connectFail?nullptr:c;}
unsigned long STDCALL mysql_thread_id(MYSQL* c){CheckConn(c);return thread;}
unsigned int STDCALL mysql_errno(MYSQL* c){CheckConn(c);return error;}
unsigned int STDCALL mysql_warning_count(MYSQL* c){CheckConn(c);return warnings;}
using More=decltype(mysql_more_results(static_cast<MYSQL*>(nullptr)));
More STDCALL mysql_more_results(MYSQL* c){CheckConn(c);return more;}
int STDCALL mysql_real_query(MYSQL* c,char const* sql,unsigned long len){CheckConn(c);if(active)orderBad=true;++queries;pos=0;if(queries==1){if(std::string_view(sql,len)!=SessionIdentityDetail::IdentitySQL)orderBad=true;return identityQueryFail?1:0;}auto plan=BuildMetadataQueryPlan();std::array expected{plan.tables,plan.columns,plan.primary};if(queries>4||std::string_view(sql,len)!=expected[queries-2]){orderBad=true;return 1;}if(metadataQueryFail)return 1;if(queries==2)Fields(MetadataTablesProjection);else if(queries==3)Fields(MetadataColumnsProjection);else Fields(MetadataPrimaryProjection);return 0;}
MYSQL_RES* STDCALL mysql_store_result(MYSQL* c){CheckConn(c);++stores;active=true;return &res;}
unsigned int STDCALL mysql_field_count(MYSQL* c){CheckConn(c);return width;}
unsigned int STDCALL mysql_num_fields(MYSQL_RES* r){CheckRes(r);return width;}
my_ulonglong STDCALL mysql_num_rows(MYSQL_RES* r){CheckRes(r);return queries==1?rowCount:metadata[queries-2].size();}
MYSQL_FIELD* STDCALL mysql_fetch_fields(MYSQL_RES* r){CheckRes(r);return fields.data();}
MYSQL_ROW STDCALL mysql_fetch_row(MYSQL_RES* r){CheckRes(r);if(queries==1){if(pos++>=rowCount)return nullptr;for(unsigned i=0;i<width;++i){pointers[i]=cells[i]?cells[i]->data():nullptr;lengths[i]=cells[i]?cells[i]->size():0;}}
    else{auto& rows=metadata[queries-2];if(pos>=rows.size())return nullptr;auto& row=rows[pos++];for(unsigned i=0;i<width;++i){pointers[i]=row[i]?row[i]->data():nullptr;lengths[i]=row[i]?row[i]->size():0;}}
    return pointers.data();}
unsigned long* STDCALL mysql_fetch_lengths(MYSQL_RES* r){CheckRes(r);return lengths.data();}
void STDCALL mysql_free_result(MYSQL_RES* r){CheckRes(r);active=false;++frees;if(freeChangesThread)++thread;}
void STDCALL mysql_close(MYSQL* c){CheckConn(c);if(active)orderBad=true;++closes;}
}
int main()
{
    unsigned checks=0,failures=0;
    auto check=[&](bool b,char const* msg){++checks;if(!b){++failures;std::cerr<<"FAIL "<<msg<<'\n';}};
    auto run=[&](unsigned expectedQueries,unsigned expectedCloses){check(!InspectLocalReadbackSession(settings),"refusal");check(queries==expectedQueries,"query boundary");check(closes==expectedCloses&&!active&&!orderBad&&stores==frees,"cleanup");};
    Reset();check(SessionIdentityDetail::MatchesIdentity(&conn,77,settings),"matching identity");check(queries==1&&stores==1&&frees==1&&!active&&!orderBad,"single identity capture");
    Reset();run(2,1);check(inits==1&&options==7&&connects==1,"fresh explicit local socket then metadata");
    Reset();metadataQueryFail=false;check(InspectLocalReadbackSession(settings),"full matching identity and metadata");check(queries==4&&stores==4&&frees==4&&closes==1&&!active&&!orderBad,"full path same owner and close");
    Reset();metadataQueryFail=false;metadata[0][0][3]="MyISAM";run(4,1);
    Reset();metadataQueryFail=false;metadata[2][0][6]="1";run(4,1);
    Reset();initFail=true;run(0,0);check(!options&&!connects,"init failure");
    for(int i=0;i<7;++i){Reset();failOption=i;run(0,1);check(options==static_cast<unsigned>(i+1)&&!connects,"option failure prevents connection");}
    Reset();connectFail=true;run(0,1);check(connects==1,"connect failure no retry");
    Reset();thread=0;run(0,1);
    Reset();identityQueryFail=true;run(1,1);check(!stores,"query error no store");
    Reset();freeChangesThread=true;run(1,1);
    Reset();rowCount=0;run(1,1);
    Reset();rowCount=2;run(1,1);check(!pos,"overflow rejected before fetch");
    Reset();fields[1].charsetnr=45;run(1,1);
    for(unsigned i=0;i<4;++i){Reset();cells[i].reset();run(1,1);Reset();cells[i]="";run(1,1);Reset();cells[i]="wrong";run(1,1);Reset();cells[i]=std::string(257,'x');run(1,1);}
    Reset();cells[3]="077";run(1,1);
    Reset();cells[3]="78";run(1,1);
    auto invalid=[&]{Reset();run(0,0);check(!inits,"invalid settings prevent init");};
    auto originalSocket=socket;for(auto bad:{std::string(""),std::string("/"),std::string("relative.sock"),std::string("/\0sock",6),std::string(108,'/'),std::string("/a\nb")}){socket=bad;invalid();}socket=originalSocket;
    auto oldUser=user;user="";invalid();user=std::string(33,'u');invalid();user="fixture@other";invalid();user="fixture user";invalid();user=oldUser;
    auto oldPassword=password;password="";invalid();password=std::string("abc\0def",7);invalid();password=std::string(4097,'x');invalid();password=oldPassword;
    auto oldSchema=schema;schema="";invalid();schema=std::string(257,'x');invalid();schema=oldSchema;
    settings.effectiveAccount="";invalid();settings.effectiveAccount="other@localhost";invalid();settings.effectiveAccount="fixture@";invalid();settings.effectiveAccount="fixturex@localhost";invalid();settings.effectiveAccount="fixture@host@other";invalid();settings.effectiveAccount=effective;
    settings.loginAccount="";invalid();settings.loginAccount="other@localhost";invalid();settings.loginAccount=login;
    settings.timeoutSeconds=0;invalid();settings.timeoutSeconds=61;invalid();settings.timeoutSeconds=5;
    std::cout<<checks-failures<<'/'<<checks<<" session checks passed\n";return failures?1:0;
}
