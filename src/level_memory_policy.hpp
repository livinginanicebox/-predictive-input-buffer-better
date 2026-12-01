#pragma once

#include <cmath>
#include <cstdint>

namespace level_memory_policy {
    // File layout stays compatible with existing _v3 memory files. Deaths are
    // diagnostics, not a veto on the current player's independently tested input.
    struct Spot {
        uint32_t ok = 0;
        uint32_t bad = 0;
        uint32_t deaths = 0;
        uint32_t delaySum = 0;
    };

    template <typename Memory>
    Spot around(Memory const& memory, int slice) {
        Spot result;
        for (int s = slice - 1; s <= slice + 1; ++s) {
            auto const it = memory.find(s);
            if (it != memory.end()) {
                result.ok += it->second.ok;
                result.bad += it->second.bad;
                result.deaths += it->second.deaths;
                result.delaySum += it->second.delaySum;
            }
        }
        return result;
    }

    // A hint is ALWAYS re-simulated before use. Failed saves can be from another
    // mode, checkpoint, or pre-update physics at the same X; never disable the
    // fresh delay search just because two old saves ended in deaths.
    inline int delayHint(Spot const& spot, bool enabled) {
        if (!enabled || spot.ok < 2) {
            return 0;
        }
        return static_cast<int>(std::lround(static_cast<double>(spot.delaySum) / spot.ok));
    }
}
