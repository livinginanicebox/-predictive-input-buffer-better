#pragma once

#include "gdr2_reader.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace replay_guide_policy {
    constexpr double LATE_TOLERANCE = 1.0; // cannot rewind; an already-late input is passed, never delayed
    constexpr int MAX_OFFSET = 2400;
    constexpr size_t MAX_FORECAST_EVENTS = 4096;

    // Metadata/filenames are untrusted UI text. Keep valid UTF-8, never split a
    // codepoint at the display limit, and remove markup/control/bidi spoofing.
    inline std::string displayText(std::string_view text, size_t limit = 72) {
        std::string out;
        size_t at = 0;
        while (at < text.size() && out.size() < limit) {
            auto first = static_cast<unsigned char>(text[at]);
            if (first < 0x80) {
                out += first < 32 || first == 127 || first == '<' || first == '>' ? ' ' : static_cast<char>(first);
                ++at;
                continue;
            }
            size_t length = first >= 0xc2 && first <= 0xdf ? 2 : first >= 0xe0 && first <= 0xef ? 3 :
                first >= 0xf0 && first <= 0xf4 ? 4 : 0;
            uint32_t code = length ? first & (0x7f >> length) : 0;
            bool valid = length && length <= text.size() - at;
            for (size_t i = 1; valid && i < length; ++i) {
                auto b = static_cast<unsigned char>(text[at + i]);
                valid = (b & 0xc0) == 0x80;
                code = (code << 6) | (b & 0x3f);
            }
            valid = valid && code >= (length == 2 ? 0x80u : length == 3 ? 0x800u : 0x10000u) &&
                code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff);
            if (!valid) { out += '?'; ++at; continue; }
            if ((code >= 0x80 && code <= 0x9f) || (code >= 0x202a && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069)) {
                out += ' ';
            }
            else {
                if (length > limit - out.size()) break;
                out.append(text.substr(at, length));
            }
            at += length;
        }
        if (at < text.size()) out += "...";
        return out;
    }

    enum class ClockMode { PhysicsTicks, NativeCounter };

    // Since GD 2.208, m_currentProgress counts HALF ticks (480/s at 240 TPS).
    // Standard GDR2 recordings use physics frames, not that raw native counter.
    constexpr double frame(uint32_t progress, ClockMode mode = ClockMode::PhysicsTicks) {
        return static_cast<double>(progress) / (mode == ClockMode::PhysicsTicks ? 2.0 : 1.0);
    }
    constexpr double unitsPerStep(ClockMode mode) { return mode == ClockMode::PhysicsTicks ? 1.0 : 2.0; }
    inline bool ratesMatch(double recorded, double actual) {
        return std::isfinite(recorded) && std::isfinite(actual) && actual > 0.0 &&
            std::abs(recorded - actual) <= std::max(0.5, recorded * 0.005);
    }

    // Observe the native progress AND unwarped level-time deltas. Player::update's
    // dt is time-warped; using 60/dt would wrongly reject a replay at slow-motion
    // triggers. Absolute progress survives native checkpoint restores.
    struct Clock {
        uint32_t startProgress = 0, lastProgress = 0;
        double startTime = 0.0, lastTime = 0.0, tps = 0.0, stepFrames = 1.0;
        bool sampled = false, ready = false;
        void reset() { *this = {}; }
        bool observe(uint32_t progress, double time) {
            if (!std::isfinite(time) || time < 0.0) { reset(); return false; }
            if (sampled && (progress < lastProgress || time < lastTime)) { reset(); return false; }
            if (!sampled) {
                sampled = true;
                startProgress = lastProgress = progress;
                startTime = lastTime = time;
                return true;
            }
            if (progress > lastProgress) stepFrames = (static_cast<double>(progress) - lastProgress) * 0.5;
            lastProgress = progress;
            lastTime = time;
            auto elapsed = time - startTime;
            auto ticks = (static_cast<double>(progress) - startProgress) * 0.5;
            if (elapsed > 1e-7 && ticks >= 2.0) {
                tps = ticks / elapsed;
                ready = std::isfinite(tps) && tps >= 30.0 && tps <= 1920.0;
                // Short windows detect a TPS change without accumulating drift.
                if (ticks >= 16.0) {
                    startProgress = progress;
                    startTime = time;
                }
            }
            return true;
        }
    };

    inline std::string incompatibility(gdr2::Replay const& r, uint32_t levelID, std::string const& levelName,
        bool platformer, bool twoPlayer) {
        if (platformer || r.platformer) return "Platformer replays are not supported by the jump buffer.";
        if (twoPlayer || r.player1Inputs != r.inputs.size()) return "Independent P2 input streams are not supported. Import a P1-only replay.";
        if (!r.deaths.empty()) return "This replay contains deaths/multiple attempts. Export one clean attempt first.";
        if (r.inputs.empty()) return "This replay has no input events.";
        if (r.levelID != 0 && r.levelID != levelID) return "Replay level ID does not match this level.";
        if (r.levelID == 0 && !r.levelName.empty() && !levelName.empty() && r.levelName != levelName)
            return "Replay level name does not match this local level.";
        if (r.inputs.back().frame > r.tps * 86400.0) return "Replay input timeline exceeds 24 hours.";
        for (auto const& input : r.inputs) {
            if (input.button != 1 || input.player2) return "Only P1 jump/hold inputs are supported.";
        }
        return {};
    }

    // GDR2 stores button states. Leading releases and repeated identical states
    // aren't new physical edges. Keep all actual changes, including same-frame taps.
    inline void removeRedundantStates(gdr2::Replay& r) {
        bool held = false;
        auto end = std::remove_if(r.inputs.begin(), r.inputs.end(), [&](gdr2::Input const& input) {
            if (input.down == held) return true;
            held = input.down;
            return false;
        });
        r.inputs.erase(end, r.inputs.end());
        r.player1Inputs = r.inputs.size();
    }

    enum class MatchKind { Unavailable, Immediate, Delay, Mismatch, Missed, TooEarly, Finished };
    struct Match {
        MatchKind kind = MatchKind::Unavailable;
        size_t index = 0;
        double target = 0.0;
    };

    struct Cursor {
        size_t next = 0;
        bool running = false;
        std::string reason = "Disabled";

        void suspend(std::string why) { running = false; reason = std::move(why); }
        // Checkpoints contain the state AFTER their frame; from-zero retains frame
        // zero. No previous event is ever injected to manufacture that held state.
        void reset(std::span<gdr2::Input const> inputs, double now, int offset, bool actualHeld, bool checkpoint) {
            next = static_cast<size_t>(std::lower_bound(inputs.begin(), inputs.end(), now,
                [offset, checkpoint](gdr2::Input const& input, double at) {
                    double target = static_cast<double>(input.frame) + offset;
                    return checkpoint ? target <= at : target < at;
                }) - inputs.begin());
            bool expectedHeld = next > 0 && inputs[next - 1].down;
            if (expectedHeld != actualHeld) { suspend("Restored hold differs from replay; restart from zero"); return; }
            if (next == inputs.size()) { suspend("End of recorded inputs"); return; }
            running = true;
            reason.clear();
        }
        bool expired(std::span<gdr2::Input const> inputs, double now, int offset, double unit = 1.0) const {
            return running && next < inputs.size() && now > static_cast<double>(inputs[next].frame) + offset + LATE_TOLERANCE * unit;
        }
        Match match(std::span<gdr2::Input const> inputs, double now, int offset, bool down,
            double maximumDelay, double unit = 1.0) const {
            if (!running) return {};
            if (next >= inputs.size()) return { MatchKind::Finished, next, 0.0 };
            double target = static_cast<double>(inputs[next].frame) + offset;
            if (expired(inputs, now, offset, unit)) return { MatchKind::Missed, next, target };
            if (inputs[next].down != down) return { MatchKind::Mismatch, next, target };
            if (target > now + std::max(0.0, maximumDelay) + 1e-7) return { MatchKind::TooEarly, next, target };
            return { target <= now + 1e-7 ? MatchKind::Immediate : MatchKind::Delay, next, target };
        }
        void consume(Match const& match) { next = match.index + 1; }
    };

    // Future inputs are ONLY for the hidden forecast. The live delivery queue must
    // contain a matching physical event before any event can reach the real player.
    struct Forecast {
        std::span<gdr2::Input const> inputs;
        size_t next = 0;
        int offset = 0;
        double startFrame = 0.0;
        double units = 1.0;
        float firstStep = 1.f;

        double frameAt(int tick) const {
            return startFrame + (tick <= 0 ? 0.0 : static_cast<double>(tick - 1) + firstStep) * units;
        }
        int delayFor(double target) const {
            if (target <= startFrame + 1e-7) return 0;
            return std::max(1, static_cast<int>(std::ceil((target - startFrame) / units + 1.0 - firstStep - 1e-7)));
        }
        template <typename Apply>
        bool through(int tick, Apply apply) {
            size_t used = 0;
            double now = frameAt(tick);
            while (next < inputs.size() && static_cast<double>(inputs[next].frame) + offset <= now + 1e-7) {
                if (++used > MAX_FORECAST_EVENTS) return false;
                apply(inputs[next++].down);
            }
            return true;
        }
    };
}
