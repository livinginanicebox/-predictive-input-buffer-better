#include "../src/prediction_policy.hpp"
#include <cassert>
#include <cmath>

struct Player {
    bool m_isDart;
    bool m_isUpsideDown;
};

int main2();
int main3();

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
    return main3();
}

// v2.96: robot hold windows, orb reach, deliverability, stopped runs, release slack.
int main3() {
    using namespace prediction_policy;

    // A held / stopped run is only "safe" again once the ghost really moves.
    assert(stoppedRun(true, 0, 48));
    assert(stoppedRun(true, 47, 48));
    assert(!stoppedRun(false, 0, 48));
    assert(!stoppedRun(true, 48, 48));

    // Robot holds: reachable = usual, up to +maxDelay (the release is buffered too), and
    // shorter only with auto-release. One tick of slack, nothing more.
    assert(robotHoldReachable(20, 20, 16, false));
    assert(robotHoldReachable(36, 20, 16, false));   // a longer hold is reachable
    assert(!robotHoldReachable(40, 20, 16, false));  // too far past the stage's max delay
    assert(robotHoldReachable(19, 20, 16, false));   // measurement slack
    assert(!robotHoldReachable(8, 20, 16, false));   // shorter than you can let go
    assert(robotHoldReachable(8, 20, 16, true));     // auto-release can do it
    assert(!robotHoldReachable(0, 20, 16, true));
    assert(!robotHoldReachable(300, 20, 400, true)); // never past the hold ceiling

    // Hold candidates cover both sides of your usual hold and grow with it.
    int shortUsual = 10, longUsual = 80;
    assert(robotHoldCandidate(0, shortUsual) < robotHoldCandidate(5, shortUsual));
    assert(robotHoldCandidate(5, longUsual) > robotHoldCandidate(0, longUsual));
    // a long hold reaches far past 45 ticks (the old list's ceiling)
    assert(robotHoldCandidate(5, longUsual) > 45);
    assert(robotHoldCandidate(0, 1) == 4);   // never a zero-length hold
    assert(robotHoldCandidate(0, 0) == 0);
    assert(robotHoldCandidate(5, 100000) == 240);

    // Orb reach: the far edge is inclusive now, and +1 tick of probe rounding.
    assert(orbInReach(33, 32, false));
    assert(!orbInReach(35, 32, false));
    assert(orbInReach(99, 0, true));   // already standing in an orb
    assert(!orbInReach(-1, 32, false)); // no orb at all
    // A delayed input only counts when it actually fires (the run stopped before it = no save).
    assert(saveDelivered(true, false));
    assert(!saveDelivered(true, true));   // died before the input could fire
    assert(!saveDelivered(false, false)); // no ghost, no prove

    // Release slack: never negative, never more than the save's room.
    assert(releaseSlack(10, 6) == 6);
    assert(releaseSlack(3, 6) == 3);
    assert(releaseSlack(0, 6) == 0);
    assert(releaseSlack(-5, 6) == 0);
    assert(releaseSlack(10, 0) == 0);  // low latency: exactly the predicted hold
    return 0;
}
