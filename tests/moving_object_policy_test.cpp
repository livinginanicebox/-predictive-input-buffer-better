// Geode's Windows precompiled header defines the legacy near/far macros before
// our headers. Exercise that include environment even on non-Windows hosts.
#define near
#define far
#include "../src/moving_object_policy.hpp"
#undef near
#undef far
#include <array>
#include <cassert>
#include <limits>
#include <utility>

using namespace moving_object_policy;

static bool near(double a, double b, double tolerance = 1e-7) { return std::abs(a - b) <= tolerance; }
static void same(Vec a, Vec b, double tolerance = 1e-7) {
    assert(near(a.x, b.x, tolerance) && near(a.y, b.y, tolerance));
}

// A deterministic test evaluator, not a replacement for GD's native evaluator.
// It exercises all nineteen IDs, variable rates, negative values, reversals and
// overshoot through the same callback contract used by production.
static double bounce(double t) {
    if (t < 1.0 / 2.75) return 7.5625 * t * t;
    if (t < 2.0 / 2.75) { t -= 1.5 / 2.75; return 7.5625 * t * t + 0.75; }
    if (t < 2.5 / 2.75) { t -= 2.25 / 2.75; return 7.5625 * t * t + 0.9375; }
    t -= 2.625 / 2.75;
    return 7.5625 * t * t + 0.984375;
}
static double elasticOut(double t, double rate) {
    if (t <= 0.0 || t >= 1.0) return t;
    return std::pow(2.0, -10.0 * t) * std::sin((t - rate * 0.25) * 2.0 * PI / rate) + 1.0;
}
static double backIn(double t) { return t * t * (2.70158 * t - 1.70158); }
static double ease(double t, int style, double rate) {
    assert(t >= 0.0 && t <= 1.0 && rate > 0.0);
    switch (style) {
        case 0: return t;
        case 1: return t < 0.5 ? std::pow(t * 2.0, rate) * 0.5 : 1.0 - std::pow((1.0 - t) * 2.0, rate) * 0.5;
        case 2: return std::pow(t, rate);
        case 3: return std::pow(t, 1.0 / rate);
        case 4: return t < 0.5 ? (1.0 - elasticOut(1.0 - 2.0 * t, rate)) * 0.5
                              : 0.5 + 0.5 * elasticOut(2.0 * t - 1.0, rate);
        case 5: return 1.0 - elasticOut(1.0 - t, rate);
        case 6: return elasticOut(t, rate);
        case 7: return t < 0.5 ? (1.0 - bounce(1.0 - 2.0 * t)) * 0.5 : bounce(2.0 * t - 1.0) * 0.5 + 0.5;
        case 8: return 1.0 - bounce(1.0 - t);
        case 9: return bounce(t);
        case 10: return t < 0.5 ? std::pow(2.0, 20.0 * t - 10.0) * 0.5 : 1.0 - std::pow(2.0, -20.0 * t + 10.0) * 0.5;
        case 11: return std::pow(2.0, 10.0 * (t - 1.0));
        case 12: return 1.0 - std::pow(2.0, -10.0 * t);
        case 13: return (1.0 - std::cos(PI * t)) * 0.5;
        case 14: return 1.0 - std::cos(t * PI * 0.5);
        case 15: return std::sin(t * PI * 0.5);
        case 16: return t < 0.5 ? backIn(2.0 * t) * 0.5 : 1.0 - backIn(2.0 - 2.0 * t) * 0.5;
        case 17: return backIn(t);
        case 18: return 1.0 - backIn(1.0 - t);
        default: assert(false); return t;
    }
}

struct NativeCommand {
    int m_commandType = 0;
    double m_duration = 1.0, m_deltaTime = 0.375; // independent duration clock
    float m_deltaTimeInFloat = 0.25f; // the actual easing clock
    bool m_alreadyUpdated = false;
    int m_easingType = 0;
    double m_easingRate = 2.0;
    bool m_disabled = false, m_finished = false;
    Vec m_moveOffset{120.0, -60.0};
    double m_currentXOffset = 30.0, m_currentYOffset = -15.0;
    bool m_lockToPlayerX = false, m_lockToPlayerY = false, m_lockToCameraX = false, m_lockToCameraY = false;
    bool m_lockedInX = false, m_lockedInY = false;
    int m_targetPlayer = 0;
    double m_rotationOffset = 360.0, m_currentRotateOrTransformValue = 90.0;
    bool m_lockObjectRotation = false;
    bool operator==(NativeCommand const&) const = default;
};

static void timelines() {
    NativeCommand native;
    auto original = native;
    auto command = snapshot(native, ease);
    assert(command && native == original);
    same(command->translation(command->time.value(0.25, ease)), {30.0, -15.0});
    same(command->translation(command->time.value(10.0, ease)), {90.0, -45.0});
    // Ending a move stops it; it does not continue with the last observed velocity.
    same(command->translation(command->time.value(1000.0, ease)), {90.0, -45.0});

    for (int style = 0; style <= 18; ++style) {
        for (double rate : {0.3, 1.0, 2.0, 4.0}) {
            for (double elapsed : {0.0, 0.03, 0.17, 0.48, 0.8, 0.99, 1.0}) {
                native = {};
                native.m_easingType = style;
                native.m_easingRate = rate;
                native.m_deltaTimeInFloat = static_cast<float>(elapsed);
                auto ref = [&](double seconds) {
                    float clock = native.m_deltaTimeInFloat + static_cast<float>(seconds);
                    return ease(static_cast<float>(std::clamp(static_cast<double>(clock) / native.m_duration, 0.0, 1.0)), style, rate);
                };
                auto share = [](double extent, double progress) {
                    float value = static_cast<float>(extent);
                    return static_cast<double>(value - (1.f - static_cast<float>(progress)) * value);
                };
                double at = ref(0.0);
                native.m_currentXOffset = share(native.m_moveOffset.x, at);
                native.m_currentYOffset = share(native.m_moveOffset.y, at);
                auto before = native;
                command = snapshot(native, ease);
                assert(command && native == before);
                for (double dt : {0.001, 0.02, 0.1, 0.5, 2.0}) {
                    same(command->translation(command->time.value(dt, ease)),
                        {share(native.m_moveOffset.x, ref(dt)) - native.m_currentXOffset,
                         share(native.m_moveOffset.y, ref(dt)) - native.m_currentYOffset});
                }
            }
        }
    }
    native = {};
    native.m_easingType = 18; native.m_deltaTimeInFloat = 0.f;
    native.m_currentXOffset = native.m_currentYOffset = 0.0;
    command = snapshot(native, ease);
    assert(command && command->time.value(0.7, ease) > 1.0); // preserve back overshoot
    native.m_easingType = 6; native.m_easingRate = 0.3;
    command = snapshot(native, ease);
    assert(command && command->time.value(0.15, ease) > 1.0); // preserve elastic overshoot
    native.m_easingType = 9;
    command = snapshot(native, ease);
    assert(command && command->time.value(0.36, ease) > command->time.value(0.5, ease)); // bounce reverses

    native = {};
    native.m_easingType = 2; native.m_easingRate = 0.0;
    native.m_currentXOffset = 120.0 * 0.25 * 0.25;
    native.m_currentYOffset = -60.0 * 0.25 * 0.25;
    command = snapshot(native, ease);
    assert(command && near(command->time.value(0.25, ease), 0.25)); // native nonpositive rate fallback

    native = {};
    native.m_currentXOffset += 1.0;
    assert(!snapshot(native, ease)); // a bad clock/phase must not teleport an obstacle
    native = {}; native.m_easingType = 99;
    assert(!snapshot(native, ease));
    native = {}; native.m_duration = 0.0;
    native.m_deltaTimeInFloat = 0.f;
    native.m_currentXOffset = native.m_currentYOffset = 0;
    native.m_alreadyUpdated = true;
    command = snapshot(native, ease);
    assert(command && command->time.value(0, ease) == 0 && command->time.value(0.01, ease) == 1);
    native.m_finished = true;
    command = snapshot(native, ease);
    assert(command && command->translation(999.0) == Vec{});
    native = {}; native.m_disabled = true;
    command = snapshot(native, ease);
    assert(command && command->translation(0.5) == Vec{}); // pause/control state is respected
    for (int kind : {2, 3, 4, 5}) {
        native = {}; native.m_commandType = kind;
        assert(!snapshot(native, ease)); // follow, transform and keyframe are not ordinary easing
    }
    for (auto member : {&NativeCommand::m_lockToPlayerX, &NativeCommand::m_lockToPlayerY,
            &NativeCommand::m_lockToCameraX, &NativeCommand::m_lockToCameraY,
            &NativeCommand::m_lockedInX, &NativeCommand::m_lockedInY}) {
        native = {}; native.*member = true;
        assert(!snapshot(native, ease));
    }
    native = {}; native.m_easingRate = std::numeric_limits<double>::quiet_NaN();
    assert(!snapshot(native, ease));
    native = {}; native.m_deltaTimeInFloat = -1.f;
    assert(!snapshot(native, ease));
    native = {}; native.m_moveOffset.x = std::numeric_limits<double>::infinity();
    assert(!snapshot(native, ease));
}

static void cachingAndPhase() {
    auto command = *snapshot(NativeCommand{}, ease);
    ProgressCache cache{command, {}};
    std::size_t used = 0;
    int calls = 0;
    auto counted = [&](double t, int id, double rate) { ++calls; return ease(t, id, rate); };
    cache.command.time.easing = 2;
    // CBF's first update is only the remainder of this tick, NOT an extra full step.
    double first = cache.at(1, 0.2, 0.01, used, counted);
    assert(near(first, std::pow(0.252, 2.0)));
    for (int object = 0; object < 100; ++object) assert(cache.at(1, 0.2, 0.01, used, counted) == first);
    assert(calls == 1 && used == 1 && cache.values.size() == 1);
    assert(near(cache.at(2, 0.2, 0.01, used, counted), std::pow(0.262, 2.0)));
    assert(calls == 2 && used == 2);
    assert(cache.at(1, 0.2, 0.01, used, counted) == first); // another candidate starts at the same phase
    assert(near(cache.at(100000, 0.2, 0.01, used, counted), 1.0));
    assert(cache.values.size() == 2); // large/unlimited buffers do not allocate giant sparse tables

    used = ProgressCache::MAX_TOTAL;
    ProgressCache full{command, {}};
    assert(std::isfinite(full.at(1, 1.0, 0.01, used, counted)) && full.values.empty());
    full.command.time.frozen = true;
    assert(full.at(1, 1.0, 0.01, used, counted) == 0.0 && full.values.empty());
    used = 0;
    ProgressCache bounded{command, {}};
    for (std::size_t i = 0; i < ProgressCache::MAX_PER_CURVE + 10; ++i) bounded.at(static_cast<int>(i + 1), 1.0, 0.00001, used, counted);
    assert(bounded.values.size() == ProgressCache::MAX_PER_CURVE && used == ProgressCache::MAX_PER_CURVE);
}

static void nativeClocks() {
    for (double first : {0.2, 1.0}) {
        StepTiming before{0.01, first, false};
        StepTiming during{0.01, first, true};
        assert(before.commandStep(0) == 0 && during.commandStep(0) == 0);
        assert(near(before.secondsAt(1), first * 0.01));
        assert(near(before.secondsAt(2), (1.0 + first) * 0.01));
        assert(during.secondsAt(1) == 0.0 && during.commandStep(1) == 0);
        assert(near(during.secondsAt(2), 0.01) && during.commandStep(2) == 1);
        assert(near(during.secondsAt(3), 0.02));
        assert(during.commandFirstStep() == 1.0); // not the partial player's remainder a second time
    }

    // A duration clock one step ahead must not force fallback or advance the
    // obstacle one step too far. The easing phase is the separate FLOAT clock.
    for (int style = 0; style <= 18; ++style) {
        for (bool pending : {false, true}) {
            for (double first : {0.2, 1.0}) {
                NativeCommand native;
                native.m_deltaTimeInFloat = pending ? 0.f : 0.3f;
                native.m_deltaTime = native.m_deltaTimeInFloat + 0.125;
                native.m_alreadyUpdated = pending;
                native.m_easingType = style;
                native.m_duration = 1.3;
                native.m_easingRate = 0.7;
                auto share = [](double extent, double progress) {
                    float value = static_cast<float>(extent);
                    return static_cast<double>(value - (1.f - static_cast<float>(progress)) * value);
                };
                auto progress = [&](float clock) {
                    float t = static_cast<float>(std::clamp(static_cast<double>(clock) / native.m_duration, 0.0, 1.0));
                    return ease(t, style, native.m_easingRate);
                };
                native.m_currentXOffset = pending ? 0.0 : share(native.m_moveOffset.x, progress(native.m_deltaTimeInFloat));
                native.m_currentYOffset = pending ? 0.0 : share(native.m_moveOffset.y, progress(native.m_deltaTimeInFloat));
                auto before = native;
                auto command = snapshot(native, ease);
                assert(command && command->time.elapsed == native.m_deltaTimeInFloat);
                ProgressCache curve{*command, {}};
                std::size_t used = 0;
                float clock = native.m_deltaTimeInFloat;
                constexpr double dt = 1.0 / 240.0;
                for (int step = 1; step <= 400; ++step) {
                    if (!pending || step != 1) clock += static_cast<float>(step == 1 ? dt * first : dt);
                    double actual = curve.at(step, first, dt, used, ease);
                    assert(actual == progress(clock));
                    same(command->translation(actual), {share(native.m_moveOffset.x, progress(clock)) - native.m_currentXOffset,
                        share(native.m_moveOffset.y, progress(clock)) - native.m_currentYOffset});
                    assert(curve.at(step, first, dt, used, ease) == actual); // next object/candidate shares the phase
                }
                assert(native == before);
                // Sparse/rewound requests still use the same immutable timeline.
                assert(curve.values.size() == 400 && used == 400);
                double seventh = curve.values.at(6);
                assert(curve.at(7, first, dt, used, ease) == seventh);
                assert(curve.at(10000, first, dt, used, ease) == progress(static_cast<float>(native.m_duration + 1.0)));
            }
        }
    }

    // Native easing owns its endpoint values. Do not silently turn an engine
    // exponential's endpoint or rounding into a guessed 0/1 formula.
    Timeline native{1.0, 0.0, 11, 2.0, false, true};
    auto endpoint = [](double t, int, double) { return 0.01 + 0.98 * t; };
    assert(near(native.value(0.0, endpoint), 0.01));
    assert(near(native.value(100.0, endpoint), 0.99));

    NativeCommand fresh;
    fresh.m_deltaTimeInFloat = 0.f;
    fresh.m_deltaTime = 0.004;
    fresh.m_alreadyUpdated = true;
    fresh.m_currentXOffset = fresh.m_currentYOffset = 0.0;
    auto command = *snapshot(fresh, ease);
    assert(command.progressAfter(0.002, 0.002, ease) == 0.0);
    assert(command.progressAfter(0.006, 0.002, ease) > 0.0);
}

static void observedMotion() {
    History h;
    h.observe({{0.0, 0.0}, 359.0, -80.0}, 0, 0.01);
    h.observe({{1.0, 0.0}, 1.0, -75.0}, 1, 0.01);
    auto p = Forecast::from(h).at(h.pose, 0.1);
    same(p.position, {11.0, 0.0});
    assert(near(p.rotationX, 21.0) && near(p.rotationY, -25.0)); // wrap and skew preserved independently
    auto saved = h.pose;
    assert(!h.observe({{50.0, 20.0}, 0.0, 0.0}, 1, 0.01) && h.pose == saved); // duplicate callback
    h.observe({{3.0, 0.0}, 5.0, -65.0}, 2, 0.02);
    auto f = Forecast::from(h);
    assert(near(h.velocity.linear.x, 100.0) && near(f.travel.acceleration, 0.0)); // variable dt is not easing
    same(f.at(h.pose, 0.1).position, {13.0, 0.0});
    h.observe(h.pose, 3, 0.01);
    assert(!h.moving() && Forecast::from(h).at(h.pose, 1.0) == h.pose); // no extra stale moving tick
    h.observe({{4.0, 0.0}, 6.0, -64.0}, 4, 0.01);
    assert(h.moving() && near(Forecast::from(h).travel.acceleration, 0.0)); // resuming needs fresh acceleration samples
    h.observe({{7.0, 0.0}, 7.0, -63.0}, 7, 0.01);
    assert(h.samples == 1 && near(Forecast::from(h).travel.acceleration, 0.0)); // no acceleration across gaps
    h.observe({{2000.0, 0.0}, 0.0, 0.0}, 8, 0.01);
    assert(!h.moving() && h.samples == 0); // a startpos/teleport is not huge ongoing velocity
    h.observe({{2001.0, 0.0}, 0.0, 0.0}, 9, 0.01);
    assert(h.moving());
    h.observe({{std::numeric_limits<double>::quiet_NaN(), 0.0}, 0.0, 0.0}, 10, 0.01);
    assert(!h.moving() && h.pose.finite());

    h = {};
    for (int tick = 0; tick <= 2; ++tick) {
        double t = tick * 0.01;
        h.observe({{100.0 * t + 50.0 * t * t, 0.0}, 0.0, 0.0}, tick, 0.01);
    }
    f = Forecast::from(h);
    assert(near(f.travel.acceleration, 100.0));
    same(f.at(h.pose, 0.1).position, {100.0 * 0.12 + 50.0 * 0.12 * 0.12, 0.0});
    assert(near(ScalarMotion::bounded(1.0, -3.0).distance(10.0), 1.0 / 6.0)); // exact stop, not residual drift or reversal
    assert(near(ScalarMotion::bounded(-1.0, 3.0).distance(10.0), -1.0 / 6.0));
    auto fast = ScalarMotion::bounded(100.0, 10000.0);
    assert(near(fast.speed + fast.acceleration * fast.accelerateFor, 300.0)); // bounded extrapolation

    // Recover an actual circle from two sampled chords, rather than using a
    // straight tangent or inventing vector acceleration from its curvature.
    h = {};
    constexpr double radius = 30.0, omega = 2.0;
    for (int tick = 0; tick <= 2; ++tick) {
        double angle = omega * tick * 0.01;
        h.observe({{radius * std::cos(angle), radius * std::sin(angle)}, 0.0, 0.0}, tick, 0.01);
    }
    f = Forecast::from(h);
    assert(near(f.turn, omega));
    same(f.at(h.pose, 0.1).position, {radius * std::cos(omega * 0.12), radius * std::sin(omega * 0.12)}, 1e-6);

    // Both easing and curvature can be present, and the integral remains stable
    // at tiny turn angles (where direct complex subtraction loses precision).
    for (double turn : {0.0, 1e-7, 0.1, 5.0, -8.0}) {
        auto analytic = Forecast::integrate(100.0, 70.0, turn, 0.1);
        std::complex<double> numerical{};
        constexpr int parts = 10000;
        for (int i = 0; i < parts; ++i) {
            double t = (i + 0.5) * 0.1 / parts;
            numerical += std::polar((100.0 + 70.0 * t) * 0.1 / parts, turn * t);
        }
        assert(std::abs(analytic - numerical) < 1e-7);
    }
    h = {};
    h.observe({{0.0, 0.0}, 0.0, 0.0}, 0, 0.01);
    h.observe({{1.0, 0.0}, 1.0, 2.0}, 1, 0.01);
    h.observe({{1.0 + 1.1 * std::cos(0.02), 1.1 * std::sin(0.02)}, 2.1, 4.2}, 2, 0.01);
    f = Forecast::from(h);
    assert(f.travel.acceleration > 0.0 && f.turn > 0.0 && f.spinX.acceleration > 0.0 && f.spinY.acceleration > 0.0);
}

static void trajectories() {
    auto move = *snapshot(NativeCommand{}, ease);
    NativeCommand native;
    native.m_commandType = 1;
    auto rotate = *snapshot(native, ease);
    assert(rotate.kind == CommandKind::Rotate);
    native.m_targetPlayer = 1;
    assert(!snapshot(native, ease)); // player-targeted rotation depends on future real input
    std::array<Command, 2> commands{move, rotate};
    Trajectory trajectory;
    trajectory.base = {{10.0, 0.0}, 13.0, 27.0};
    trajectory.model = Model::Translation;
    trajectory.commands = {0};
    auto at = [&](double seconds) {
        return trajectory.at(seconds, [&](std::size_t i) {
            return std::pair<Command const&, double>{commands[i], commands[i].time.value(seconds, ease)};
        });
    };
    assert(at(0.0) == trajectory.base); // restoration is bit-for-bit, never an easing evaluation
    same(at(0.25).position, {40.0, -15.0});
    same(at(100.0).position, {100.0, -45.0});
    trajectory.commands = {0, 0}; // independent simultaneous moves add once each
    same(at(0.25).position, {70.0, -30.0});
    trajectory.model = Model::Orbit;
    trajectory.commands = {1};
    trajectory.center = {0.0, 0.0};
    auto pose = at(0.25);
    same(pose.position, {0.0, -10.0}); // clockwise, not a mirrored orbit
    assert(near(pose.rotationX, 103.0) && near(pose.rotationY, 117.0));
    commands[1].lockRotation = true;
    pose = at(0.25);
    same(pose.position, {0.0, -10.0});
    assert(pose.rotationX == 13.0 && pose.rotationY == 27.0);
    commands[1].time.frozen = true;
    assert(at(1.0) == trajectory.base);
    commands[1].lockRotation = false;
    trajectory.observed.spinX = ScalarMotion::bounded(100.0, 0.0);
    trajectory.observed.spinY = ScalarMotion::bounded(150.0, 0.0);
    assert(at(1.0) == trajectory.base); // a paused native spin cannot keep coasting from old samples
    trajectory.model = Model::Observed;
    trajectory.observed.direction = {1.0, 0.0};
    trajectory.observed.travel = ScalarMotion::bounded(50.0, 0.0);
    same(at(0.1).position, {15.0, 0.0}); // unsupported combinations keep a bounded observed model
    assert(at(std::numeric_limits<double>::infinity()) == trajectory.base);
}

int main() {
    timelines();
    cachingAndPhase();
    nativeClocks();
    observedMotion();
    trajectories();
}
