#include "../src/input_override_policy.hpp"
#include "../src/orb_buffer_policy.hpp"
#include <cassert>
#include <deque>
#include <vector>

struct Input {
    int ticksLeft;
    bool down;
};
struct Buffer {
    bool manualGroundBlocked = true;
    bool temporaryBypass = false;
    std::deque<Input> queue = {{8, true}, {12, false}};
    bool orbQueue = true;
    orb_buffer_policy::PendingActivation<int> orbPending;
    int shift = 8, releaseShift = 8;
    bool autoReleased = true, autoDash = true;
    int rapid = 7, shipTapStreak = 6, sinceInput = 0, correctionQuiet = 24;
    bool shipStraight = true;
    bool realInput = true, appliedInput = false;
    // Settings and the shown stage must stay exactly as the user left them.
    bool enabled = true, shipBuffer = true, training = false;
    int stage = 8, customTicks = 57;
};

int main() {
    using input_override_policy::setActive;
    Buffer b;
    int orb = 1;
    b.orbPending.arm(&orb, 12);
    assert(setActive(b, true));
    assert(b.temporaryBypass && b.queue.empty() && !b.orbQueue && !b.orbPending.active());
    assert(b.shift == 0 && b.releaseShift == 0 && !b.manualGroundBlocked);
    assert(!b.autoReleased && !b.autoDash && !b.shipStraight);
    assert(b.rapid == 0 && b.shipTapStreak == 0 && b.sinceInput == 999 && b.correctionQuiet == 0);
    assert(b.realInput && !b.appliedInput); // caller can reconcile physical state once
    assert(b.enabled && b.shipBuffer && !b.training && b.stage == 8 && b.customTicks == 57);
    assert(!setActive(b, true)); // key repeat does not keep re-running cleanup

    // Model the production transition: match the actual physical input, forward
    // subsequent inputs directly, and never replay old delayed taps on release.
    std::vector<bool> sent;
    auto transition = [&](bool active) {
        if (setActive(b, active) && b.appliedInput != b.realInput) {
            sent.push_back(b.realInput);
            b.appliedInput = b.realInput;
        }
    };
    transition(false);
    assert(sent == std::vector<bool>{true});
    transition(true);
    assert(sent.size() == 1);
    // Clicks while bypassed reach GD directly, not the queue.
    b.realInput = b.appliedInput = false;
    sent.push_back(false);
    transition(false);
    assert(sent == (std::vector<bool>{true, false}));
    assert(!b.temporaryBypass && b.queue.empty());
    assert(b.enabled && b.stage == 8 && b.customTicks == 57);

    // A disabled buffer must not be enabled by releasing the temporary override.
    b.enabled = false;
    b.stage = 10;
    transition(true);
    transition(false); // includes recovery from a missed key-up / focus loss
    assert(!b.enabled && b.stage == 10);
    assert(sent.size() == 2);
}
