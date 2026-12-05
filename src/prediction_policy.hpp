#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>

// Policy values are in physics ticks; callers convert 240 Hz constants with st().
namespace prediction_policy {
    // Never reorder a pending input sequence. Otherwise let an intentional press on
    // an orb reach the game unchanged, regardless of the predicted outcome - unless
    // "orb timing" is on and the press may be re-timed inside that same orb.
    constexpr bool passOrbPress(bool down, bool touchingOrb, bool queueEmpty, bool retimeInOrb) {
        return down && touchingOrb && queueEmpty && !retimeInOrb;
    }

    template <typename T>
    constexpr bool sameOrb(T const* target, T const* used) {
        return target && target == used;
    }

    // v2.98: an orb counts as this press's click only when it fires at the press itself (a couple
    // of ticks of slack). A ghost that is still holding when it reaches a ring later activates it
    // then - that is not a click, and treating it as one hid every early orb press.
    constexpr bool orbFiresAtPress(int usedTick, int pressTick, int slack) {
        return usedTick >= 0 && usedTick <= pressTick + slack;
    }

    constexpr bool betterOrbFallback(bool enabled, bool sameTarget, int survival, int bestSurvival) {
        return enabled && sameTarget && survival > bestSurvival;
    }

    template <typename Player>
    bool invertedWave(Player const* p1, Player const* p2, bool dual) {
        return (p1 && p1->m_isDart && p1->m_isUpsideDown) ||
            (dual && p2 && p2->m_isDart && p2->m_isUpsideDown);
    }

    inline int waveSpamGap(int configuredGap, bool invertedWave, int invertedGap) {
        return invertedWave ? std::min(configuredGap, invertedGap) : configuredGap;
    }

    constexpr bool strictWaveRecovery(bool startedInverted, bool gravityChanged) {
        return startedInverted || gravityChanged;
    }

    inline int waveMinimumTurn(bool invertedWave, int normalMinimum, int invertedMinimum) {
        return invertedWave ? invertedMinimum : normalMinimum;
    }

    inline int waveEscape(bool invertedWave, int normalEscape, int invertedEscape) {
        return invertedWave ? invertedEscape : normalEscape;
    }

    // v2.94: on the ground a press is a jump, so a jump that works is only turned into an orb
    // click when the orb is this close (4 ticks = 1 frame) - there the press is already on the
    // orb in the real run and the jump is what misses it.
    constexpr int GROUND_ORB_REACH = 4;

    constexpr bool groundOrbIntent(int touchTick, int reach) {
        return touchTick >= 0 && touchTick <= reach;
    }

    // v2.94: wave gets a longer spam streak than the other modes (5 instead of 3): Tidal Wave
    // style spam was going straight to the game after 3 fast clicks, so the buffer stopped
    // helping exactly where the level is hardest.
    constexpr int spamStreak(bool wave, int base) {
        return wave ? base + 2 : base;
    }

    // v2.94: a ship input that already survives the whole look-ahead is left exactly where it
    // is. The half-tick "safe only at the exact spot" re-search is a cube / orb rule; applying
    // it to ship retimed straight-fly feathers that were fine and pushed the ship off its line.
    constexpr bool leaveSafeInput(bool ship, bool survivesLookahead) {
        return ship && survivesLookahead;
    }

    // v2.94: straight-fly tolerance. A recovered ship run that stays inside this vertical band
    // counts as level enough; the old 48 units (1.6 blocks) called normal feather recovery
    // "wobbly" and retimed taps that did not need it.
    inline float straightBand(bool mini) {
        return mini ? 60.f : 90.f;
    }

    // v2.95: an orb the press is already touching always belongs to the player, even on the
    // ground. v2.94 only reached this path for airborne presses ("ground jump is safe" returns
    // before the orb scan), so clicking an orb from a platform while the jump looked fine let
    // the raw click jump into the obstacle instead of firing the orb.
    constexpr bool pressOnOrb(int touchTick, bool queueEmpty) {
        return queueEmpty && touchTick == 0;
    }

    // v2.95: a timing inside the orb that does not clear the whole look-ahead is still a save
    // when the click you made is itself a death and this timing lives clearly longer - the
    // "nothing beats my click" pass-through that let an early orb click kill you. It must buy
    // at least ORB_RETIME_MARGIN over your click and reach the late-crash line (unless that
    // line is off), the same best-effort rule the main search uses.
    constexpr bool orbLateSave(int now, int ret, int horizon, int lateLine, int margin) {
        return now < horizon && ret > now + margin && (lateLine <= 0 || ret >= lateLine);
    }

    // v2.95: which tick inside the orb may be used instead of the click you made.
    //   full      - it clears the whole (longer) orb look-ahead
    //   late      - best effort: it lives clearly past your click and past the late-crash line,
    //               so the crash that is left belongs to the obstacle behind the orb
    //   retiming  - the click already used this orb and is being re-timed inside it
    //   needsFull - the tick is in the opportunistic deep part of the scan, or the mode requires
    //               a fully safe orb path (cube / robot / ship)
    //   dying     - the click you made is itself a death
    //   livesLong - it survives at least as long as that click (strictly longer for a re-time)
    // The rejection that mattered: a tick that lives clearly longer than a click that is itself a
    // death used to be thrown away unless it cleared everything, so the raw click - the one the
    // prediction already knows kills you - was passed straight to the game and the orb never
    // fired. That is the "nothing beats my click" report.
    constexpr bool orbPickUsable(bool usesOrb, bool retiming, bool full, bool late, bool needsFull, bool dying, bool livesLong) {
        if (!usesOrb) {
            return false;
        }
        if (full || late) {
            return true;
        }
        if (retiming) {
            return dying && livesLong;
        }
        if (needsFull || !dying) {
            return false;
        }
        return livesLong;
    }

    // v2.95: how much further than the orb pass the ghost looks for an orb chain. A press that
    // is early for a chain of two or three orbs needs the crash behind the last one to count as
    // "safe"; the old setting-sized look-ahead stopped before it, the orb path read safe and the
    // click was passed through unsaved.
    inline int orbChainLookahead(int horizon, int chain, int perOrb, int cap) {
        return chain > 0 ? std::min(horizon + chain * perOrb, cap) : horizon;
    }

    // All 19 Geometry Dash move / rotate trigger easing styles (matches EasingType 0..18).
    enum class EasingStyle : int {
        None = 0,
        EaseInOut = 1,
        EaseIn = 2,
        EaseOut = 3,
        ElasticInOut = 4,
        ElasticIn = 5,
        ElasticOut = 6,
        BounceInOut = 7,
        BounceIn = 8,
        BounceOut = 9,
        ExponentialInOut = 10,
        ExponentialIn = 11,
        ExponentialOut = 12,
        SineInOut = 13,
        SineIn = 14,
        SineOut = 15,
        BackInOut = 16,
        BackIn = 17,
        BackOut = 18,
    };

    // Cocos2d-x piecewise quadratic bounce curve used by BounceIn / BounceOut / BounceInOut.
    constexpr double bounceOutTime(double t) {
        if (t < 1.0 / 2.75) {
            return 7.5625 * t * t;
        }
        if (t < 2.0 / 2.75) {
            t -= 1.5 / 2.75;
            return 7.5625 * t * t + 0.75;
        }
        if (t < 2.5 / 2.75) {
            t -= 2.25 / 2.75;
            return 7.5625 * t * t + 0.9375;
        }
        t -= 2.625 / 2.75;
        return 7.5625 * t * t + 0.984375;
    }

    // The elastic family's period IS the easing rate: GameToolbox::getEasedAction passes the
    // rate straight into CCEaseElastic*::create(action, rate), and a rate of 0 is turned into
    // 2 before that. GD's default rate is 2, so a default elastic trigger has a period of 2 -
    // one wide, soft swing over the whole move (cocos' own 0.3 default is never used by the
    // game). That is why elastic in GD reads as "close to cubic" and why lowering the rate is
    // what makes the wobble more and more pronounced: a smaller period means more swings.
    constexpr double elasticPeriod(int style, double rate) {
        bool elastic = style >= static_cast<int>(EasingStyle::ElasticInOut) && style <= static_cast<int>(EasingStyle::ElasticOut);
        if (!elastic) {
            return 0.3;
        }
        return rate > 0.0 ? std::clamp(rate, 0.02, 100.0) : 2.0;
    }

    // Only the EaseIn / EaseOut / EaseInOut and Elastic styles read the rate at all.
    constexpr bool easingUsesRate(int style) {
        return style >= static_cast<int>(EasingStyle::EaseInOut) && style <= static_cast<int>(EasingStyle::ElasticOut);
    }

    // Evaluates GD's easing curve at normalized progress t in [0, 1] for any EasingStyle.
    inline double easedProgress(double t, int style, double rate = 2.0) {
        if (t <= 0.0) {
            return 0.0;
        }
        if (t >= 1.0) {
            return 1.0;
        }
        constexpr double pi = 3.14159265358979323846;
        constexpr double halfPi = 1.57079632679489661923;
        constexpr double twoPi = 6.28318530717958647692;
        double r = rate > 0.0 ? rate : 2.0;
        double p = elasticPeriod(style, rate);
        switch (static_cast<EasingStyle>(style)) {
            case EasingStyle::None:
            default:
                return t;
            case EasingStyle::EaseInOut: {
                double u = t * 2.0;
                return u < 1.0 ? 0.5 * std::pow(u, r) : 1.0 - 0.5 * std::pow(2.0 - u, r);
            }
            case EasingStyle::EaseIn:
               return std::pow(t, r);
            case EasingStyle::EaseOut:
                return std::pow(t, 1.0 / r);
            case EasingStyle::ElasticInOut: {
                double s = p / 4.0;
                double u = t * 2.0 - 1.0;
                if (u < 0.0) {
                    return -0.5 * std::pow(2.0, 10.0 * u) * std::sin((u - s) * twoPi / p);
                }
                return std::pow(2.0, -10.0 * u) * std::sin((u - s) * twoPi / p) * 0.5 + 1.0;
            }
            case EasingStyle::ElasticIn: {
                double s = p / 4.0;
                double u = t - 1.0;
                return -std::pow(2.0, 10.0 * u) * std::sin((u - s) * twoPi / p);
            }
            case EasingStyle::ElasticOut: {
                double s = p / 4.0;
                return std::pow(2.0, -10.0 * t) * std::sin((t - s) * twoPi / p) + 1.0;
            }
            case EasingStyle::BounceInOut:
                return t < 0.5
                    ? (1.0 - bounceOutTime(1.0 - t * 2.0)) * 0.5
                    : bounceOutTime(t * 2.0 - 1.0) * 0.5 + 0.5;
            case EasingStyle::BounceIn:
                return 1.0 - bounceOutTime(1.0 - t);
            case EasingStyle::BounceOut:
                return bounceOutTime(t);
            case EasingStyle::ExponentialInOut: {
                double u = t * 2.0;
                return u < 1.0
                    ? 0.5 * std::pow(2.0, 10.0 * (u - 1.0))
                    : 0.5 * (-std::pow(2.0, -10.0 * (u - 1.0)) + 2.0);
            }
            case EasingStyle::ExponentialIn:
                return std::pow(2.0, 10.0 * (t - 1.0));
            case EasingStyle::ExponentialOut:
                return -std::pow(2.0, -10.0 * t) + 1.0;
            case EasingStyle::SineInOut:
                return -0.5 * (std::cos(pi * t) - 1.0);
            case EasingStyle::SineIn:
                return -std::cos(t * halfPi) + 1.0;
            case EasingStyle::SineOut:
                return std::sin(t * halfPi);
            case EasingStyle::BackInOut: {
                constexpr double overshoot = 1.70158 * 1.525;
                double u = t * 2.0;
                if (u < 1.0) {
                    return 0.5 * (u * u * ((overshoot + 1.0) * u - overshoot));
                }
                u -= 2.0;
                return 0.5 * (u * u * ((overshoot + 1.0) * u + overshoot)) + 1.0;
            }
            case EasingStyle::BackIn: {
                constexpr double overshoot = 1.70158;
                return t * t * ((overshoot + 1.0) * t - overshoot);
            }
            case EasingStyle::BackOut: {
                constexpr double overshoot = 1.70158;
                double u = t - 1.0;
                return u * u * ((overshoot + 1.0) * u + overshoot) + 1.0;
            }
        }
    }

    inline double easedProgress(double t, EasingStyle style, double rate = 2.0) {
        return easedProgress(t, static_cast<int>(style), rate);
    }

    // Fraction of a command's total offset added between `elapsed` and `elapsed + steps * stepDt`.
    inline double easedDelta(double elapsed, double duration, double stepDt, int steps, int style, double rate = 2.0) {
        if (steps <= 0 || duration <= 0.0 || elapsed >= duration || stepDt <= 0.0) {
            return 0.0;
        }
        double t0 = std::clamp(elapsed / duration, 0.0, 1.0);
        double t1 = std::clamp((elapsed + steps * stepDt) / duration, 0.0, 1.0);
        return easedProgress(t1, style, rate) - easedProgress(t0, style, rate);
    }

    inline double easedDelta(double elapsed, double duration, double stepDt, int steps, EasingStyle style, double rate = 2.0) {
        return easedDelta(elapsed, duration, stepDt, steps, static_cast<int>(style), rate);
    }

    // Whether an object at (ox, oy) moving toward (endX, endY) can enter the player's
    // prediction corridor around (px, py). Fast movers starting far outside the 800u static
    // window are kept as long as their trajectory crosses the corridor.
    constexpr bool moverInReach(
        double ox, double oy,
        double endX, double endY,
        double px, double py,
        double behindMargin = 240.0,
        double aheadMargin = 900.0,
        double verticalMargin = 600.0
    ) {
        double minX = std::min(ox, endX);
        double maxX = std::max(ox, endX);
        if (maxX < px - behindMargin || minX > px + aheadMargin) {
            return false;
        }
        double minY = std::min(oy, endY);
        double maxY = std::max(oy, endY);
        if (maxY < py - verticalMargin || minY > py + verticalMargin) {
            return false;
        }
        return true;
    }

    // Whether a mover (or the segment it swept between prev and cur on this step) is close
    // enough to the ghost (gx, gy) to need a collision check, even if it started in another
    // 100x100 spatial section.
    constexpr bool moverNearGhost(
        double curX, double curY,
        double prevX, double prevY,
        double gx, double gy,
        double pad = 140.0
    ) {
        double minX = std::min(curX, prevX) - pad;
        double maxX = std::max(curX, prevX) + pad;
        if (gx < minX || gx > maxX) {
            return false;
        }
        double minY = std::min(curY, prevY) - pad;
        double maxY = std::max(curY, prevY) + pad;
        return gy >= minY && gy <= maxY;
    }

    // Fraction alpha in [0, 1] along the step segment (x0, y0) -> (x1, y1) where a fast mover
    // passes closest to the ghost (gx, gy).
    constexpr double closestSweepFraction(
        double x0, double y0,
        double x1, double y1,
        double gx, double gy
    ) {
        double dx = x1 - x0;
        double dy = y1 - y0;
        double lenSq = dx * dx + dy * dy;
        if (lenSq <= 1e-9) {
            return 1.0;
        }
        double proj = ((gx - x0) * dx + (gy - y0) * dy) / lenSq;
        return std::clamp(proj, 0.0, 1.0);
    }

    // An extremely fast mover that travels more than `minStepDist` in a single physics tick
    // can step completely across the ghost's hitbox between tick t and tick t + 1. Returns
    // true when an intermediate collision check at `closestSweepFraction` is needed.
    inline bool needsSweepCheck(
        double x0, double y0,
        double x1, double y1,
        double gx, double gy,
        double minStepDist = 18.0,
        double hitRadius = 72.0
    ) {
        double dx = x1 - x0;
        double dy = y1 - y0;
        if (dx * dx + dy * dy < minStepDist * minStepDist) {
            return false;
        }
        double alpha = closestSweepFraction(x0, y0, x1, y1, gx, gy);
        if (alpha <= 0.05 || alpha >= 0.95) {
            return false;
        }
        double cx = x0 + alpha * dx;
        double cy = y0 + alpha * dy;
        double ex = cx - gx;
        double ey = cy - gy;
        return ex * ex + ey * ey <= hitRadius * hitRadius;
    }

    struct EasedMoveCmd {
        int groupID = 0;
        double dx = 0.0;
        double dy = 0.0;
        double duration = 0.0;
        double elapsed = 0.0;
        int easingType = 0;
        double easingRate = 2.0;
        bool lockPlayerX = false;
        bool lockPlayerY = false;
        double moveModX = 1.0;
        double moveModY = 1.0;
        bool hasAppliedOffset = false;
        double appliedDx = 0.0;
        double appliedDy = 0.0;
        bool skipFirstStep = false;
    };

    struct EasedRotateCmd {
        int targetGroupID = 0;
        int centerGroupID = 0;
        double offsetDeg = 0.0;
        double duration = 0.0;
        double elapsed = 0.0;
        int easingType = 0;
        double easingRate = 2.0;
        bool lockObjectRotation = false;
        double centerX = 0.0;
        double centerY = 0.0;
        bool hasCenterPoint = false;
        bool hasAppliedDeg = false;
        double appliedDeg = 0.0;
        bool skipFirstStep = false;
    };

    constexpr void evalMoveCmd(
        EasedMoveCmd const& cmd,
        int steps,
        double stepDt,
        double playerDx,
        double playerDy,
        double& outDx,
        double& outDy
    ) {
        int effSteps = cmd.skipFirstStep ? std::max(0, steps - 1) : steps;
        double activeFrac = cmd.duration > 1e-6
            ? std::clamp((cmd.duration - cmd.elapsed) / std::max(1e-9, steps * stepDt), 0.0, 1.0)
            : 0.0;
        if (cmd.hasAppliedOffset) {
            if (effSteps <= 0) {
                outDx = cmd.lockPlayerX ? (playerDx * cmd.moveModX * activeFrac) : 0.0;
                outDy = cmd.lockPlayerY ? (playerDy * cmd.moveModY * activeFrac) : 0.0;
                return;
            }
            double t1 = cmd.duration > 1e-6 ? std::clamp((cmd.elapsed + effSteps * stepDt) / cmd.duration, 0.0, 1.0) : 1.0;
            double p1 = easedProgress(t1, cmd.easingType, cmd.easingRate);
            outDx = cmd.lockPlayerX ? (playerDx * cmd.moveModX * activeFrac) : (cmd.dx * p1 - cmd.appliedDx);
            outDy = cmd.lockPlayerY ? (playerDy * cmd.moveModY * activeFrac) : (cmd.dy * p1 - cmd.appliedDy);
            return;
        }
        double dp = easedDelta(cmd.elapsed, cmd.duration, stepDt, effSteps, cmd.easingType, cmd.easingRate);
        outDx = cmd.lockPlayerX ? (playerDx * cmd.moveModX * activeFrac) : (cmd.dx * dp);
        outDy = cmd.lockPlayerY ? (playerDy * cmd.moveModY * activeFrac) : (cmd.dy * dp);
    }

    constexpr double evalRotateCmdDeg(
        EasedRotateCmd const& cmd,
        int steps,
        double stepDt
    ) {
        int effSteps = cmd.skipFirstStep ? std::max(0, steps - 1) : steps;
        if (cmd.hasAppliedDeg) {
            if (effSteps <= 0) {
                return 0.0;
            }
            double t1 = cmd.duration > 1e-6 ? std::clamp((cmd.elapsed + effSteps * stepDt) / cmd.duration, 0.0, 1.0) : 1.0;
            double p1 = easedProgress(t1, cmd.easingType, cmd.easingRate);
            return cmd.offsetDeg * p1 - cmd.appliedDeg;
        }
        double dp = easedDelta(cmd.elapsed, cmd.duration, stepDt, effSteps, cmd.easingType, cmd.easingRate);
        return cmd.offsetDeg * dp;
    }

    struct MoverSample {
        double x = 0.0;
        double y = 0.0;
        double vx = 0.0;
        double vy = 0.0;
        double pvx = 0.0;
        double pvy = 0.0;
        double ppvx = 0.0;
        double ppvy = 0.0;
        double rotX = 0.0;
        double rotY = 0.0;
        double vrot = 0.0;
        double pvrot = 0.0;
        int movedSteps = 1;
        bool hasPivot = false;
        double pivotX = 0.0;
        double pivotY = 0.0;
        double pivotStepDeg = 0.0;
        double prevPivotStepDeg = 0.0;
    };

    struct MoverPose {
        double x = 0.0;
        double y = 0.0;
        double rotX = 0.0;
        double rotY = 0.0;
    };

    // How many steps a fitted motion family is trusted for. A fit from three samples is a
    // local guess about a global curve: an InOut inflection reverses its trend, a Bounce
    // impact drops its speed, so past a handful of steps the guess is worse than a straight
    // line. Move / rotate triggers never use this path at all - they are exact for the whole
    // duration (see EasedMoveCmd above).
    constexpr int FIT_HORIZON = 8;
    constexpr int FIT_HORIZON_LINEAR = 12;

    struct MoverState {
        double x = 0.0;
        double y = 0.0;
        double vx = 0.0;
        double vy = 0.0;
        double ux = 0.0;
        double uy = 0.0;
        double speed0 = 0.0;
        double turn = 0.0;
        double alongAccel = 0.0;
        double jerk = 0.0;
        double geomRatio = 0.0;
        int accelSteps = 0;
        bool stopsAtEnd = false;
        double rotX = 0.0;
        double rotY = 0.0;
        double vrot = 0.0;
        double arot = 0.0;
        int rotAccelSteps = 0;
        bool rotStopsAtEnd = false;
        bool hasPivot = false;
        double pivotX = 0.0;
        double pivotY = 0.0;
        double pivotStepDeg = 0.0;
        double pivotAccelDeg = 0.0;
        int pivotAccelSteps = 0;
        bool pivotStopsAtEnd = false;
        std::array<EasedMoveCmd, 4> moveCmds {};
        int moveCmdCount = 0;
        bool hasRotateCmd = false;
        EasedRotateCmd rotateCmd {};
        std::array<EasedMoveCmd, 2> centerMoveCmds {};
        int centerMoveCmdCount = 0;
    };

    inline MoverState buildMoverState(MoverSample const& s) {
        constexpr double pi = 3.14159265358979323846;
        constexpr double twoPi = 6.28318530717958647692;

        MoverState m {};
        m.x = s.x;
        m.y = s.y;
        m.vx = s.vx;
        m.vy = s.vy;
        m.rotX = s.rotX;
        m.rotY = s.rotY;
        m.vrot = s.vrot;

        // Spin easing (speeding up or slowing down rotation).
        if (std::abs(s.vrot) > 1e-4 && std::abs(s.pvrot) > 1e-4) {
            double dr = std::remainder(s.vrot - s.pvrot, 360.0);
            if (std::abs(dr) > 1e-3) {
                m.arot = dr;
                if (dr * s.vrot < 0.0) {
                    m.rotAccelSteps = static_cast<int>(std::clamp(std::floor(std::abs(s.vrot / dr)), 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                    m.rotStopsAtEnd = true;
                }
                else {
                    m.rotAccelSteps = static_cast<int>(std::clamp(2.0 * std::abs(s.vrot / dr), 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                    m.rotStopsAtEnd = false;
                }
            }
        }

        // Explicit pivot rotation from rotateObjects.
        if (s.hasPivot && std::abs(s.pivotStepDeg) > 1e-4) {
            m.hasPivot = true;
            m.pivotX = s.pivotX;
            m.pivotY = s.pivotY;
            m.pivotStepDeg = s.pivotStepDeg;
            if (std::abs(s.prevPivotStepDeg) > 1e-4) {
                double dw = s.pivotStepDeg - s.prevPivotStepDeg;
                if (std::abs(dw) > 1e-4) {
                    m.pivotAccelDeg = dw;
                    if (dw * s.pivotStepDeg < 0.0) {
                        m.pivotAccelSteps = static_cast<int>(std::clamp(std::floor(std::abs(s.pivotStepDeg / dw)), 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                        m.pivotStopsAtEnd = true;
                    }
                    else {
                        m.pivotAccelSteps = static_cast<int>(std::clamp(2.0 * std::abs(s.pivotStepDeg / dw), 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                        m.pivotStopsAtEnd = false;
                    }
                }
            }
        }

        double speed0 = std::hypot(s.vx, s.vy);
        m.speed0 = speed0;
        if (speed0 <= 1e-6) {
            return m;
        }
        m.ux = s.vx / speed0;
        m.uy = s.vy / speed0;

        double speed1 = std::hypot(s.pvx, s.pvy);
        if (speed1 <= 1e-6) {
            return m;
        }

        double rawTurn = std::remainder(std::atan2(s.vy, s.vx) - std::atan2(s.pvy, s.pvx), twoPi);
        bool reversed1D = std::abs(std::abs(rawTurn) - pi) < 0.2;
        if (!reversed1D && std::abs(rawTurn) > 1e-4 && std::abs(rawTurn) < 2.4) {
            m.turn = rawTurn;
        }

        // Signed longitudinal velocities along the path (or along the 1D line across reversals).
        double s0 = speed0;
        double s1 = (m.turn != 0.0) ? speed1 : (s.pvx * m.ux + s.pvy * m.uy);
        double a0 = s0 - s1;

        double speed2 = std::hypot(s.ppvx, s.ppvy);
        bool havePrev2 = speed2 > 1e-6;
        if (havePrev2 && m.turn == 0.0) {
            double cross2 = std::abs(s.ppvx * m.uy - s.ppvy * m.ux);
            if (cross2 > 0.15 * speed2) {
                havePrev2 = false;
            }
        }

        if (havePrev2) {
            double s2 = (m.turn != 0.0) ? speed2 : (s.ppvx * m.ux + s.ppvy * m.uy);
            double a1 = s1 - s2;
            double j = a0 - a1;

            // Geometric / exponential progression (ExponentialIn / ExponentialOut).
            if (s0 > 1e-6 && s1 > 1e-6 && s2 > 1e-6) {
                double r0 = s0 / s1;
                double r1 = s1 / s2;
                bool bothDecay = r0 < 0.995 && r1 < 0.995 && r0 > 0.05 && r1 > 0.05;
                // real exponential curves grow by a modest, constant factor per step; a large "ratio"
                // from three samples is just a curve steepening (EaseIn), not an exponential
                bool bothGrow = r0 > 1.005 && r1 > 1.005 && r0 < 1.8 && r1 < 1.8;
                if ((bothDecay || bothGrow) &&
                    std::abs(r0 - r1) / std::max(r0, r1) < 0.04 &&
                    std::abs(j) > 0.04 * std::abs(a0)) {
                    m.geomRatio = r0;
                    if (bothGrow) {
                        // bound: a fitted curve is only trustworthy for a handful of steps
                        m.accelSteps = static_cast<int>(std::clamp(std::log(3.5) / std::log(r0), 1.0, static_cast<double>(FIT_HORIZON)));
                    }
                    return m;
                }
            }

            // Cubic deceleration: a slowdown that is getting stronger every step and is
            // already below the speed it came in with (the second half of InOut, an ease-out
            // running out of speed, a BackOut landing). Only this direction of the fit is
            // worth following: it ends at rest, which is where the object really ends up.
            //
            // The accelerations-upward cases (BackIn / BounceIn wind-ups, Elastic pulling
            // back, back-and-forth Bounce) are deliberately NOT extrapolated cubically - from
            // three samples that reversal point is a guess, and guessing it wrong put moving
            // spikes up to 2000 units away from where the level has them. They fall through to
            // a bounded linear fit (or a constant velocity) below. Nothing is lost for real
            // triggers: every move / rotate trigger hands over its exact command above.
            double scale = std::max({ s0, std::abs(s1), std::abs(s2) });
            if (std::abs(j) > 1e-4 * scale && j < 0.0 && a0 <= 0.0 && a1 <= 0.0) {
                m.alongAccel = a0;
                m.jerk = j;
                double b = a0 + 0.5 * j;
                double disc = std::max(0.0, b * b - 2.0 * j * s0);
                double kZero = (-b - std::sqrt(disc)) / j;
                m.accelSteps = static_cast<int>(std::clamp(std::floor(kZero), 1.0, static_cast<double>(FIT_HORIZON)));
                m.stopsAtEnd = true;
                return m;
            }
        }

        // Constant acceleration / deceleration over a bounded horizon (EaseIn / EaseOut /
        // Sine, and anything that fits no curve better than a line). A deceleration that runs
        // out of speed comes to rest; an acceleration keeps its last fitted speed afterwards.
        if (std::abs(a0) > 1e-4 * std::max(1.0, s0)) {
            m.alongAccel = a0;
            if (a0 < 0.0) {
                m.accelSteps = static_cast<int>(std::clamp(std::floor(s0 / -a0), 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                m.stopsAtEnd = true;
            }
            else {
                m.accelSteps = static_cast<int>(std::clamp(2.0 * s0 / a0, 1.0, static_cast<double>(FIT_HORIZON_LINEAR)));
                m.stopsAtEnd = false;
            }
        }
        return m;
    }

    inline double step1DDistance(MoverState const& m, int steps) {
        if (steps <= 0 || m.speed0 <= 1e-6) {
            return 0.0;
        }
        if (m.geomRatio > 0.0) {
            if (m.geomRatio < 1.0) {
                return m.speed0 * m.geomRatio * (1.0 - std::pow(m.geomRatio, steps)) / (1.0 - m.geomRatio);
            }
            // growing: follow the ratio for a few steps, then hold that speed (see the fit
            // horizons - a compounding exponential is meaningless dozens of ticks out)
            int n = std::min(steps, std::clamp(m.accelSteps, 1, FIT_HORIZON));
            double geomSum = m.speed0 * m.geomRatio * (std::pow(m.geomRatio, n) - 1.0) / (m.geomRatio - 1.0);
            double termV = m.speed0 * std::pow(m.geomRatio, n);
            return geomSum + termV * static_cast<double>(steps - n);
        }
        if (m.jerk != 0.0 && m.accelSteps > 0) {
            int n = std::min(steps, m.accelSteps);
            double dn = static_cast<double>(n);
            double cubicDist = dn * m.speed0 +
                0.5 * dn * (dn + 1.0) * m.alongAccel +
                (dn * (dn + 1.0) * (dn + 2.0) / 6.0) * m.jerk;
            // The fit is fitted to come to rest at the horizon, so it simply stops there.
            return cubicDist;
        }
        if (m.accelSteps > 0 && m.alongAccel != 0.0) {
            int n = std::min(steps, m.accelSteps);
            double dn = static_cast<double>(n);
            double grown = n * m.speed0 + m.alongAccel * 0.5 * dn * (dn + 1.0);
            if (steps <= n) {
                return grown;
            }
            if (m.stopsAtEnd) {
                // a deceleration that ran the object down to a stop: it stays stopped
                return grown;
            }
            // Past the fitted window the curve is unknown. Keep the speed the object had
            // after those few steps; letting a positive acceleration keep compounding for
            // dozens of ticks sent movers hundreds of units off in testing.
            double heldV = m.speed0 + m.accelSteps * m.alongAccel;
            return grown + heldV * static_cast<double>(steps - n);
        }
        return m.speed0 * steps;
    }

    inline double stepSpinDelta(MoverState const& m, int steps) {
        if (steps <= 0 || m.vrot == 0.0) {
            return 0.0;
        }
        if (m.rotAccelSteps > 0 && m.arot != 0.0) {
            int n = std::min(steps, m.rotAccelSteps);
            double dn = static_cast<double>(n);
            double grow = 0.5 * dn * (dn + 1.0);
            if (m.rotStopsAtEnd) {
                return m.vrot * dn + m.arot * grow;
            }
            return m.vrot * steps + m.arot * (grow + dn * static_cast<double>(steps - n));
        }
        return m.vrot * steps;
    }

    inline MoverPose stepMoverState(
        MoverState const& m,
        int steps,
        double stepDt = 1.0 / 240.0,
        double playerDx = 0.0,
        double playerDy = 0.0
    ) {
        if (steps <= 0) {
            return { m.x, m.y, m.rotX, m.rotY };
        }
        constexpr double degToRad = 3.14159265358979323846 / 180.0;

        // Exact active Move / Rotate command prediction (supports all 19 GD EasingStyle curves).
        if (m.hasRotateCmd || m.moveCmdCount > 0) {
            double px = m.x;
            double py = m.y;
            double rx = m.rotX;
            double ry = m.rotY;

            if (m.hasRotateCmd) {
                double dDeg = evalRotateCmdDeg(m.rotateCmd, steps, stepDt);
                if (m.rotateCmd.hasCenterPoint) {
                    double cdx = 0.0;
                    double cdy = 0.0;
                    for (int i = 0; i < m.centerMoveCmdCount; ++i) {
                        double cmdDx = 0.0;
                        double cmdDy = 0.0;
                        evalMoveCmd(m.centerMoveCmds[i], steps, stepDt, playerDx, playerDy, cmdDx, cmdDy);
                        cdx += cmdDx;
                        cdy += cmdDy;
                    }
                    double relX = px - m.rotateCmd.centerX;
                    double relY = py - m.rotateCmd.centerY;
                    double rad = -dDeg * degToRad;
                    double cs = std::cos(rad);
                    double sn = std::sin(rad);
                    px = m.rotateCmd.centerX + cdx + relX * cs - relY * sn;
                    py = m.rotateCmd.centerY + cdy + relX * sn + relY * cs;
                }
                if (!m.rotateCmd.lockObjectRotation) {
                    rx += dDeg;
                    ry += dDeg;
                }
            }

            for (int i = 0; i < m.moveCmdCount; ++i) {
                double cmdDx = 0.0;
                double cmdDy = 0.0;
                evalMoveCmd(m.moveCmds[i], steps, stepDt, playerDx, playerDy, cmdDx, cmdDy);
                px += cmdDx;
                py += cmdDy;
            }

            if (!m.hasRotateCmd && m.vrot != 0.0) {
                double spun = stepSpinDelta(m, steps);
                rx += spun;
                ry += spun;
            }
            return { px, py, rx, ry };
        }

        double px = m.x;
        double py = m.y;
        double spun = stepSpinDelta(m, steps);
        double rx = m.rotX + spun;
        double ry = m.rotY + spun;

        if (m.hasPivot && std::abs(m.pivotStepDeg) > 1e-4) {
            double totalDeg = m.pivotStepDeg * steps;
            if (m.pivotAccelSteps > 0 && m.pivotAccelDeg != 0.0) {
                int n = std::min(steps, m.pivotAccelSteps);
                double dn = static_cast<double>(n);
                double grow = 0.5 * dn * (dn + 1.0);
                if (m.pivotStopsAtEnd) {
                    totalDeg = m.pivotStepDeg * dn + m.pivotAccelDeg * grow;
                }
                else {
                    totalDeg = m.pivotStepDeg * steps + m.pivotAccelDeg * (grow + dn * static_cast<double>(steps - n));
                }
            }
            double relX = m.x - m.pivotX;
            double relY = m.y - m.pivotY;
            double rad = -totalDeg * degToRad;
            double cs = std::cos(rad);
            double sn = std::sin(rad);
            px = m.pivotX + relX * cs - relY * sn;
            py = m.pivotY + relX * sn + relY * cs;
            return { px, py, rx, ry };
        }

        double dist = step1DDistance(m, steps);
        if (m.turn != 0.0 && m.speed0 > 1e-6) {
            // A steady turn: the steps are laid along the turning direction, for a bounded
            // number of steps. Past that the turn is a local guess (curves straighten out, a
            // path can leave its circle), so the rest of the distance goes straight on along
            // the heading it reached - never back around a circle it may not be on.
            // The sum of the per-step vectors rho^k * v is exactly where the object is k
            // steps along the circle (each link already has the length of one real step).
            int n = std::min(steps, FIT_HORIZON_LINEAR);
            double turnedDist = (n >= steps) ? dist : dist * static_cast<double>(n) / static_cast<double>(steps);
            double effSteps = turnedDist / m.speed0;
            std::complex<double> v { m.vx, m.vy };
            auto rho = std::polar(1.0, m.turn);
            auto moved = v * rho * (1.0 - std::pow(rho, effSteps)) / (1.0 - rho);
            px = m.x + moved.real();
            py = m.y + moved.imag();
            if (n < steps) {
                // past the turn window: carry on along the heading it reached
                double heading = std::atan2(m.vy, m.vx) + m.turn * static_cast<double>(n);
                px += std::cos(heading) * (dist - turnedDist);
                py += std::sin(heading) * (dist - turnedDist);
            }
        }
        else {
            px = m.x + m.ux * dist;
            py = m.y + m.uy * dist;
        }
        return { px, py, rx, ry };
    }

}

