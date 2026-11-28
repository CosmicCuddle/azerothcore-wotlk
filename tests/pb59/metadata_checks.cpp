#include "PB59ReadbackMetadata.h"
#include <algorithm>
#include <iostream>
using namespace PB59::Recovery::ReadbackWire;
int main()
{
    unsigned checks=0, failures=0;
    auto check=[&](bool value,bool expect,char const* label){++checks;if(value!=expect){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    constexpr auto S="fixture", I="character_inventory", N="item_instance", G="character_gifts";
    auto col=[&](std::string_view t,std::string_view n,std::string_view dt,std::string_view ct,
        std::string_view nullable="NO",std::optional<std::string_view> charset=std::nullopt){return MetadataColumn{S,t,n,dt,ct,nullable,"",charset};};
    std::array tables{MetadataTable{S,I,"BASE TABLE","InnoDB"},MetadataTable{S,N,"BASE TABLE","InnoDB"},MetadataTable{S,G,"BASE TABLE","InnoDB"}};
    std::array columns{col(I,"guid","int","int unsigned"),col(I,"bag","int","int unsigned"),
        col(I,"slot","tinyint","tinyint unsigned"),col(I,"item","int","int unsigned"),
        col(N,"guid","int","int unsigned"),col(N,"itemEntry","int","int unsigned","YES"),
        col(N,"owner_guid","int","int unsigned"),col(N,"creatorGuid","int","int unsigned"),
        col(N,"giftCreatorGuid","int","int unsigned"),col(N,"count","int","int unsigned"),
        col(N,"duration","int","int"),col(N,"charges","tinytext","tinytext","YES","utf8mb4"),
        col(N,"flags","int","int unsigned","YES"),col(N,"enchantments","text","text","NO","utf8mb4"),
        col(N,"randomPropertyId","smallint","smallint"),col(N,"durability","smallint","smallint unsigned"),
        col(N,"playedTime","int","int unsigned"),col(N,"text","text","text","YES","utf8mb4"),
        col(G,"guid","int","int unsigned"),col(G,"item_guid","int","int unsigned"),
        col(G,"entry","int","int unsigned"),col(G,"flags","int","int unsigned")};
    std::array keys{MetadataPrimary{S,I,"PRIMARY","1","0","item",{}},MetadataPrimary{S,N,"PRIMARY","1","0","guid",{}},MetadataPrimary{S,G,"PRIMARY","1","0","item_guid",{}}};
    auto valid=[&]{return MatchesReadbackMetadata(S,tables,columns,keys);};
    check(valid(),true,"modern types");
    for(auto& c:columns){if(c.columnType=="int unsigned")c.columnType="int(10) unsigned";else if(c.columnType=="int")c.columnType="int(11)";else if(c.columnType=="tinyint unsigned")c.columnType="tinyint(3) unsigned";else if(c.columnType=="smallint unsigned")c.columnType="smallint(5) unsigned";else if(c.columnType=="smallint")c.columnType="smallint(6)";}
    check(valid(),true,"legacy types");
    std::reverse(tables.begin(),tables.end());std::reverse(columns.begin(),columns.end());std::reverse(keys.begin(),keys.end());check(valid(),true,"unordered rows");
    check(MatchesReadbackMetadata("",tables,columns,keys),false,"empty schema");
    check(MatchesReadbackMetadata(S,std::span(tables).first(2),columns,keys),false,"missing table");
    check(MatchesReadbackMetadata(S,tables,std::span(columns).first(21),keys),false,"missing column");
    check(MatchesReadbackMetadata(S,tables,columns,std::span(keys).first(2)),false,"missing key");
    for(auto& t:tables){auto old=t;t.schema="other";check(valid(),false,"table schema");t=old;t.table="other";check(valid(),false,"table name");t=old;t.tableType="VIEW";check(valid(),false,"view");t=old;t.engine="MyISAM";check(valid(),false,"engine");t=old;}
    for(auto& c:columns){auto old=c;c.schema="other";check(valid(),false,"column schema");c=old;c.table="other";check(valid(),false,"column table");c=old;c.name="other";check(valid(),false,"column name");c=old;c.dataType="bigint";check(valid(),false,"column data type");c=old;c.columnType="int zerofill";check(valid(),false,"column type");c=old;c.isNullable="UNKNOWN";check(valid(),false,"nullable token");c=old;c.extra="VIRTUAL GENERATED";check(valid(),false,"extra");c=old;c.charset="latin1";check(valid(),false,"charset");c=old;c.isNullable=old.isNullable=="YES"?"NO":"YES";check(valid(),false,"nullability");c=old;}
    for(auto& k:keys){auto old=k;k.schema="other";check(valid(),false,"key schema");k=old;k.table="other";check(valid(),false,"key table");k=old;k.index="SECONDARY";check(valid(),false,"index name");k=old;k.sequence="2";check(valid(),false,"index sequence");k=old;k.nonUnique="1";check(valid(),false,"nonunique");k=old;k.column="wrong";check(valid(),false,"key column");k=old;k.subPart="1";check(valid(),false,"prefix key");k=old;k.subPart="";check(valid(),false,"empty prefix field not null");k=old;}
    auto t=tables[0];tables[0]=tables[1];check(valid(),false,"duplicate table");tables[0]=t;
    auto c=columns[0];columns[0]=columns[1];check(valid(),false,"duplicate column");columns[0]=c;
    auto k=keys[0];keys[0]=keys[1];check(valid(),false,"duplicate primary");keys[0]=k;
    auto intcol=col(I,"guid","int","int(10) unsigned");
    for(auto bad:{"int(11) unsigned","int(10) unsigned zerofill","int(010) unsigned","int(10)  unsigned","int(10) unsigned "}){intcol.columnType=bad;check(!MetadataDetail::Normalize(intcol),true,"ambiguous type");}
    intcol.columnType="int unsigned";intcol.charset="";check(!MetadataDetail::Normalize(intcol),true,"empty charset not null");
    std::cout<<"checks="<<checks<<" failures="<<failures<<'\n';return failures?1:0;
}
