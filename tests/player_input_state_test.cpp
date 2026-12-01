#include "../src/player_input_state.hpp"
#include <cassert>
#include <map>
#include <unordered_set>

struct Player {
    std::map<int, bool> m_holdingButtons;
    bool m_jumpBuffered = false;
    bool m_wasJumpBuffered = false;
    unsigned char m_stateJumpBuffered = 0;
    bool m_stateRingJump = false;
    bool m_statePreJump = false;
    bool m_wasRobotJump = false;
    bool m_touchedRing = false;
    bool m_touchedCustomRing = false;
    bool m_touchedPad = false;
    bool m_touchedGravityPortal = false;
    bool m_ringJumpedSincePress = false;
    bool m_usedRingThisStep = false;
    std::unordered_set<int> m_usedRings;
    bool m_brokeBlockSincePress = false;

    bool operator==(Player const&) const = default;
};

int main() {
    Player real;
    real.m_holdingButtons = {{1, true}, {2, false}};
    real.m_jumpBuffered = true;
    real.m_wasJumpBuffered = true;
    real.m_stateJumpBuffered = 3; // copy the counter, not just its truth value
    real.m_stateRingJump = true;
    real.m_statePreJump = true;
    real.m_wasRobotJump = true;
    real.m_touchedRing = true;
    real.m_touchedCustomRing = true;
    real.m_touchedPad = true;
    real.m_touchedGravityPortal = true;
    real.m_ringJumpedSincePress = true;
    real.m_usedRingThisStep = true;
    real.m_usedRings = {12, 34};
    real.m_brokeBlockSincePress = true;

    Player ghost;
    ghost.m_holdingButtons = {{3, true}};
    ghost.m_usedRings = {999}; // stale state from the previous prediction
    player_input_state::copy(ghost, real);
    assert(ghost == real);
    assert(!ghost.m_usedRings.contains(999));

    // Predictions may mutate their copies without touching the real player or P2.
    Player dualGhost;
    player_input_state::copy(dualGhost, real);
    ghost.m_holdingButtons[1] = false;
    ghost.m_usedRings.insert(56);
    ghost.m_usedRings.erase(12);
    assert(real.m_holdingButtons.at(1));
    assert(!real.m_usedRings.contains(56));
    assert(real.m_usedRings.contains(12));
    assert(dualGhost == real);

    // Releasing / resetting must clear every buffered flag and used ring ID too.
    Player released;
    player_input_state::copy(ghost, released);
    assert(ghost == released);
    assert(dualGhost == real);
}
