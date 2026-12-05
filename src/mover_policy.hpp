#pragma once

#include <cmath>

// v3.7 moving-object rules, in one testable place.
//
// The old guard was all-or-nothing: if the ghost's path touched any object that had moved in
// the last 120 ticks, the whole prediction was thrown away and your click was never buffered.
// On a level with hundreds of moving objects (Sweater Weather, Tidal Wave) that veto fired
// almost every press, even with "predict moving objects" on and the objects moved to exactly
// where the ghost tested them. A mover may now only veto a prediction that did not place it.
namespace mover_policy {
    // Objects that bounce or oscillate turn around between the last two steps, so their next
    // step is not where a straight line says it is unless an active easing command describes it.
    constexpr bool oscillating(double vx, double vy, double pvx, double pvy) {
        auto dot = vx * pvx + vy * pvy;
        auto prev = std::sqrt(pvx * pvx + pvy * pvy);
        auto now = std::sqrt(vx * vx + vy * vy);
        if (prev < 1e-6 || now < 1e-6) {
            return false;  // stopped or just started: not an oscillation
        }
        // more than 100 degrees between the two steps is a turn-around, not a curve
        return dot < -0.17 * prev * now;
    }

    constexpr double MAX_TURN = 1.2;

    constexpr bool steadyTurn(double turn, double speed, double prevSpeed) {
        if (speed < 1e-6 || prevSpeed < 1e-6) {
            return false;
        }
        auto ratio = speed / prevSpeed;
        return std::abs(turn) > 1e-4 && std::abs(turn) <= MAX_TURN && ratio > 0.8 && ratio < 1.25;
    }

    constexpr bool easing(double turn, double speed, double prevSpeed) {
        if (speed < 1e-6 || prevSpeed < 1e-6) {
            return false;
        }
        auto ratio = speed / prevSpeed;
        return std::abs(turn) <= 1e-4 && std::abs(ratio - 1.0) > 1e-3 && ratio > 0.5 && ratio < 2.0;
    }

    constexpr int easingSteps(double speed, double alongPerStep) {
        if (speed < 1e-6 || alongPerStep == 0.0) {
            return 0;
        }
        double steps = alongPerStep < 0.0 ? speed / -alongPerStep : 2.0 * speed / alongPerStep;
        if (!(steps > 0.0)) {
            return 0;
        }
        return static_cast<int>(steps > 1000.0 ? 1000.0 : steps);
    }

    // v3.7: the veto. An object only makes a prediction untrustworthy when the prediction did
    // not move it: it has moved recently AND it was not placed for this step.
    constexpr bool veto(bool movedRecently, bool predictedThisStep) {
        return movedRecently && !predictedThisStep;
    }
}
