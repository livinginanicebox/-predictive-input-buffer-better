#pragma once

namespace manual_route_policy {
    // Constants are in 240 Hz ticks; production scales them with st(). A brief
    // quiet period lets the player finish a correction without another search.
    constexpr int CORRECTION_QUIET = 24;
    constexpr int IMMINENT_DANGER = 24;

    template <typename Player>
    bool tapPlayer(Player const* player) {
        return player && !player->m_isDart && !player->m_isShip &&
            !player->m_isRobot && !player->m_isDashing;
    }

    template <typename Player>
    bool tapModes(Player const* p1, Player const* p2, bool dual) {
        return tapPlayer(p1) && (!dual || tapPlayer(p2));
    }

    // A release alone can finish an early buffered tap. A NEW press after that
    // release takes control instead of accumulating another stale tap. Continuous
    // wave/ship/robot/dash sequences and absolute replay targets keep their own
    // timing rules. Repeated key-down messages are not correction presses.
    template <typename Queue>
    bool supersedesTap(Queue const& queue, bool down, bool previouslyHeld, bool tapMode) {
        if (!tapMode || !down || previouslyHeld || queue.empty()) return false;
        bool release = false;
        for (auto const& event : queue) {
            if (event.guideFrame >= 0.0) return false;
            release = release || !event.down;
        }
        return release;
    }
}
