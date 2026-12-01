#include "../src/player_runtime_state.hpp"
#include <cassert>
#include <initializer_list>

struct Point {
    float x = 0.f, y = 0.f;
    bool operator==(Point const&) const = default;
};

// Only fields used by the production snapshot; no GD or cocos dependencies.
struct Player {
    bool m_isDead = false;
    bool m_isOutOfBounds = false;
    bool m_ignoreDamage = false;
    bool m_isSecondPlayer = false;
    bool m_isBeingSpawnedByDualPortal = false;
    bool m_isPlatformer = false;
    bool m_wasTeleported = false;
    bool m_fixRobotJump = false;
    bool m_enable22Changes = false;
    bool m_enableImpulseFix = false;
    double m_totalTime = 0.0;
    double m_gameModeChangedTime = 0.0;
    Point m_lastPosition;
    float m_lastMovedTime = 0.f;
    float m_playerSpeedAC = 0.f;
    bool m_isRising = false;
    float m_fallStartY = 0.f;
    bool m_specialGroundHit = false;
    bool m_decreaseBoostSlide = false;
    bool m_collidingBetweenSteps = false;
    bool m_wasCollidingTopOrBottom = false;
    int m_prevCollisionBottom = 0;
    int m_prevCollisionTop = 0;
    bool m_noPotentialSlope = false;
    double m_slopeCenterOffset = 0.0;
    double m_lastSlopeSnapY = 0.0;
    bool m_lastSlopeSnapAtFarEdge = false;
    bool m_lastSlopeSnapAtNearEdge = false;
    double m_lastGroundXDeltaTime = 0.0;
    bool operator==(Player const&) const = default;
};

int main() {
    Player previous;
    previous.m_isDead = true;
    previous.m_isOutOfBounds = true;
    previous.m_ignoreDamage = true;
    previous.m_isSecondPlayer = true;
    previous.m_isBeingSpawnedByDualPortal = true;
    previous.m_isPlatformer = true;
    previous.m_wasTeleported = true;
    previous.m_fixRobotJump = true;
    previous.m_enable22Changes = true;
    previous.m_enableImpulseFix = true;
    previous.m_totalTime = 52.25;
    previous.m_gameModeChangedTime = 50.0;
    previous.m_lastPosition = {12000.f, 74.f};
    previous.m_lastMovedTime = 52.f;
    previous.m_playerSpeedAC = 1.6f;
    previous.m_isRising = true;
    previous.m_fallStartY = 90.f;
    previous.m_specialGroundHit = true;
    previous.m_decreaseBoostSlide = true;
    previous.m_collidingBetweenSteps = true;
    previous.m_wasCollidingTopOrBottom = true;
    previous.m_prevCollisionBottom = 100;
    previous.m_prevCollisionTop = 101;
    previous.m_noPotentialSlope = true;
    previous.m_slopeCenterOffset = 11.5;
    previous.m_lastSlopeSnapY = 60.0;
    previous.m_lastSlopeSnapAtFarEdge = true;
    previous.m_lastSlopeSnapAtNearEdge = true;
    previous.m_lastGroundXDeltaTime = 51.5;

    Player ghost;
    player_runtime_state::copy(ghost, previous);
    assert(ghost == previous); // every non-default field copied, not just cleared

    Player fromZero;
    player_runtime_state::copy(ghost, fromZero);
    assert(ghost == fromZero); // stale death / noclip / slope state must clear too
    assert(previous.m_isDead); // copying never changes the source

    // Reusing the same ghost must produce exactly the same snapshot as making
    // a fresh ghost, independent of which startpos / checkpoint was last tested.
    for (float x : {0.f, 90.f, 5800.f, 25000.f}) {
        Player start;
        start.m_lastPosition = {x, 105.f};
        start.m_totalTime = static_cast<double>(x) / 311.58;
        start.m_gameModeChangedTime = start.m_totalTime;
        start.m_isRising = x > 5000.f;
        start.m_isSecondPlayer = x == 90.f;
        start.m_enable22Changes = true;
        start.m_enableImpulseFix = true;
        start.m_fixRobotJump = true;
        start.m_lastSlopeSnapY = 105.f;
        start.m_prevCollisionTop = 200;
        Player fresh;
        player_runtime_state::copy(fresh, start);
        player_runtime_state::copy(ghost, previous);
        player_runtime_state::copy(ghost, start);
        assert(ghost == fresh);
        assert(ghost == start);
        // Simulate mutations from another prediction before the next probe.
        ghost.m_isDead = true;
        ghost.m_totalTime += 5.0;
        ghost.m_lastSlopeSnapAtNearEdge = true;
        player_runtime_state::copy(ghost, start);
        assert(ghost == start);
    }
}
