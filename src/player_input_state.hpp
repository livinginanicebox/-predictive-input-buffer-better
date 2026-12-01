#pragma once

namespace player_input_state {
    // GD 2.2091 tracks both buffered input and rings used during the current
    // press. Copy these even with "Full ghost state" off: a reused ghost must
    // neither carry a previous run's orb IDs nor re-use an orb the real player
    // already activated. Assignment keeps both players' containers independent.
    template <typename Player>
    void copy(Player& ghost, Player const& real) {
        ghost.m_holdingButtons = real.m_holdingButtons;
        ghost.m_jumpBuffered = real.m_jumpBuffered;
        ghost.m_wasJumpBuffered = real.m_wasJumpBuffered;
        ghost.m_stateJumpBuffered = real.m_stateJumpBuffered;
        ghost.m_stateRingJump = real.m_stateRingJump;
        ghost.m_statePreJump = real.m_statePreJump;
        ghost.m_wasRobotJump = real.m_wasRobotJump;
        ghost.m_touchedRing = real.m_touchedRing;
        ghost.m_touchedCustomRing = real.m_touchedCustomRing;
        ghost.m_touchedPad = real.m_touchedPad;
        ghost.m_touchedGravityPortal = real.m_touchedGravityPortal;
        ghost.m_ringJumpedSincePress = real.m_ringJumpedSincePress;
        ghost.m_usedRingThisStep = real.m_usedRingThisStep;
        ghost.m_usedRings = real.m_usedRings;
        ghost.m_brokeBlockSincePress = real.m_brokeBlockSincePress;
    }
}
