#pragma once

namespace input_override_policy {
    // A transient override, not a stage/setting change. Both edges discard stale
    // delayed events, so releasing the override cannot replay a click or release.
    // The caller synchronizes the game to realInput without emitting UI/log text.
    template <typename Buffer>
    bool setActive(Buffer& b, bool active) {
        if (b.temporaryBypass == active) {
            return false;
        }
        b.temporaryBypass = active;
        b.queue.clear();
        b.orbQueue = false;
        b.orbPending.clear();
        b.shift = b.releaseShift = 0;
        b.autoReleased = b.autoDash = false;
        b.rapid = b.shipTapStreak = 0;
        b.correctionQuiet = 0;
        b.manualGroundBlocked = false;
        b.sinceInput = 999;
        b.shipStraight = false;
        return true;
    }
}
