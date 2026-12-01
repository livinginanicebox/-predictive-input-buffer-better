#include "../src/level_memory_policy.hpp"
#include <cassert>
#include <sstream>
#include <unordered_map>

int main() {
    using namespace level_memory_policy;
    std::unordered_map<int, Spot> memory;
    assert(delayHint(around(memory, 0), true) == 0);
    assert(memory.empty());

    // Two bad saves used to switch off ordinary buffering at this X, while
    // airborne orb alignment could still run. Failures now only provide stats:
    // no hint means the caller runs its fresh delay search, not a pass-through.
    memory[0] = {.bad = 2, .deaths = 2};
    auto zero = around(memory, 0);
    assert(zero.bad == 2 && zero.deaths == 2);
    assert(delayHint(zero, true) == 0);
    memory[0].bad = 100000;
    assert(delayHint(around(memory, 0), true) == 0);

    // Old successes remain usable as REVALIDATED hints even after failures;
    // nothing in the memory policy can veto a new physics search.
    memory[0].ok = 2;
    memory[0].delaySum = 17;
    assert(delayHint(around(memory, 0), true) == 9);
    assert(delayHint(around(memory, 0), false) == 0); // respect the memory switch
    memory[0].ok = 1;
    assert(delayHint(around(memory, 0), true) == 0); // not enough evidence yet

    // Neighbors share hints, but a distant startpos never borrows the 0% spot.
    memory[100] = {.ok = 2, .bad = 50, .deaths = 52, .delaySum = 24};
    memory[101] = {.ok = 2, .bad = 25, .deaths = 27, .delaySum = 32};
    memory[103] = {.ok = 10, .delaySum = 1000};
    auto start = around(memory, 100);
    assert(start.ok == 4 && start.bad == 75 && start.deaths == 79 && start.delaySum == 56);
    assert(delayHint(start, true) == 14);
    assert(memory.size() == 4); // lookups never insert empty slices
    assert(around(memory, -100).ok == 0);

    // Existing _v3 text data stays readable: keep the same four uint32 counters.
    std::istringstream saved("385 2 500 502 48\n");
    int slice;
    Spot loaded;
    assert(saved >> slice >> loaded.ok >> loaded.bad >> loaded.deaths >> loaded.delaySum);
    memory[slice] = loaded;
    assert(delayHint(around(memory, 385), true) == 24);
    std::ostringstream out;
    out << slice << ' ' << loaded.ok << ' ' << loaded.bad << ' ' << loaded.deaths << ' ' << loaded.delaySum << '\n';
    assert(out.str() == "385 2 500 502 48\n");
}
