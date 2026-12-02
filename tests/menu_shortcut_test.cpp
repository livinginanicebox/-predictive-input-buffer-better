#include "../src/menu_shortcut.hpp"
#include <cassert>

int main() {
    using menu_shortcut::PressSequence;
    static_assert(menu_shortcut::REQUIRED_PRESSES == 5);
    PressSequence keys;
    auto tap = [&] {
        bool opened = keys.onEvent(true, true, false, true);
        assert(!keys.onEvent(true, false, false, true));
        return opened;
    };
    for (int cycle = 0; cycle < 3; ++cycle) {
        for (int press = 1; press <= 5; ++press) {
            assert(tap() == (press == 5));
        }
    }

    keys.reset();
    assert(!keys.onEvent(true, true, false, true)); // first down
    for (int repeat = 0; repeat < 50; ++repeat) {
        assert(!keys.onEvent(true, true, true, true));
        assert(!keys.onEvent(true, true, false, true)); // even mislabelled duplicate downs
    }
    assert(!keys.onEvent(true, false, false, true));
    for (int press = 2; press <= 5; ++press) {
        assert(tap() == (press == 5));
    }

    keys.reset();
    // Repeats arriving without an initial keydown never count as a press.
    for (int i = 0; i < 10; ++i) {
        assert(!keys.onEvent(true, true, true, true));
    }
    for (int press = 1; press <= 5; ++press) {
        assert(tap() == (press == 5));
    }

    assert(!tap());
    assert(!tap());
    // Other shortcuts remain independent and don't count towards F3 presses.
    for (int i = 0; i < 20; ++i) {
        assert(!keys.onEvent(false, true, false, true));
    }
    assert(!tap());
    assert(!tap());
    assert(tap());

    // Leaving the level / explicit new-level reset cancels a partial sequence.
    for (int i = 0; i < 4; ++i) assert(!tap());
    assert(!keys.onEvent(true, true, false, false));
    for (int press = 1; press <= 5; ++press) {
        assert(tap() == (press == 5));
    }
    for (int i = 0; i < 4; ++i) assert(!tap());
    keys.reset();
    assert(!tap());
}
