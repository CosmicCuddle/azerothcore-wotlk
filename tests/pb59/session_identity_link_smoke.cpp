#include "PB59ReadbackSessionIdentity.h"
int main()
{
    // Invalid socket policy refuses before mysql_init or mysql_real_connect.
    std::string socket="relative.sock", user="fixture", password="fictional", schema="fixture";
    PB59::Recovery::ReadbackWire::LocalReadbackSettings settings{socket,user,password,schema,"fixture@localhost","fixture@localhost",5};
    return PB59::Recovery::ReadbackWire::InspectLocalReadbackSession(settings) ? 1 : 0;
}
