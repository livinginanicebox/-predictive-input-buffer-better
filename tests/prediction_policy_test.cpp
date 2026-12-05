#include "../src/prediction_policy.hpp"
#include <cassert>

struct Player {
    bool m_isDart;
    bool m_isUpsideDown;
};

int main2();

int main() {
    using namespace prediction_policy;
    assert(passOrbPress(true, true, true, false));
    assert(!passOrbPress(false, true, true, false));
    assert(!passOrbPress(true, false, true, false));
    assert(!passOrbPress(true, true, false, false)); // keep pending inputs ordered
    // v2.86 "orb timing": a press inside an orb is re-timed instead of passed through.
    assert(!passOrbPress(true, true, true, true));
    int orb1 = 1, orb2 = 2;
    assert(sameOrb(&orb1, &orb1));
    assert(!sameOrb(&orb1, &orb2));
    assert(!sameOrb(static_cast<int*>(nullptr), static_cast<int*>(nullptr)));
    assert(betterOrbFallback(true, true, 5, -1)); // unsafe can still activate the intended orb
    assert(!betterOrbFallback(true, false, 100, -1)); // never switch targets
    assert(!betterOrbFallback(false, true, 5, -1));
    assert(!betterOrbFallback(true, true, 5, 5));

    Player uprightWave{true, false};
    Player invertedWavePlayer{true, true};
    Player invertedCube{false, true};
    assert(!invertedWave(&uprightWave, &invertedWavePlayer, false));
    assert(invertedWave(&uprightWave, &invertedWavePlayer, true));
    assert(invertedWave(&invertedWavePlayer, &uprightWave, false));
    assert(!invertedWave(&invertedCube, &uprightWave, true));
    assert(!invertedWave(static_cast<Player*>(nullptr), &uprightWave, true));

    assert(waveSpamGap(16, false, 6) == 16);
    assert(waveSpamGap(16, true, 6) == 6);
    assert(waveSpamGap(4, true, 6) == 4); // respect a smaller user setting
    assert(waveMinimumTurn(false, 6, 12) == 6);
    assert(waveMinimumTurn(true, 6, 12) == 12);
    assert(waveEscape(false, 16, 24) == 16);
    assert(waveEscape(true, 16, 24) == 24);
    assert(!strictWaveRecovery(false, false));
    assert(strictWaveRecovery(true, false));
    assert(strictWaveRecovery(false, true));
    assert(strictWaveRecovery(true, true));
    return main2();
}

// v2.94: ground orb intent, ship spam exemption, wave spam streak, ship straight band.
int main2() {
    using namespace prediction_policy;
    assert(groundOrbIntent(3, GROUND_ORB_REACH));
    assert(!groundOrbIntent(5, GROUND_ORB_REACH));
    assert(!groundOrbIntent(-1, GROUND_ORB_REACH));
    assert(spamStreak(true, 3) == 5);
    assert(spamStreak(false, 3) == 3);
    assert(leaveSafeInput(true, true));
    assert(!leaveSafeInput(true, false));
    assert(!leaveSafeInput(false, true));
    // v2.94: the old 48-unit band retimed ordinary feather recovery as "wobbly".
    assert(straightBand(true) < straightBand(false));
    assert(straightBand(true) >= 60.f);
    assert(straightBand(false) >= 90.f);

    // v2.95: an orb the press is already touching belongs to the player, on the ground too,
    // and a timing inside the orb that lives clearly past a dying click is a save.
    assert(passOrbPress(true, true, true, false));
    // ...but a ground press standing in an orb does not: it is a jump, so it gets predicted
    // (passOrbPress is called with the touched-orb flag cleared for it).
    assert(!passOrbPress(true, false, true, false));
    assert(pressOnOrb(0, true));
    assert(!pressOnOrb(0, false));   // a queued input must keep its order
    assert(!pressOnOrb(3, true));
    assert(orbLateSave(10, 60, 200, 0, 20));      // late line off: just must live longer
    assert(!orbLateSave(10, 25, 200, 0, 20));     // not clearly longer than the click
    assert(orbLateSave(10, 95, 200, 90, 20));     // past the late-crash line
    assert(!orbLateSave(10, 80, 200, 90, 20));    // dies at the orb itself
    assert(!orbLateSave(200, 300, 200, 0, 20));   // the click already cleared: nothing to save
    // full clear is always usable; a dying click + a clearly later tick is the v2.95 fix
    assert(orbPickUsable(true, false, true, false, true, true, false));
    assert(orbPickUsable(true, false, false, true, true, true, false));   // late save, cube too
    assert(orbPickUsable(true, false, false, true, false, true, false));  // late save, other modes
    assert(!orbPickUsable(false, false, false, true, false, true, false)); // never a non-orb tick
    assert(!orbPickUsable(true, false, false, false, true, true, true));   // needs full: no
    assert(!orbPickUsable(true, false, false, false, false, false, true)); // working click stays
    assert(orbPickUsable(true, false, false, false, false, true, true));   // dying click, lives as long
    // v2.92: a re-time only needs to live longer, whatever the mode needs for a fresh press
    assert(orbPickUsable(true, true, false, false, false, true, true));
    assert(!orbPickUsable(true, true, false, false, false, true, false));
    assert(orbPickUsable(true, true, false, true, false, true, false));    // late line saves it
    assert(orbChainLookahead(142, 0, 24, 260) == 142);
    assert(orbChainLookahead(142, 1, 24, 260) == 166);
    assert(orbChainLookahead(142, 4, 24, 260) == 238);
    assert(orbChainLookahead(240, 4, 24, 260) == 260);  // capped for big stages

    auto near = [](double a, double b, double eps = 1e-6) {
        return std::abs(a - b) <= eps;
    };

    // All 19 GD easing styles: endpoints [0, 1], symmetry of *InOut at t = 0.5, and shape.
    for (int style = 0; style <= 18; ++style) {
        assert(near(easedProgress(0.0, style), 0.0));
        assert(near(easedProgress(-0.5, style), 0.0));
        assert(near(easedProgress(1.0, style), 1.0));
        assert(near(easedProgress(1.5, style), 1.0));
    }
    for (EasingStyle io : {
        EasingStyle::EaseInOut,
        EasingStyle::ElasticInOut,
        EasingStyle::BounceInOut,
        EasingStyle::ExponentialInOut,
        EasingStyle::SineInOut,
        EasingStyle::BackInOut,
    }) {
        assert(near(easedProgress(0.5, io), 0.5));
        assert(near(easedProgress(0.25, io) + easedProgress(0.75, io), 1.0));
    }

    // Polynomial EaseIn / EaseOut / EaseInOut with custom rates.
    assert(near(easedProgress(0.5, EasingStyle::None), 0.5));
    assert(near(easedProgress(0.5, EasingStyle::EaseIn, 2.0), 0.25));
    assert(near(easedProgress(0.5, EasingStyle::EaseIn, 3.0), 0.125));
    assert(near(easedProgress(0.25, EasingStyle::EaseOut, 2.0), 0.5));
    assert(near(easedProgress(0.25, EasingStyle::EaseInOut, 2.0), 0.125));
    assert(near(easedProgress(0.75, EasingStyle::EaseInOut, 2.0), 0.875));

    // Sine, Exponential, Back, Bounce, Elastic characteristic properties.
    assert(near(easedProgress(0.5, EasingStyle::SineIn), 1.0 - std::sqrt(0.5)));
    assert(near(easedProgress(0.5, EasingStyle::SineOut), std::sqrt(0.5)));
    assert(near(easedProgress(0.5, EasingStyle::ExponentialIn), std::pow(2.0, -5.0)));
    assert(near(easedProgress(0.5, EasingStyle::ExponentialOut), 1.0 - std::pow(2.0, -5.0)));
    assert(easedProgress(0.35, EasingStyle::BackIn) < 0.0);    // pulls backward before shooting forward
    assert(easedProgress(0.65, EasingStyle::BackOut) > 1.0);   // overshoots 1.0 before settling back
    assert(easedProgress(0.15, EasingStyle::BackInOut) < 0.0);
    assert(easedProgress(0.85, EasingStyle::BackInOut) > 1.0);
    assert(near(easedProgress(1.0 / 2.75, EasingStyle::BounceOut), 1.0)); // first bounce impact
    assert(near(easedProgress(1.5 / 2.75, EasingStyle::BounceOut), 0.75)); // first bounce apex
    assert(near(easedProgress(1.0 - 1.5 / 2.75, EasingStyle::BounceIn), 0.25));
    assert(easedProgress(0.15, EasingStyle::ElasticOut) > 1.0); // elastic overshoot
    assert(easedProgress(0.30, EasingStyle::ElasticOut) < 1.0); // elastic undershoot
    assert(easedProgress(0.85, EasingStyle::ElasticIn) < 0.0);

    // Command-based mover prediction across all 19 easing styles, including clamping at duration.
    for (int style = 0; style <= 18; ++style) {
        MoverSample sample {};
        sample.x = 100.0;
        sample.y = 200.0;
        MoverState st = buildMoverState(sample);
        st.moveCmds[0] = EasedMoveCmd { 1, 300.0, -120.0, 0.5, 0.1, style, 2.5 };
        st.moveCmdCount = 1;

        double dt = 1.0 / 240.0;
        auto p0 = stepMoverState(st, 0, dt);
        assert(near(p0.x, 100.0) && near(p0.y, 200.0));

        auto p12 = stepMoverState(st, 12, dt);
        double expectedDp = easedProgress((0.1 + 12.0 * dt) / 0.5, style, 2.5) - easedProgress(0.1 / 0.5, style, 2.5);
        assert(near(p12.x, 100.0 + 300.0 * expectedDp));
        assert(near(p12.y, 200.0 - 120.0 * expectedDp));

        // Past the command's duration (200 steps > remaining 0.4s = 96 steps), it stops at t = 1.0.
        auto pEnd = stepMoverState(st, 200, dt);
        double totalRemainingDp = 1.0 - easedProgress(0.1 / 0.5, style, 2.5);
        assert(near(pEnd.x, 100.0 + 300.0 * totalRemainingDp));
        assert(near(pEnd.y, 200.0 - 120.0 * totalRemainingDp));
    }

    // Eased Rotate command around a moving center object.
    {
        MoverSample sample {};
        sample.x = 200.0;
        sample.y = 100.0;
        sample.rotX = 15.0;
        sample.rotY = 15.0;
        MoverState st = buildMoverState(sample);
        st.hasRotateCmd = true;
        st.rotateCmd = EasedRotateCmd {
            10, 20, 180.0, 1.0, 0.0, static_cast<int>(EasingStyle::SineInOut), 2.0, false, 100.0, 100.0, true
        };
        st.centerMoveCmds[0] = EasedMoveCmd { 20, 50.0, 0.0, 1.0, 0.0, static_cast<int>(EasingStyle::None), 2.0 };
        st.centerMoveCmdCount = 1;

        // Halfway through SineInOut (120 ticks at 1/240s = 0.5s), progress is 0.5 -> +90 deg clockwise
        // around (100 + 25, 100) = (125, 100). Starting from (100 + 100, 100), +90 deg clockwise lands at (125, 0).
        auto mid = stepMoverState(st, 120, 1.0 / 240.0);
        assert(near(mid.x, 125.0, 1e-4));
        assert(near(mid.y, 0.0, 1e-4));
        assert(near(mid.rotX, 105.0, 1e-4));
        assert(near(mid.rotY, 105.0, 1e-4));
    }

    // Kinematic fast-mover & easing tests:
    // 1. First-tick detection of an extremely fast object (120 units/tick).
    {
        MoverSample fast {};
        fast.x = 500.0;
        fast.y = 800.0;
        fast.vx = 0.0;
        fast.vy = -120.0;
        fast.movedSteps = 1;
        MoverState st = buildMoverState(fast);
        auto p5 = stepMoverState(st, 5);
        assert(near(p5.x, 500.0) && near(p5.y, 200.0));
    }

    // 2. Early steps of EaseIn(2) and EaseIn(3) where speed ratio is >= 2.0 (3.0 and 7.0),
    //    which the old (ratio < 2.0) filter rejected.
    {
        MoverSample easeIn2 {};
        easeIn2.x = 4.0;
        easeIn2.vx = 3.0;   // step 2 of t^2: 4 - 1 = 3
        easeIn2.pvx = 1.0;  // step 1 of t^2: 1 - 0 = 1 (ratio = 3.0)
        easeIn2.movedSteps = 2;
        MoverState st = buildMoverState(easeIn2);
        assert(st.accelSteps > 0 && st.alongAccel > 0.0);
        auto p3 = stepMoverState(st, 3); // step 2 + 3 = step 5 of t^2 -> 5^2 = 25
        assert(near(p3.x, 25.0));
    }

    // 3. Fast EaseOut deceleration with ratio <= 0.5 stops cleanly at rest with zero post-stop drift.
    {
        MoverSample easeOut {};
        easeOut.x = 90.0;
        easeOut.vx = 2.0;
        easeOut.pvx = 6.0; // a0 = -4.0, ratio = 0.333 <= 0.5
        easeOut.movedSteps = 2;
        MoverState st = buildMoverState(easeOut);
        assert(st.stopsAtEnd);
        auto p10 = stepMoverState(st, 10);
        auto p60 = stepMoverState(st, 60);
        assert(near(p10.x, p60.x)); // completely stopped, no truncation creep
    }

    // 4. ExponentialOut and ExponentialIn geometric progression from 3 step samples.
    {
        MoverSample expOut {};
        expOut.x = 100.0;
        expOut.ppvx = 16.0;
        expOut.pvx = 8.0;
        expOut.vx = 4.0; // constant geometric ratio r = 0.5
        expOut.movedSteps = 3;
        MoverState st = buildMoverState(expOut);
        assert(near(st.geomRatio, 0.5));
        // Infinite geometric sum after vx=4 is 4 * (0.5 + 0.25 + 0.125 + ...) = 4.0 -> approaches 104.0
        auto p20 = stepMoverState(st, 20);
        assert(near(p20.x, 104.0, 1e-4));
    }

    // 5. Cubic BackIn wind-up: even while position, velocity, and acceleration are all negative
    //    (moving backward), 3-step jerk predicts the turnaround to +1.0 at step 10.
    {
        auto backPos = [](int k) {
            return easedProgress(k / 10.0, EasingStyle::BackIn) * 100.0;
        };
        MoverSample backIn {};
        backIn.x = backPos(3);
        backIn.ppvx = backPos(1) - backPos(0);
        backIn.pvx = backPos(2) - backPos(1);
        backIn.vx = backPos(3) - backPos(2);
        backIn.movedSteps = 3;
        assert(backIn.x < 0.0 && backIn.vx < 0.0 && (backIn.vx - backIn.pvx) < 0.0);
        MoverState st = buildMoverState(backIn);
        auto p7 = stepMoverState(st, 7); // k = 3 + 7 = 10 -> +100.0
        assert(near(p7.x, 100.0, 1e-4));
    }

    // 6. Fast curved path (|turn| > 0.5 rad/step) and eased curved path stay on the circle.
    {
        double R = 80.0;
        double a1 = 0.7;
        double a2 = 1.4; // 0.7 rad/step (> old 0.5 rad limit)
        MoverSample fastOrbit {};
        fastOrbit.x = R * std::cos(a2);
        fastOrbit.y = R * std::sin(a2);
        fastOrbit.pvx = R * (std::cos(a1) - std::cos(0.0));
        fastOrbit.pvy = R * (std::sin(a1) - std::sin(0.0));
        fastOrbit.vx = R * (std::cos(a2) - std::cos(a1));
        fastOrbit.vy = R * (std::sin(a2) - std::sin(a1));
        fastOrbit.movedSteps = 2;
        MoverState st = buildMoverState(fastOrbit);
        assert(near(st.turn, 0.7));
        auto p4 = stepMoverState(st, 4);
        assert(near(std::hypot(p4.x, p4.y), R, 1e-4));
    }

    // 7. Fast-mover reachability and anti-tunneling sweep check.
    assert(!moverInReach(500.0, 2000.0, 500.0, 1900.0, 500.0, 100.0)); // far above and staying above
    assert(moverInReach(500.0, 2000.0, 500.0, -200.0, 500.0, 100.0));  // starting 1900u above, dropping fast through player
    assert(moverNearGhost(500.0, 20.0, 500.0, 220.0, 500.0, 105.0));   // swept across y = 105 in one step
    assert(needsSweepCheck(500.0, 220.0, 500.0, 20.0, 500.0, 105.0));
    double alpha = closestSweepFraction(500.0, 220.0, 500.0, 20.0, 500.0, 105.0);
    assert(near(220.0 + alpha * (20.0 - 220.0), 105.0));

    return 0;
}
