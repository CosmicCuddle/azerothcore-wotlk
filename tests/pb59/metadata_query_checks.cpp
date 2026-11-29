#include "PB59MetadataQueryPlan.h"
#include <iostream>
using namespace PB59::Recovery::ReadbackWire;
int main()
{
    unsigned checks=0, failures=0;
    auto check=[&](bool actual,char const* label){++checks;if(!actual){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    auto plan=BuildMetadataQueryPlan();
    auto test=[&](std::string const& sql,auto const& projection,std::string_view source,std::size_t rows,bool primary){
        check(sql.starts_with("SELECT "),"select only");
        check(sql.find(';')==std::string::npos,"single statement");
        check(sql.find(" FROM `information_schema`.`"+std::string(source)+"`")!=std::string::npos,"metadata source");
        check(sql.find("CAST(`TABLE_SCHEMA` AS BINARY)=CAST(DATABASE() AS BINARY)")!=std::string::npos,"default schema exact filter");
        check(sql.find("CAST(`TABLE_NAME` AS BINARY) IN ('character_inventory','item_instance','character_gifts')")!=std::string::npos,"exact table filter");
        check((sql.find(" AND CAST(`INDEX_NAME` AS BINARY)='PRIMARY'")!=std::string::npos)==primary,"primary only for statistics");
        check(sql.ends_with(" LIMIT "+std::to_string(rows+1)),"overflow row");
        check(sql.find("DISTINCT")==std::string::npos,"do not hide duplicates");
        check(sql.find("COALESCE")==std::string::npos,"preserve null");
        std::size_t cursor=7;
        for(auto const& field:projection){
            auto name=std::string(field.name);
            auto expected="SUBSTRING(CAST(`"+name+"` AS BINARY),1,"+std::to_string(field.bytes+1)+") AS `"+name+"`";
            check(sql.compare(cursor,expected.size(),expected)==0,"exact bounded projection and alias");
            cursor+=expected.size()+1;
        }
        check(sql.compare(cursor-1,6," FROM ")==0,"no additional projections");
    };
    test(plan.tables,MetadataTablesProjection,"TABLES",3,false);
    test(plan.columns,MetadataColumnsProjection,"COLUMNS",22,false);
    test(plan.primary,MetadataPrimaryProjection,"STATISTICS",3,true);
    check(MetadataTablesProjection.size()==4 && MetadataColumnsProjection.size()==8 && MetadataPrimaryProjection.size()==7,"projection widths");
    check(MetadataTableRows==3 && MetadataColumnRows==22 && MetadataPrimaryRows==3,"exact row limits");
    check(BuildMetadataQueryPlan().tables==plan.tables,"deterministic plan");
    std::cout<<"checks="<<checks<<" failures="<<failures<<'\n';return failures?1:0;
}
