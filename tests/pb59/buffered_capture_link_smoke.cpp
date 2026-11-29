#include "PB59BufferedReadbackFetch.h"
int main() {
    auto* c=mysql_init(nullptr);
    if (!c) return 2;
    auto capture=PB59::Recovery::ReadbackWire::CaptureBufferedResult(c,nullptr,std::array<std::string_view,2>{"guid","text"},std::array<std::size_t,2>{10,4},2);
    mysql_close(c);
    return capture ? 1 : 0;
}
