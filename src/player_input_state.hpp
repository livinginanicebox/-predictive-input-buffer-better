#pragma once

namespace player_input_state {
    // Read without operator[]: querying input must not mutate the real player.
    template <typename Player>
    bool jumpHeld(Player const* player) {
        if (!player) {
            return false;
        }
        auto const it = player->m_holdingButtons.find(1);
        return it != player->m_holdingButtons.end() && it->second;
    }

    // Options triggers gate input in the layer. Ghosts call PlayerObject directly,
    // so respect that gate here too; never invent a held button if GD rejected it.
    template <typename Player, typename Button>
    bool applyGhostJump(Player& ghost, bool down, Button jump) {
        if (!ghost.m_controlsDisabled) {
            if (down) {
                ghost.pushButton(jump);
            }
            else {
                ghost.releaseButton(jump);
            }
        }
        return jumpHeld(&ghost);
    }

    // A press can activate a ring BEFORE the next collision check. Starting
    // with an empty contact list made the ghost miss that activation, then judge
    // the no-orb path's hazards as if they also blocked the real orb click.
    template <typename Player>
    void copyOrbContacts(Player& ghost, Player const& real) {
        if (!ghost.m_touchingRings || ghost.m_touchingRings == real.m_touchingRings) {
            return;
        }
        ghost.m_touchingRings->removeAllObjects();
        if (real.m_touchingRings) {
            ghost.m_touchingRings->addObjectsFromArray(real.m_touchingRings);
        }
    }

    // GD 2.2091 tracks both buffered input and rings used during the current
    // press. Copy these even with "Full ghost state" off: a reused ghost must
    // neither carry a previous run's orb IDs nor re-use an orb the real player
    // already activated. Assignment keeps both players' containers independent.
    template <typename Player>
    void copy(Player& ghost, Player const& real) {
        ghost.m_controlsDisabled = real.m_controlsDisabled;
        ghost.m_inputsLocked = real.m_inputsLocked;
        ghost.m_isLocked = real.m_isLocked;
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
        ghost.m_touchedRings = real.m_touchedRings;
        ghost.m_brokeBlockSincePress = real.m_brokeBlockSincePress;
    }
}
