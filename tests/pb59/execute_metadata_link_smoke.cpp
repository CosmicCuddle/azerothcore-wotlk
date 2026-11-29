#include "PB59ExecuteMetadataQueries.h"
int main()
{
    PB59::Recovery::ReadbackWire::OwnedReadbackConnection owned(mysql_init(nullptr));
    if (!owned)
        return 2;
    return PB59::Recovery::ReadbackWire::InspectDedicatedReadbackMetadata(std::move(owned), 0, "fixture") ? 1 : 0;
}
