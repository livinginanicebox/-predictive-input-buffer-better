#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>
#include <optional>
#include <vector>

// Read-only motion models. Times here are SECONDS, not PlayerObject's 60-Hz dt.
// The game-facing caller supplies GD's native easing evaluator; no second copy of
// its elastic/bounce/back formulas (or a guessed easing style) is needed.
namespace moving_object_policy {
    constexpr double PI = 3.14159265358979323846;
    constexpr double EPSILON = 1e-8;

    struct Vec {
        double x = 0.0, y = 0.0;
        Vec operator+(Vec v) const { return {x + v.x, y + v.y}; }
        Vec operator-(Vec v) const { return {x - v.x, y - v.y}; }
        Vec operator*(double s) const { return {x * s, y * s}; }
        Vec operator/(double s) const { return {x / s, y / s}; }
        double length() const { return std::hypot(x, y); }
        bool finite() const { return std::isfinite(x) && std::isfinite(y); }
        bool operator==(Vec const&) const = default;
    };

    struct Pose {
        Vec position;
        double rotationX = 0.0, rotationY = 0.0;
        bool finite() const {
            return position.finite() && std::isfinite(rotationX) && std::isfinite(rotationY);
        }
        bool operator==(Pose const&) const = default;
    };

    struct Timeline {
        double duration = 0.0, elapsed = 0.0;
        int easing = 0;
        double rate = 2.0;
        bool frozen = false;
        bool nativePrecision = false;

        bool valid() const {
            return std::isfinite(duration) && duration >= 0.0 && std::isfinite(elapsed) && elapsed >= 0.0 &&
                std::isfinite(rate) && easing >= 0 && easing <= 18 && (frozen || duration > EPSILON || nativePrecision);
        }

        template <typename Ease>
        double atElapsed(double clock, Ease ease) const {
            if (!valid() || !std::isfinite(clock)) return std::numeric_limits<double>::quiet_NaN();
            // Native zero-duration commands still evaluate f(0) on creation's
            // skipped update, then finish on the first advancing float clock.
            double span = nativePrecision ? std::max(duration, static_cast<double>(std::numeric_limits<float>::epsilon())) : duration;
            double t = span > 0.0 ? std::clamp(clock / span, 0.0, 1.0) : 1.0;
            if (nativePrecision) t = static_cast<float>(t);
            // Bound TIME, not the result. Native back/elastic overshoot, bounce
            // reversals and even an easing's own endpoint rounding are retained.
            return easing == 0 ? t : ease(t, easing, rate > 0.0 ? rate : 2.0);
        }

        template <typename Ease>
        double value(double seconds, Ease ease) const {
            double clock = nativePrecision
                ? static_cast<double>(static_cast<float>(elapsed) + static_cast<float>(seconds)) : elapsed + seconds;
            return std::isfinite(seconds) ? atElapsed(clock, ease) : std::numeric_limits<double>::quiet_NaN();
        }
    };

    // Inputs queued by GD are processed before the world's move actions; inputs
    // delivered inside PlayerObject::update (including CBF) see those actions
    // already applied. In the latter case the first ghost physics step must not
    // advance the world a second time, even if it is only a partial player step.
    struct StepTiming {
        double secondsPerStep = 1.0 / 240.0;
        double firstStep = 1.0;
        bool worldAlreadyAdvanced = false;

        int commandStep(int playerStep) const {
            return playerStep <= 0 ? 0 : playerStep - (worldAlreadyAdvanced ? 1 : 0);
        }
        double commandFirstStep() const {
            return worldAlreadyAdvanced ? 1.0 : std::clamp(firstStep, 0.0, 1.0);
        }
        double secondsAt(int playerStep) const {
            int step = commandStep(playerStep);
            return step > 0 ? (step - 1 + commandFirstStep()) * secondsPerStep : 0.0;
        }
    };

    enum class CommandKind { Move, Rotate };

    struct Command {
        CommandKind kind = CommandKind::Move;
        Timeline time;
        Vec offset, applied;
        double degrees = 0.0, appliedDegrees = 0.0;
        bool lockRotation = false;
        bool skipFirstStep = false;

        double share(double extent, double progress) const {
            if (!time.nativePrecision) return extent * progress;
            // updateAction receives float action values and computes the new
            // offset in float before storing it in the double bookkeeping field.
            float value = static_cast<float>(extent);
            return value - (1.f - static_cast<float>(progress)) * value;
        }

        template <typename Ease>
        double progressAfter(double seconds, double firstStepSeconds, Ease ease) const {
            // A newly created action clears its first-update flag without
            // advancing the easing clock on that call (the duration clock differs).
            return time.value(std::max(0.0, seconds - (skipFirstStep ? firstStepSeconds : 0.0)), ease);
        }

        // The active action's bookkeeping must agree with its time/curve. Reject
        // an unfamiliar phase/layout instead of jumping the obstacle on tick one.
        template <typename Ease>
        bool consistent(Ease ease) const {
            if (!time.valid() || !offset.finite() || !applied.finite() ||
                !std::isfinite(degrees) || !std::isfinite(appliedDegrees)) return false;
            if (time.frozen) return true;
            if (skipFirstStep && time.elapsed == 0.0) {
                // Fresh commands have not evaluated even f(0) yet. Some native
                // exponential curves have a nonzero f(0); their small initial
                // displacement belongs to the first update, not the real pose.
                return kind == CommandKind::Move ? applied == Vec{} : appliedDegrees == 0.0;
            }
            double at = time.value(0.0, ease);
            auto agrees = [](double actual, double expected, double extent) {
                return std::isfinite(expected) && std::abs(actual - expected) <= 0.002 + std::abs(extent) * 2e-5;
            };
            return kind == CommandKind::Move
                ? agrees(applied.x, share(offset.x, at), offset.x) && agrees(applied.y, share(offset.y, at), offset.y)
                : agrees(appliedDegrees, share(degrees, at), degrees);
        }

        Vec translation(double progress) const {
            return time.frozen ? Vec{} : Vec{share(offset.x, progress) - applied.x, share(offset.y, progress) - applied.y};
        }
        double rotation(double progress) const {
            return time.frozen ? 0.0 : share(degrees, progress) - appliedDegrees;
        }
    };

    // Only ordinary, autonomous move/rotate commands are safe to read this way.
    // Follow/lock-to-player, keyframes, transforms and player-targeted rotations
    // retain the observed-motion fallback. Never step or mutate a live command.
    template <typename NativeCommand, typename Ease>
    std::optional<Command> snapshot(NativeCommand const& native, Ease ease) {
        Command result;
        // m_deltaTime is the duration/finish clock, not the easing phase.
        // Eased actions use the independent float clock, which skips creation's
        // first update and accumulates float dt on each subsequent real step.
        result.time = {native.m_duration, native.m_deltaTimeInFloat, static_cast<int>(native.m_easingType),
            native.m_easingRate, native.m_disabled || native.m_finished, true};
        result.skipFirstStep = native.m_alreadyUpdated;
        if (native.m_commandType == 0) {
            if (native.m_lockToPlayerX || native.m_lockToPlayerY || native.m_lockToCameraX || native.m_lockToCameraY ||
                native.m_lockedInX || native.m_lockedInY) return std::nullopt;
            result.offset = {native.m_moveOffset.x, native.m_moveOffset.y};
            result.applied = {native.m_currentXOffset, native.m_currentYOffset};
        }
        else if (native.m_commandType == 1 && native.m_targetPlayer == 0) {
            result.kind = CommandKind::Rotate;
            result.degrees = native.m_rotationOffset;
            result.appliedDegrees = native.m_currentRotateOrTransformValue;
            result.lockRotation = native.m_lockObjectRotation;
        }
        else return std::nullopt;
        return result.consistent(ease) ? std::optional<Command>{result} : std::nullopt;
    }

    // Cache the native easing result per COMMAND, not per object or ghost run.
    // Every candidate click then sees the same obstacle timeline. Bounded storage
    // also keeps an unlimited buffer from allocating an unlimited prediction table.
    struct ProgressCache {
        Command command;
        std::vector<double> values;
        int clockStep = 0;
        double clock = 0.0;
        static constexpr std::size_t MAX_PER_CURVE = 4096;
        static constexpr std::size_t MAX_TOTAL = 65536;

        template <typename Ease>
        double at(int step, double firstStep, double secondsPerStep, std::size_t& cached, Ease ease) {
            if (command.time.frozen) return 0.0;
            if (step < 1) return command.time.value(0.0, ease);
            if (!std::isfinite(firstStep) || !std::isfinite(secondsPerStep) || secondsPerStep <= 0.0)
                return std::numeric_limits<double>::quiet_NaN();
            auto index = static_cast<std::size_t>(step - 1);
            if (index < values.size()) return values[index];
            double result;
            if (command.time.nativePrecision) {
                // Match the native float clock, rather than adding a double
                // horizon to the duration clock. Keep an O(1) cursor for uncached
                // sequential steps even after the shared table reaches its cap.
                if (clockStep == 0 || step < clockStep) {
                    clockStep = 0;
                    clock = command.time.elapsed;
                }
                while (clockStep < step) {
                    double dt = clockStep == 0
                        ? (command.skipFirstStep ? 0.0 : std::clamp(firstStep, 0.0, 1.0) * secondsPerStep) : secondsPerStep;
                    clock = static_cast<float>(static_cast<float>(clock) + static_cast<float>(dt));
                    ++clockStep;
                    if (clock >= command.time.duration) { clockStep = step; break; }
                }
                result = command.time.atElapsed(clock, ease);
            }
            else result = command.progressAfter((step - 1 + std::clamp(firstStep, 0.0, 1.0)) * secondsPerStep,
                std::clamp(firstStep, 0.0, 1.0) * secondsPerStep, ease);
            if (index == values.size() && index < MAX_PER_CURVE && cached < MAX_TOTAL && std::isfinite(result)) {
                values.push_back(result);
                ++cached;
            }
            return result;
        }
    };

    struct Rates {
        Vec linear;
        double rotationX = 0.0, rotationY = 0.0;
    };

    struct History {
        Pose pose;
        Rates velocity, previous;
        double stepSeconds = 0.0, previousSeconds = 0.0;
        int lastTick = 0, movedTick = std::numeric_limits<int>::min() / 2;
        int samples = 0;
        bool initialized = false;

        bool observe(Pose next, int tick, double secondsPerStep) {
            if (!next.finite() || !std::isfinite(secondsPerStep) || secondsPerStep <= EPSILON) {
                samples = 0;
                velocity = previous = {};
                return false;
            }
            if (!initialized) {
                pose = next;
                lastTick = tick;
                initialized = true;
                return false;
            }
            if (tick == lastTick) return false; // duplicate dual/collision callbacks are not new motion
            int gap = tick - lastTick;
            Vec delta = next.position - pose.position;
            double rx = std::remainder(next.rotationX - pose.rotationX, 360.0);
            double ry = std::remainder(next.rotationY - pose.rotationY, 360.0);
            bool changed = delta.length() > EPSILON || std::abs(rx) > EPSILON || std::abs(ry) > EPSILON;
            if (changed) movedTick = tick;
            // Restores/teleports and missing samples must not invent acceleration.
            // Native curves can still predict very fast legitimate trigger motion.
            bool usable = gap > 0 && gap <= 4 && delta.length() <= 120.0;
            if (usable) {
                previous = gap == 1 && samples > 0 ? velocity : Rates{};
                previousSeconds = stepSeconds;
                stepSeconds = secondsPerStep * gap;
                velocity = {delta / stepSeconds, rx / stepSeconds, ry / stepSeconds};
                samples = gap == 1 ? std::min(samples + 1, 3) : 1;
            }
            else {
                samples = 0;
                velocity = previous = {};
                stepSeconds = previousSeconds = 0.0;
            }
            pose = next;
            lastTick = tick;
            return changed;
        }

        bool moving() const {
            return samples > 0 && (velocity.linear.length() > EPSILON ||
                std::abs(velocity.rotationX) > EPSILON || std::abs(velocity.rotationY) > EPSILON);
        }
    };

    struct ScalarMotion {
        double speed = 0.0, acceleration = 0.0, accelerateFor = 0.0;

        static ScalarMotion bounded(double speed, double acceleration) {
            ScalarMotion result{speed, acceleration, 0.0};
            if (std::abs(acceleration) > EPSILON && std::abs(speed) > EPSILON) {
                // Deceleration ends at EXACTLY zero; flooring a number of steps
                // left residual drift forever in the old two-sample predictor.
                result.accelerateFor = speed * acceleration < 0.0
                    ? std::abs(speed / acceleration) : std::min(0.25, std::abs(2.0 * speed / acceleration));
            }
            else result.acceleration = 0.0;
            return result;
        }
        double distance(double seconds) const {
            double t = std::max(0.0, seconds);
            double a = std::min(t, accelerateFor);
            return speed * t + acceleration * (0.5 * a * a + a * (t - a));
        }
    };

    struct Forecast {
        Vec direction;
        ScalarMotion travel, spinX, spinY;
        double turn = 0.0; // radians / second; speed may ease while direction turns

        static Forecast from(History const& history) {
            Forecast result;
            if (!history.moving()) return result;
            double speed = history.velocity.linear.length();
            double oldSpeed = history.previous.linear.length();
            double dt = history.stepSeconds;
            double interval = 0.5 * (dt + history.previousSeconds);
            double acceleration = 0.0, angle = 0.0;
            if (speed > EPSILON) {
                angle = std::atan2(history.velocity.linear.y, history.velocity.linear.x);
                if (history.samples >= 2 && oldSpeed > EPSILON && interval > EPSILON) {
                    double change = std::remainder(angle - std::atan2(history.previous.linear.y,
                        history.previous.linear.x), 2.0 * PI);
                    double ratio = speed / oldSpeed;
                    if (std::abs(change) < 0.5 && ratio > 0.5 && ratio < 2.0) {
                        result.turn = change / interval;
                        acceleration = (speed - oldSpeed) / interval;
                        // Samples are average step velocities. Recover the current
                        // tangent, not the chord from half a physics tick ago.
                        double half = result.turn * dt * 0.5;
                        if (std::abs(half) > 1e-6) speed *= half / std::sin(half);
                        angle += half;
                        speed = std::max(0.0, speed + acceleration * dt * 0.5);
                    }
                }
                result.direction = {std::cos(angle), std::sin(angle)};
            }
            result.travel = ScalarMotion::bounded(speed, acceleration);
            auto spin = [&](double current, double old) {
                double a = 0.0;
                if (history.samples >= 2 && interval > EPSILON && current * old > 0.0 &&
                    std::abs(current / old) > 0.5 && std::abs(current / old) < 2.0) a = (current - old) / interval;
                return ScalarMotion::bounded(current + a * dt * 0.5, a);
            };
            result.spinX = spin(history.velocity.rotationX, history.previous.rotationX);
            result.spinY = spin(history.velocity.rotationY, history.previous.rotationY);
            return result;
        }

        // Integral of (speed + acceleration*t) along a steadily turning tangent.
        // Unlike the old else-if, curvature and easing can occur together.
        static std::complex<double> integrate(double speed, double acceleration, double turn, double t) {
            if (std::abs(turn * t) < 1e-3) {
                std::complex<double> term{1.0, 0.0}, sum0{}, sum1{};
                for (int n = 0; n < 8; ++n) {
                    sum0 += term / static_cast<double>(n + 1);
                    sum1 += term / static_cast<double>(n + 2);
                    term *= std::complex<double>{0.0, turn * t} / static_cast<double>(n + 1);
                }
                return speed * t * sum0 + acceleration * t * t * sum1;
            }
            auto e = std::polar(1.0, turn * t);
            auto i0 = (e - 1.0) / std::complex<double>{0.0, turn};
            auto i1 = (e * std::complex<double>{1.0, -turn * t} - 1.0) / (turn * turn);
            return speed * i0 + acceleration * i1;
        }

        Vec translation(double seconds) const {
            double t = std::max(0.0, seconds);
            double a = std::min(t, travel.accelerateFor);
            auto offset = integrate(travel.speed, travel.acceleration, turn, a);
            if (t > a) offset += std::polar(1.0, turn * a) *
                integrate(travel.speed + travel.acceleration * a, 0.0, turn, t - a);
            offset *= std::complex<double>{direction.x, direction.y};
            return {offset.real(), offset.imag()};
        }

        Pose at(Pose base, double seconds) const {
            if (!std::isfinite(seconds) || seconds <= 0.0) return base;
            Pose result{base.position + translation(seconds), base.rotationX + spinX.distance(seconds),
                base.rotationY + spinY.distance(seconds)};
            return result.finite() ? result : base;
        }
    };

    enum class Model { Observed, Translation, Orbit };

    struct Trajectory {
        Pose base;
        Forecast observed;
        Model model = Model::Observed;
        Vec center;
        std::vector<std::size_t> commands;

        template <typename Lookup>
        Pose at(double seconds, Lookup lookup) const {
            if (seconds <= 0.0 || !std::isfinite(seconds)) return base;
            Pose result = observed.at(base, seconds);
            if (model == Model::Observed) return result;
            Vec move;
            double angle = 0.0, spin = 0.0;
            bool rotatesObject = false;
            for (auto index : commands) {
                auto const& [command, progress] = lookup(index);
                if (!std::isfinite(progress)) return observed.at(base, seconds);
                if (command.kind == CommandKind::Move) move = move + command.translation(progress);
                else {
                    double rotated = command.rotation(progress);
                    angle += rotated;
                    if (!command.lockRotation) { spin += rotated; rotatesObject = true; }
                }
            }
            if (model == Model::Translation) result.position = base.position + move;
            else {
                auto ray = base.position - center;
                double radians = -angle * PI / 180.0; // GD's positive rotation is clockwise
                result.position = center + Vec{ray.x * std::cos(radians) - ray.y * std::sin(radians),
                    ray.x * std::sin(radians) + ray.y * std::cos(radians)};
                if (rotatesObject) {
                    result.rotationX = base.rotationX + spin;
                    result.rotationY = base.rotationY + spin;
                }
            }
            return result.finite() ? result : base;
        }
    };
}
