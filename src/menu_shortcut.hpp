#pragma once

namespace menu_shortcut {
    constexpr int REQUIRED_PRESSES = 5;

    // Count distinct physical presses, not OS repeats or duplicate down events.
    // No timeout: the fifth F3 press in this level opens the menu, then starts over.
    class PressSequence {
        int m_presses = 0;
        bool m_down = false;
    public:
        void reset() { m_presses = 0; m_down = false; }

        bool onEvent(bool isF3, bool isKeyDown, bool isRepeat, bool inLevel) {
            if (!inLevel) {
                reset();
                return false;
            }
            if (!isF3) {
                return false;
            }
            if (!isKeyDown) {
                m_down = false;
                return false;
            }
            if (isRepeat || m_down) {
                return false;
            }
            m_down = true;
            if (++m_presses == REQUIRED_PRESSES) {
                m_presses = 0;
                return true;
            }
            return false;
        }
    };
}
