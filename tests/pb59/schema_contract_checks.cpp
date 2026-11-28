#include "PB59ReadbackSchemaContract.h"
#include <algorithm>
#include <iostream>
#include <vector>
using namespace PB59::Recovery::ReadbackWire;
using namespace SchemaContractDetail;
int main()
{
    unsigned checks = 0, failures = 0;
    auto check = [&](bool actual, bool expected, char const* label)
    {
        ++checks;
        if (actual != expected) { ++failures; std::cerr << "FAIL " << label << '\n'; }
    };
    // Explicit independent fixture from pinned character DB DDL, not the expected arrays.
    std::vector<SchemaColumn> inv{{"guid","int",{},true,false,false},{"bag","int",{},true,false,false},
        {"slot","tinyint",{},true,false,false},{"item","int",{},true,false,false}};
    std::vector<SchemaColumn> instances{{"guid","int",{},true,false,false},{"itemEntry","int",{},true,true,false},
        {"owner_guid","int",{},true,false,false},{"creatorGuid","int",{},true,false,false},
        {"giftCreatorGuid","int",{},true,false,false},{"count","int",{},true,false,false},
        {"duration","int",{},false,false,false},{"charges","tinytext","utf8mb4",false,true,false},
        {"flags","int",{},true,true,false},{"enchantments","text","utf8mb4",false,false,false},
        {"randomPropertyId","smallint",{},false,false,false},{"durability","smallint",{},true,false,false},
        {"playedTime","int",{},true,false,false},{"text","text","utf8mb4",false,true,false}};
    std::vector<SchemaColumn> gifts{{"guid","int",{},true,false,false},{"item_guid","int",{},true,false,false},
        {"entry","int",{},true,false,false},{"flags","int",{},true,false,false}};
    std::array<std::string_view,1> invKey{"item"}, instanceKey{"guid"}, giftKey{"item_guid"};
    std::array tables{SchemaTable{"character_inventory","fixture","InnoDB",true,inv,invKey},
        SchemaTable{"item_instance","fixture","InnoDB",true,instances,instanceKey},
        SchemaTable{"character_gifts","fixture","InnoDB",true,gifts,giftKey}};
    auto valid = [&]{return MatchesReadbackSchema("fixture",tables);};
    check(valid(),true,"baseline");
    std::reverse(tables.begin(),tables.end()); std::reverse(inv.begin(),inv.end());
    check(valid(),true,"unordered metadata");
    std::reverse(tables.begin(),tables.end()); std::reverse(inv.begin(),inv.end());
    check(MatchesReadbackSchema("",tables),false,"empty schema");
    check(MatchesReadbackSchema("other",tables),false,"wrong schema");
    check(MatchesReadbackSchema("fixture",std::span(tables).first(2)),false,"missing table");
    auto saved = tables[1]; tables[1] = tables[0]; check(valid(),false,"duplicate table"); tables[1] = saved;
    for (auto& table : tables)
    {
        auto original = table;
        table.engine="MyISAM"; check(valid(),false,"nontransactional table"); table=original;
        table.baseTable=false; check(valid(),false,"view"); table=original;
        table.schema="other"; check(valid(),false,"cross schema"); table=original;
        table.primaryKey={}; check(valid(),false,"missing primary key"); table=original;
        std::array<std::string_view,2> composite{original.primaryKey.front(),"extra"};
        table.primaryKey=composite; check(valid(),false,"composite key"); table=original;
        table.primaryKey=std::span<std::string_view const>(composite).last(1); check(valid(),false,"wrong key"); table=original;
        table.columns=original.columns.first(original.columns.size()-1); check(valid(),false,"missing column"); table=original;
        std::vector<SchemaColumn> more(original.columns.begin(),original.columns.end()); more.push_back(more.front());
        table.columns=more; check(valid(),false,"extra column"); table=original;
    }
    for (auto* columns : {&inv,&instances,&gifts})
        for (auto& column : *columns)
        {
            auto original=column;
            column.name="wrong"; check(valid(),false,"name"); column=original;
            column.type="bigint"; check(valid(),false,"type"); column=original;
            column.charset="latin1"; check(valid(),false,"charset"); column=original;
            column.isUnsigned=!column.isUnsigned; check(valid(),false,"signedness"); column=original;
            column.nullable=!column.nullable; check(valid(),false,"nullability"); column=original;
            column.generated=true; check(valid(),false,"generated"); column=original;
        }
    inv[1]=inv[0]; check(valid(),false,"duplicate column");
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    return failures ? 1 : 0;
}
