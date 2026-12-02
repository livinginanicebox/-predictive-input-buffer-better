#include "../src/attempt_state.hpp"
#include "../src/orb_buffer_policy.hpp"
#include <cassert>
#include <deque>
#include <limits>
#include <map>
#include <stdexcept>
#include <vector>

struct Player {
    std::map<int, bool> m_holdingButtons;
};

struct QueuedInput {
    int ticksLeft;
    bool down;
    bool operator==(QueuedInput const&) const = default;
};

std::vector<int> previousPath;
Player previousOrb;
struct Buffer {
    // Dirty values deliberately model a restore while an orb / wave input waits.
    std::deque<QueuedInput> queue = {{20, true}, {23, false}};
    int shift = 20, releaseShift = 20;
    bool orbQueue = true;
    orb_buffer_policy::PendingActivation<Player> orbPending{&previousOrb, 24, true};
    bool realInput = true, appliedInput = true, held1 = true, held2 = true;
    bool isPlayer1 = false;
    int sinceInput = 0, rapid = 12, correctionQuiet = 24;
    int shipTapStreak = 8;
    bool lastShipTapDown = true, shipStraight = true;
    bool auto1 = true, auto2 = true;
    int autoAt1 = 20, autoAt2 = 21;
    bool autoReleased = true, autoDash = true;
    float firstStep = 0.1f, tickLength = 0.75f;
    bool haveTickLength = true;
    float tickStartX = 23000.f, tickDx = 4.f;
    bool inRealUpdate = true;
    float ghostShiftX = -0.6f;
    bool skipPress = true;
    int retapAt = 30, orbClickDelay = 14;
    bool orbClick = true, fullOrbHorizon = true;
    bool orbWasTiming = true, orbWasGround = true, orbFragile = true;
    int orbNowRet = 12;
    bool ghostDied = true, ghostHitPortal = true;
    bool waveGravityChanged = true, secondInputFired = true;
    bool rejectPortalSafety = true, trackMovers = true, sawMover = true;
    bool captureKiller = true, killerSeen = true, baseTouchedDown = true;
    int baseTouchTick = 22, baseEscape = 32, baseCrash = 40;
    Player* firstOrb = &previousOrb;
    Player* usedOrb = firstOrb;
    int firstOrbTick = 20, orbUsedTick = 22, lastOrbTick = 30, lastFirstOrbTick = 24;
    std::vector<int>* recordPath = &previousPath;
    int pathHoldUntil = 900;
    bool usedThisAttempt = true;
    int restoreDepth = 0;
    bool manualGroundBlocked = true;
    bool temporaryBypass = true; // a physical hold spans deaths / checkpoint restores

    // User settings must not be silently reset to work around the bug.
    int stage = 8, ticksAll = 48, orbWindow = 64;
    bool assumeOrbs = false, smart = true, fullState = false, learn = true;
    bool operator==(Buffer const&) const = default;
};

int main() {
    Buffer b;
    attempt_state::reset(b);
    assert(b.queue.empty() && b.shift == 0 && b.releaseShift == 0 && !b.orbQueue && !b.orbPending.active());
    assert(!b.realInput && !b.appliedInput && !b.held1 && !b.held2);
    assert(b.isPlayer1 && b.sinceInput == 999 && b.rapid == 0 && b.correctionQuiet == 0 && !b.manualGroundBlocked);
    assert(b.shipTapStreak == 0 && !b.shipStraight && !b.lastShipTapDown);
    assert(!b.autoReleased && !b.autoDash && !b.auto1 && !b.auto2);
    assert(b.autoAt1 == -1 && b.autoAt2 == -1);
    assert(b.firstStep == 1.f && b.tickLength == 0.25f && !b.haveTickLength);
    assert(b.tickStartX == 0.f && b.tickDx == 0.f && !b.inRealUpdate);
    assert(b.ghostShiftX == 0.f && !b.skipPress && b.retapAt == -1);
    assert(b.orbClickDelay == 0 && !b.orbClick && !b.fullOrbHorizon);
    assert(!b.orbWasTiming && !b.orbWasGround && !b.orbFragile && b.orbNowRet == 0);
    assert(!b.ghostDied && !b.ghostHitPortal && !b.waveGravityChanged && !b.secondInputFired);
    assert(!b.rejectPortalSafety && !b.trackMovers && !b.sawMover);
    assert(!b.captureKiller && !b.killerSeen && !b.baseTouchedDown);
    assert(b.baseTouchTick == -1 && b.baseEscape == -1 && b.baseCrash == -1);
    assert(!b.firstOrb && !b.usedOrb && b.firstOrbTick == -1 && b.orbUsedTick == -1);
    assert(b.lastOrbTick == -1 && b.lastFirstOrbTick == -1);
    assert(!b.recordPath && b.pathHoldUntil == 0 && !b.usedThisAttempt);
    assert(b.stage == 8 && b.ticksAll == 48 && b.orbWindow == 64);
    assert(!b.assumeOrbs && b.smart && !b.fullState && b.learn);
    assert(b.temporaryBypass); // only key release / focus loss ends the override
    Buffer clean = b;
    attempt_state::reset(b);
    assert(b == clean); // idempotent across nested / repeated game reset paths

    // Resets from 0%, start positions, and checkpoints all get identical runtime
    // state, regardless of the previous run's timing phase or held input history.
    for (float x : {0.f, 90.f, 5800.f, 25000.f}) {
        for (float oldDt : {0.125f, 0.25f, 0.5f}) {
            Buffer restarted;
            restarted.tickStartX = x;
            restarted.tickLength = oldDt;
            attempt_state::reset(restarted);
            assert(restarted == clean);
        }
    }

    Player p1, p2;
    p2.m_holdingButtons[1] = true;
    attempt_state::syncInput(b, &p1, &p2);
    assert(!b.realInput && !b.appliedInput && !b.held1 && b.held2);
    assert(p1.m_holdingButtons.empty()); // non-mutating read
    p1.m_holdingButtons[1] = true;
    p2.m_holdingButtons[1] = false;
    attempt_state::syncInput(b, &p1, &p2);
    assert(b.realInput && b.appliedInput && b.held1 && !b.held2);
    attempt_state::syncInput(b, static_cast<Player const*>(nullptr), static_cast<Player const*>(nullptr));
    assert(!b.realInput && !b.appliedInput && !b.held1 && !b.held2);

    // The first actual step is used BEFORE any mid-tick input callback. With the
    // old averaging path 0.23 would become 0.248 after, not during, that first step.
    attempt_state::reset(b);
    attempt_state::observeStep(b, 0.23f);
    assert(b.haveTickLength && b.tickLength == 0.23f);
    attempt_state::observeStep(b, 0.24f);
    assert(std::abs(b.tickLength - 0.231f) < 1e-6f);
    attempt_state::observeStep(b, 0.5f);
    assert(b.tickLength == 0.5f); // time-warp / framerate changes replace the average
    for (float invalid : {0.f, -1.f, 2.f, std::numeric_limits<float>::quiet_NaN(),
             std::numeric_limits<float>::infinity()}) {
        attempt_state::observeStep(b, invalid);
        assert(b.tickLength == 0.5f);
    }
    for (float nextDt : {0.125f, 0.23f, 0.25f, 0.5f}) {
        attempt_state::reset(b);
        attempt_state::observeStep(b, nextDt);
        assert(b.tickLength == nextDt);
    }

    // GD resetLevelFromStart -> resetLevel -> loadFromCheckpoint can nest. Setup
    // input must not be resynced until the OUTERMOST original call is finished.
    int begins = 0, finishes = 0;
    p1.m_holdingButtons[1] = false;
    auto begin = [&] {
        ++begins;
        assert(b.restoreDepth == 1);
        attempt_state::reset(b);
        assert(b.restoreDepth == 1); // reset must not erase the nesting guard
    };
    auto finish = [&] {
        ++finishes;
        assert(b.restoreDepth == 0);
        attempt_state::syncInput(b, &p1, &p2);
    };
    {
        attempt_state::RestoreScope outer(b, begin, finish);
        assert(begins == 1 && finishes == 0 && b.restoreDepth == 1);
        {
            attempt_state::RestoreScope inner(b, begin, finish);
            assert(begins == 1 && b.restoreDepth == 2);
            p1.m_holdingButtons[1] = true;
        }
        assert(finishes == 0 && b.restoreDepth == 1);
        assert(!b.appliedInput); // do not sync halfway through restoring the player
    }
    assert(finishes == 1 && b.restoreDepth == 0 && b.appliedInput && b.realInput);
    assert(b.queue.empty() && b.rapid == 0 && b.sinceInput == 999);

    auto earlyReturn = [&] {
        attempt_state::RestoreScope restore(b, begin, finish);
        return; // includes PlayLayer::init failure / short-circuited resets
    };
    earlyReturn();
    assert(begins == 2 && finishes == 2 && b.restoreDepth == 0);
    try {
        attempt_state::RestoreScope restore(b, begin, finish);
        throw std::runtime_error("restore aborted");
    }
    catch (std::runtime_error const&) {}
    assert(begins == 3 && finishes == 3 && b.restoreDepth == 0);
}
