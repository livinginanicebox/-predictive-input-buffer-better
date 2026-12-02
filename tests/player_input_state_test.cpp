#include "../src/player_input_state.hpp"
#include <cassert>
#include <map>
#include <unordered_set>

struct Player {
    std::map<int, bool> m_holdingButtons;
    bool m_controlsDisabled = false;
    bool m_inputsLocked = false;
    bool m_isLocked = false;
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
    std::unordered_set<int> m_touchedRings;
    bool m_brokeBlockSincePress = false;

    bool operator==(Player const&) const = default;
};

int main() {
    Player real;
    real.m_holdingButtons = {{1, true}, {2, false}};
    real.m_controlsDisabled = true;
    real.m_inputsLocked = true;
    real.m_isLocked = true;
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
    real.m_touchedRings = {12, 78};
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

    // Checkpoint / startpos-held input is read from each player, not a shared
    // input-cache bool. Missing entries and null players do not mutate the map.
    assert(!player_input_state::jumpHeld(static_cast<Player const*>(nullptr)));
    assert(!player_input_state::jumpHeld(&released));
    assert(released.m_holdingButtons.empty());
    assert(player_input_state::jumpHeld(&real));
    ghost.m_holdingButtons = {{1, false}, {2, true}};
    assert(!player_input_state::jumpHeld(&ghost));
    assert(ghost.m_holdingButtons.size() == 2);

    struct ControlsPlayer : Player {
        int presses = 0, releases = 0;
        void pushButton(int button) {
            ++presses;
            if (!m_inputsLocked) {
                m_holdingButtons[button] = true;
            }
        }
        void releaseButton(int button) {
            ++releases;
            if (!m_inputsLocked) {
                m_holdingButtons[button] = false;
            }
        }
    } controlled;
    assert(player_input_state::applyGhostJump(controlled, true, 1));
    assert(controlled.presses == 1);
    assert(!player_input_state::applyGhostJump(controlled, false, 1));
    assert(controlled.releases == 1);
    controlled.m_controlsDisabled = true;
    assert(!player_input_state::applyGhostJump(controlled, true, 1));
    assert(controlled.presses == 1); // layer-level Options gate is respected
    controlled.m_controlsDisabled = false;
    controlled.m_inputsLocked = true;
    assert(!player_input_state::applyGhostJump(controlled, true, 1)); // GD rejected the press
    assert(controlled.presses == 2);
    controlled.m_inputsLocked = false;
    assert(player_input_state::applyGhostJump(controlled, true, 1)); // next start has control again

    // Preserve current contacts before tick-zero pushButton; clearing this list
    // used to simulate the coasting hazards instead of the orb's activated path.
    struct Contacts {
        std::unordered_set<int> rings;
        void removeAllObjects() { rings.clear(); }
        void addObjectsFromArray(Contacts* other) { rings.insert(other->rings.begin(), other->rings.end()); }
    } realContacts{{12, 34}}, ghostContacts{{999}}, secondContacts;
    struct ContactPlayer { Contacts* m_touchingRings; };
    ContactPlayer contactReal{&realContacts}, contactGhost{&ghostContacts}, contactSecond{&secondContacts};
    player_input_state::copyOrbContacts(contactGhost, contactReal);
    player_input_state::copyOrbContacts(contactSecond, contactReal);
    assert(ghostContacts.rings == realContacts.rings);
    assert(!ghostContacts.rings.contains(999));
    ghostContacts.rings.erase(12);
    assert(realContacts.rings.contains(12) && secondContacts.rings.contains(12)); // no shared mutable container
    ContactPlayer noContacts{nullptr};
    player_input_state::copyOrbContacts(contactGhost, noContacts);
    assert(ghostContacts.rings.empty() && realContacts.rings.size() == 2);
    player_input_state::copyOrbContacts(noContacts, contactReal); // null target is safe
    player_input_state::copyOrbContacts(contactReal, contactReal); // never clear the source
    assert(realContacts.rings.size() == 2);
}
