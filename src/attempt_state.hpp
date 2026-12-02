#pragma once

#include "player_input_state.hpp"
#include <cmath>
#include <utility>

namespace attempt_state {
    // Runtime state only. Never change the user's stage, settings or learned data
    // when GD restarts, switches start positions, or restores a checkpoint.
    template <typename Buffer>
    void reset(Buffer& b) {
        b.queue.clear();
        b.shift = 0;
        b.releaseShift = 0;
        b.orbQueue = false;
        b.orbPending.clear();
        b.realInput = b.appliedInput = false;
        b.held1 = b.held2 = false;
        b.isPlayer1 = true;
        b.sinceInput = 999;
        b.rapid = 0;
        b.correctionQuiet = 0;
        b.manualGroundBlocked = false;
        b.shipTapStreak = 0;
        b.lastShipTapDown = b.shipStraight = false;
        b.auto1 = b.auto2 = false;
        b.autoAt1 = b.autoAt2 = -1;
        b.autoReleased = b.autoDash = false;
        b.firstStep = 1.f;
        b.tickLength = 0.25f;
        b.haveTickLength = false;
        b.tickStartX = b.tickDx = 0.f;
        b.inRealUpdate = false;
        b.ghostShiftX = 0.f;
        b.skipPress = false;
        b.retapAt = -1;
        b.orbClickDelay = 0;
        b.orbClick = b.assumeOrbs;
        b.fullOrbHorizon = false;
        b.orbWasTiming = b.orbWasGround = b.orbFragile = false;
        b.orbNowRet = 0;
        b.ghostDied = b.ghostHitPortal = false;
        b.waveGravityChanged = b.secondInputFired = false;
        b.rejectPortalSafety = false;
        b.trackMovers = b.sawMover = false;
        b.captureKiller = b.killerSeen = false;
        b.baseTouchedDown = false;
        b.baseTouchTick = b.baseEscape = b.baseCrash = -1;
        b.firstOrb = b.usedOrb = nullptr;
        b.firstOrbTick = b.orbUsedTick = b.lastOrbTick = b.lastFirstOrbTick = -1;
        b.recordPath = nullptr;
        b.pathHoldUntil = 0;
        b.usedThisAttempt = false;
    }

    // The first step after a restore is authoritative. Sampling it only AFTER
    // PlayerObject::update left mid-tick inputs using the previous start's dt.
    template <typename Buffer>
    void observeStep(Buffer& b, float dt) {
        if (!(dt > 0.001f && dt < 2.f)) {
            return;
        }
        float previous = b.tickLength;
        b.tickLength = b.haveTickLength && previous > 0.f && std::abs(dt - previous) < previous * 0.3f
            ? previous * 0.9f + dt * 0.1f : dt;
        b.haveTickLength = true;
    }

    template <typename Buffer, typename Player>
    void syncInput(Buffer& b, Player const* p1, Player const* p2) {
        b.held1 = player_input_state::jumpHeld(p1);
        b.held2 = player_input_state::jumpHeld(p2);
        b.realInput = b.appliedInput = b.held1;
    }

    // GD nests checkpoint loads / resetLevel inside other restart paths. Clear
    // once before the outer restore and resync only AFTER all restored state is
    // installed, never in the middle of resetting the real players.
    template <typename Buffer, typename Begin, typename Finish>
    class RestoreScope {
        Buffer& m_buffer;
        Finish m_finish;
    public:
        RestoreScope(Buffer& buffer, Begin begin, Finish finish)
          : m_buffer(buffer), m_finish(std::move(finish)) {
            if (m_buffer.restoreDepth++ == 0) {
                begin();
            }
        }
        RestoreScope(RestoreScope const&) = delete;
        RestoreScope& operator=(RestoreScope const&) = delete;
        ~RestoreScope() {
            if (--m_buffer.restoreDepth == 0) {
                m_finish();
            }
        }
    };
}
