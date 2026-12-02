#pragma once

namespace route_safety_policy {
    struct Outcome {
        int survived = 0;
        bool died = false;
        bool portal = false;
        bool aborted = false;
    };

    // Replacing the player's held input is a stronger intervention than buffering
    // an edge they actually supplied. A later death, a landing or an unsupported
    // portal is NOT evidence that an unsolicited release is safe.
    constexpr bool canAutoRelease(Outcome hold, Outcome release, int imminentWindow, int horizon) {
        return imminentWindow > 0 && horizon > 0 && hold.died && !hold.portal && !hold.aborted &&
            hold.survived < imminentWindow && !release.died && !release.portal && !release.aborted &&
            release.survived >= horizon;
    }
}
