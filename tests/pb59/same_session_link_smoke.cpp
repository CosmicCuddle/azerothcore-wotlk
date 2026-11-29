#include "PB59LocalMetadataCheckedReadback.h"
int main()
{
    std::string socket="relative.sock",user="fixture",password="fictional",schema="fixture";
    PB59::Recovery::ReadbackWire::LocalReadbackSettings settings{socket,user,password,schema,"fixture@localhost","fixture@localhost",5};
    constexpr std::array<std::uint64_t,1> items{0x4000000000000007ULL};
    return PB59::Recovery::ReadbackWire::ExecuteLocalMetadataCheckedReadback(settings,items) ? 1 : 0;
}
