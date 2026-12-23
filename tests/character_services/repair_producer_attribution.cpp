#include "../../src/server/database/Database/RepairProducerAttribution.h"
#include <cassert>
using namespace Acore::CharacterWriteOrdering::RepairAttribution;
int main()
{
    Owner a{42,7,1,2}, b{43,8,2,3}, stale{42,7,1,1};
    Mutation update{Kind::UpdateOwned,{900},a,a};
    Mutation transfer{Kind::TransferOwned,{901},a,b};
    assert(Matches({update,transfer},{a,b}));
    assert(!Matches({transfer},{a}));
    assert(!Matches({transfer},{b}));
    assert(!Matches({update},{stale}));
    assert(!Matches({update},{a,a}));
    assert(!Matches({update,update},{a}));
    assert(!Matches({{Kind::UpdateOwned,{900},a,b}},{a,b}));
    assert(!Matches({{Kind::TransferOwned,{900},a,a}},{a}));
    assert(!Matches({{Kind::UpdateOwned,{0},a,a}},{a}));
    assert(!Matches({},{a}));
}
