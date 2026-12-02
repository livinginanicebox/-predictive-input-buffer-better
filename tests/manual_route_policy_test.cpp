#include "../src/manual_route_policy.hpp"
#include <cassert>
#include <deque>
#include <cstddef>

struct Player {
    bool m_isDart = false, m_isShip = false, m_isRobot = false, m_isDashing = false;
};
struct Edge { int ticksLeft; bool down; double guideFrame = -1.0; };

int main() {
    using namespace manual_route_policy;
    Player p1, p2;
    assert(tapModes(&p1, static_cast<Player const*>(nullptr), false));
    assert(tapModes(&p1, &p2, true));
    assert(!tapModes(&p1, static_cast<Player const*>(nullptr), true));
    assert(!tapModes(static_cast<Player const*>(nullptr), &p2, true));
    for (bool Player::* member : {&Player::m_isDart, &Player::m_isShip, &Player::m_isRobot, &Player::m_isDashing}) {
        p2.*member = true;
        assert(!tapModes(&p1, &p2, true));
        assert(tapModes(&p1, &p2, false)); // inactive P2 cannot change P1's input rules
        assert(!tapModes(&p2, &p1, false));
        p2.*member = false;
    }
    std::deque<Edge> empty, press{{8,true}}, tap{{8,true},{12,false}}, release{{8,false}};
    assert(!supersedesTap(empty, true, false, true));
    assert(!supersedesTap(press, false, true, true)); // first release preserves its early tap
    assert(!supersedesTap(press, true, false, true));
    assert(supersedesTap(tap, true, false, true));
    assert(supersedesTap(release, true, false, true)); // previous press already reached GD
    assert(!supersedesTap(tap, true, true, true)); // key repeat is not a correction
    assert(!supersedesTap(tap, false, true, true));
    assert(!supersedesTap(tap, true, false, false)); // continuous steering keeps its sequence
    tap.push_back({14,true}); tap.push_back({18,false});
    assert(supersedesTap(tap, true, false, true)); // never drain a canceled older tap train
    for (std::size_t i = 0; i < tap.size(); ++i) {
        auto guided = tap;
        guided[i].guideFrame = 100.0 + i;
        assert(!supersedesTap(guided, true, false, true)); // absolute guide targets never become ordinary corrections
    }
}
