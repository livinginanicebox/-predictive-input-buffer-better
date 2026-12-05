#include "../src/mover_policy.hpp"
#include <cassert>
#include <cstdio>

int main() {
    using namespace mover_policy;

    // v3.7: the veto only fires for movers the prediction did not place.
    assert(!veto(true, true));    // moving, and placed at its predicted spot: trust the test
    assert(veto(true, false));    // moving and NOT predicted: still untrustworthy
    assert(!veto(false, false));  // has not moved: nothing to predict

    // A curve is trusted up to 1.2 rad/step at a steady speed (the old 0.5 cap dropped the
    // faster orbit / saw paths to a straight line).
    assert(steadyTurn(0.05, 3.0, 3.0));
    assert(steadyTurn(0.9, 3.0, 3.0));    // fast orbit, still steady
    assert(steadyTurn(-1.1, 3.0, 3.0));
    assert(!steadyTurn(1.5, 3.0, 3.0));   // beyond any real curve trigger
    assert(!steadyTurn(0.5, 3.0, 1.0));   // turning AND speeding up 3x: not a steady curve
    assert(!steadyTurn(1e-6, 3.0, 3.0));  // straight lines are not curves

    // Straight but eased stays on the easing path, not the curve path.
    assert(easing(0.0, 2.0, 3.0));     // slowing to 2/3 of the speed
    assert(!easing(0.0, 1.5, 3.0));    // halved in one step: faster than any trigger eases
    assert(!easing(0.2, 2.0, 3.0));
    assert(!easing(0.0, 3.0, 3.0));

    // Easing is followed until it stops or reaches 3x the current speed, never longer.
    assert(easingSteps(3.0, 1.0) == 6);    // 2 * 3 / 1: doubles 3x then holds
    assert(easingSteps(3.0, -1.0) == 3);   // 3 / 1: slows to a stop
    assert(easingSteps(3.0, 0.0) == 0);
    assert(easingSteps(3.0, 1e-6) == 1000);

    // Bouncing / oscillating objects are never predicted without an active command, so they still veto.
    assert(oscillating(1.0, 0.0, -1.0, 0.0));      // straight reversal
    assert(oscillating(0.0, 2.0, 0.0, -2.0));      // vertical reversal
    assert(!oscillating(1.0, 0.0, 1.0, 0.0));      // steady
    assert(!oscillating(0.98, 0.0, 1.0, 0.0));     // a slight curve, dot still positive
    assert(!oscillating(15.0, 0.0, 0.0, 0.0));     // just started moving
    assert(!oscillating(0.0, 0.0, 5.0, 0.0));      // just stopped

    std::printf("mover_policy tests passed\n");
    return 0;
}
