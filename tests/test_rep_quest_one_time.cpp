#include "ReputationQuestItemEvidence.h"
#include <cassert>
#include <iostream>
using namespace ReputationQuestItemEvidence;
int main()
{
    unsigned checks = 0;
    for (unsigned i = 0; i < 128; ++i)
    {
        bool logged = i & 1, none = i & 2, zero = i & 4, repeat = i & 8;
        bool periodic = i & 16, items = i & 32, event = i & 64;
        assert(IsUnloggedOneTimeCandidate(logged, none, zero, repeat, periodic, items, event) == (i == 38)); ++checks;
        assert(IsUnloggedRepeatableCandidate(logged, none, zero, repeat, periodic, items) == ((i & 63) == 46)); ++checks;
    }
    std::cout << checks << " assertions passed\n";
}
