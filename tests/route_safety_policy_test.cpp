#include "../src/route_safety_policy.hpp"
#include <cassert>

using namespace route_safety_policy;
int main() {
    Outcome imminent { 3, true, false, false };
    Outcome safe { 130, false, false, false };
    assert(canAutoRelease(imminent, safe, 6, 130));
    // Regression: hold dies at 3, release dies at 20. The old '+10 ticks'
    // comparison approved this even though the release still led into a hazard.
    assert(!canAutoRelease(imminent, {20, true, false, false}, 6, 130));
    assert(!canAutoRelease(imminent, {129, false, false, false}, 6, 130));
    assert(!canAutoRelease(imminent, {130, false, true, false}, 6, 130));
    assert(!canAutoRelease(imminent, {130, false, false, true}, 6, 130));
    assert(!canAutoRelease(imminent, {130, true, false, false}, 6, 130));
    assert(!canAutoRelease({3,false,false,false}, safe, 6, 130)); // short/unknown probe, not a witnessed death
    assert(!canAutoRelease({6,true,false,false}, safe, 6, 130));
    assert(!canAutoRelease({3,true,true,false}, safe, 6, 130));
    assert(!canAutoRelease({3,true,false,true}, safe, 6, 130));
    assert(!canAutoRelease(imminent, safe, 0, 130));
    assert(!canAutoRelease(imminent, safe, 6, 0));
}
