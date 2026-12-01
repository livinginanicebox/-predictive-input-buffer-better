#pragma once

namespace player_runtime_state {
    // copyAttributes is not a complete physics snapshot. Copy per-run state on
    // EVERY probe, not just when creating the ghost: a failed prediction or a
    // checkpoint/startpos must not leave it dead, locked, or on an old slope.
    // Keep these essentials even when the optional legacy full-state copy is off.
    template <typename Player>
    void copy(Player& ghost, Player const& real) {
        ghost.m_isDead = real.m_isDead;
        ghost.m_isOutOfBounds = real.m_isOutOfBounds;
        ghost.m_ignoreDamage = real.m_ignoreDamage;
        ghost.m_isSecondPlayer = real.m_isSecondPlayer;
        ghost.m_isBeingSpawnedByDualPortal = real.m_isBeingSpawnedByDualPortal;
        ghost.m_isPlatformer = real.m_isPlatformer;
        ghost.m_wasTeleported = real.m_wasTeleported;
        ghost.m_fixRobotJump = real.m_fixRobotJump;
        ghost.m_enable22Changes = real.m_enable22Changes;
        ghost.m_enableImpulseFix = real.m_enableImpulseFix;
        ghost.m_totalTime = real.m_totalTime;
        ghost.m_gameModeChangedTime = real.m_gameModeChangedTime;
        ghost.m_lastPosition = real.m_lastPosition;
        ghost.m_lastMovedTime = real.m_lastMovedTime;
        ghost.m_playerSpeedAC = real.m_playerSpeedAC;
        ghost.m_isRising = real.m_isRising;
        ghost.m_fallStartY = real.m_fallStartY;
        ghost.m_specialGroundHit = real.m_specialGroundHit;
        ghost.m_decreaseBoostSlide = real.m_decreaseBoostSlide;
        ghost.m_collidingBetweenSteps = real.m_collidingBetweenSteps;
        ghost.m_wasCollidingTopOrBottom = real.m_wasCollidingTopOrBottom;
        ghost.m_prevCollisionBottom = real.m_prevCollisionBottom;
        ghost.m_prevCollisionTop = real.m_prevCollisionTop;
        ghost.m_noPotentialSlope = real.m_noPotentialSlope;
        ghost.m_slopeCenterOffset = real.m_slopeCenterOffset;
        ghost.m_lastSlopeSnapY = real.m_lastSlopeSnapY;
        ghost.m_lastSlopeSnapAtFarEdge = real.m_lastSlopeSnapAtFarEdge;
        ghost.m_lastSlopeSnapAtNearEdge = real.m_lastSlopeSnapAtNearEdge;
        ghost.m_lastGroundXDeltaTime = real.m_lastGroundXDeltaTime;
    }
}
