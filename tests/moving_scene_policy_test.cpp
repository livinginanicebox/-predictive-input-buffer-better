#define near
#define far
#include "../src/moving_scene_policy.hpp"
#undef near
#undef far
#include <cassert>
#include <chrono>
#include <iostream>
#include <random>

using namespace moving_scene_policy;
static bool close(double a, double b, double tol = 0.0001) { return std::abs(a - b) <= tol; }
static void same(Vec a, Vec b, double tol = 0.0001) {
    if (!close(a.x, b.x, tol) || !close(a.y, b.y, tol)) std::cerr << "actual (" << a.x << "," << a.y << ") expected (" << b.x << "," << b.y << ")\n";
    assert(close(a.x, b.x, tol) && close(a.y, b.y, tol));
}
// Deterministic stand-in, NOT GD's evaluator or a native integration test.
static double ease(double t, int kind, double rate) { return kind == 2 ? std::pow(t, rate) : t; }
static Body body(Vec at = {}) { Body b; b.base.position = b.lastPosition = at; return b; }
static Action move(Index target, Vec delta, double duration = 1.0) {
    Action a; a.target = target; a.curve.offset = delta; a.curve.time = {duration, 0.0, 0, 2.0, false, true}; return a;
}
static Action rotate(Index target, Index pivot, double degrees, int center = 1) {
    auto a = move(target, {}); a.pivot = pivot; a.centerKey = center;
    a.curve.kind = CommandKind::Rotate; a.curve.degrees = degrees; return a;
}
static Action follow(Index target, Index pivot, Vec mod, int center = 1) {
    Action a; a.follow = true; a.target = target; a.pivot = pivot; a.followMod = mod; a.centerKey = center; return a;
}
static Event actionEvent(Action a) { Event e; e.kind = EventKind::Action; e.action = a; return e; }
static Scene simple() {
    Scene s; s.bodies = {body({10, 0}), body()};
    s.groups.resize(2); s.groups[0].members = {0}; s.groups[1].members = {1}; return s;
}
static void activeAndPhase() {
    Scene s = simple();
    s.actions = {move(0, {100, -20}), move(0, {-50, 10})};
    Timeline t; t.reset(s, {0.01, 1.0, false});
    for (int run = 0; run < 50; ++run) {
        t.begin();
        for (int i = 1; i <= 150; ++i) {
            auto const& f = t.next(ease);
            same(f.bodies[0].pose.position, {10 + 50 * std::min(1.0, i * 0.01), -10 * std::min(1.0, i * 0.01)}, 0.0002);
            assert(!f.barrier && f.bodies[0].certain);
            t.afterCollisions({static_cast<double>(i), 0}, ease);
        }
    }
    assert(t.worldSteps == 150 && t.cacheHits == 49 * 150 && t.rebuilds == 0);
    assert(s.bodies[0].base.position == (Vec{10, 0}) && s.actions[0].curve.time.elapsed == 0.0); // immutable live snapshot
    s.actions.resize(1); s.actions[0].curve.skipFirstStep = true;
    for (bool advanced : {false, true}) for (double first : {0.2, 1.0}) {
        t.reset(s, {0.01, first, advanced}); t.begin();
        same(t.next(ease).bodies[0].pose.position, {10, 0});
        t.afterCollisions({}, ease);
        auto p = t.next(ease).bodies[0].pose.position;
        same(p, advanced ? Vec{10, 0} : Vec{11, -0.2});
        t.afterCollisions({}, ease);
        p = t.next(ease).bodies[0].pose.position;
        same(p, advanced ? Vec{11, -0.2} : Vec{12, -0.4});
    }
    // A pre-player input advances a partial first command clock exactly once.
    s.actions[0].curve.skipFirstStep = false;
    t.reset(s, {0.01, 0.2, false}); t.begin();
    same(t.next(ease).bodies[0].pose.position, {10.2, -0.04});
    // A callback inside real P1 reuses the world's current pose AND previous-position.
    s.bodies[0].lastPosition = {9, 0};
    t.reset(s, {0.01, 0.2, true}); t.begin();
    auto const& f = t.next(ease);
    same(f.bodies[0].pose.position, {10, 0}); same(f.bodies[0].previous, {9, 0});
    t.afterCollisions({}, ease);
    same(t.next(ease).bodies[0].previous, {10, 0});
    // Instantaneous ordinary commands do not get rejected as unsupported.
    s.actions[0] = move(0, {20, 0}, 0); s.actions[0].curve.skipFirstStep = true;
    t.reset(s, {0.01, 1.0, false}); t.begin();
    same(t.next(ease).bodies[0].pose.position, {10, 0}); t.afterCollisions({}, ease);
    same(t.next(ease).bodies[0].pose.position, {30, 0});
}
static void compoundTransforms() {
    auto s = simple();
    s.actions = {move(0, {4, 0}), rotate(0, 1, 180)};
    Engine e; e.reset(s); e.step(0.5, ease);
    same(e.bodies[0].pose.position, {2, -10}); // orbit, then target's move claimed once
    assert(close(e.bodies[0].pose.rotationX, 90));
    e.step(0.5, ease); same(e.bodies[0].pose.position, {-8, -2}); // not cumulative rotation + cumulative translation
    auto original = e.bodies[0].pose; e.step(0.5, ease); assert(e.bodies[0].pose == original);
    // Moving pivot from an earlier rotation. Translation of that pivot is not
    // applied until the later move pass; changing rotation order changes the result.
    s.bodies.push_back(body({0, 10})); s.groups.push_back({{2}, true});
    s.actions = {rotate(1, 2, 180, 2), rotate(0, 1, 180, 1), move(1, {4, 0})};
    e.reset(s); e.step(0.5, ease);
    same(e.bodies[1].pose.position, {-8, 10});
    same(e.bodies[0].pose.position, {-18, -8});
    std::swap(s.actions[0], s.actions[1]); e.reset(s); e.step(0.5, ease);
    same(e.bodies[0].pose.position, {0, -10});
    // Shared membership and two different pivots remain ordered, not summed.
    s = simple(); s.bodies.push_back(body({0, 10})); s.groups[1].members.push_back(0);
    s.actions = {rotate(0, 1, 180, 1), rotate(1, 2, 180, 2)};
    e.reset(s); e.step(0.5, ease); same(e.bodies[0].pose.position, {-20, 10});
    // Same (target, centre) pair combines per-step angles but only unlocked spin.
    s = simple(); auto locked = rotate(0, 1, 90); locked.curve.lockRotation = true;
    s.actions = {locked, rotate(0, 1, 90)};
    e.reset(s); e.step(1, ease); same(e.bodies[0].pose.position, {-10, 0});
    assert(close(e.bodies[0].pose.rotationX, 90));
    // A missing/zero centre is native spin-in-place, with independent X/Y spin.
    s.bodies[0].base.rotationX = 13; s.bodies[0].base.rotationY = -17;
    s.actions = {rotate(0, NONE, 90, 0), move(0, {3, 4})};
    e.reset(s); e.step(1, ease); same(e.bodies[0].pose.position, {13, 4});
    assert(e.bodies[0].pose.rotationX == 103 && e.bodies[0].pose.rotationY == 73);
    s.bodies[0].ownRotation = false;
    e.reset(s); e.step(1, ease); assert(e.bodies[0].pose.rotationX == 13);
    // Native area-origin offsets belong to rotation math, not its radius.
    s = simple(); s.bodies[0].base.position = {12, 3}; s.bodies[0].transformOffset = {2, 3};
    s.actions = {rotate(0, 1, 90)};
    e.reset(s); e.step(1, ease); same(e.bodies[0].pose.position, {2, -7});
    s.bodies[0].lockX = true; s.actions = {move(0, {9, 4})};
    e.reset(s); e.step(1, ease); same(e.bodies[0].pose.position, {12, 7});
}
static void followsAndControls() {
    auto s = simple(); s.bodies.push_back(body({20, 20})); s.groups.push_back({{2}, true});
    auto f = follow(0, 1, {2, 0.5}); f.followDuration = 0.02;
    s.actions = {move(1, {100, 20}), f, follow(0, 1, {3, 2}), follow(2, 0, {1, 1})};
    Engine e; e.reset(s); e.step(0.01, ease);
    same(e.bodies[1].pose.position, {1, 0.2}); same(e.bodies[0].pose.position, {13, 0.4});
    same(e.bodies[2].pose.position, {23, 20.4}); // follower leads next node in same step
    // Different centres add instead of overwriting the first pair.
    s.actions.pop_back(); s.actions.push_back(move(2, {0, 100})); s.actions.push_back(follow(0, 2, {1, 1}, 2));
    e.reset(s); e.step(0.01, ease); same(e.bodies[0].pose.position, {13, 1.4});
    // Controls refer to the UID/control ID that CREATED a command, not target group.
    s = simple(); auto a = move(0, {100, 0}); a.source = 77; a.control = 12; s.actions = {a};
    Event pause; pause.kind = EventKind::Control; pause.sources = {77}; pause.operation = Control::Pause;
    Event resume = pause; resume.operation = Control::Resume;
    Event stop = pause; stop.operation = Control::Stop; stop.byControl = true; stop.control = 12;
    s.events = {pause, resume, stop}; s.queue = {{0, {1, 0}, false}, {1, {3, 0}, false}, {2, {5, 0}, false}};
    Timeline t; t.reset(s, {0.01, 1, false}); t.begin();
    for (int i = 1; i <= 8; ++i) {
        auto p = t.next(ease).bodies[0].pose.position;
        double expected = i <= 3 ? 11 : i == 4 ? 12 : 13;
        same(p, {expected, 0}); t.afterCollisions({static_cast<double>(i), 0}, ease);
    }
}
static void futureAndBranches() {
    auto s = simple(); auto a = move(0, {100, 0}); a.curve.skipFirstStep = true;
    s.events = {actionEvent(a)}; s.queue = {{0, {2, 0}, false}};
    Timeline t; t.reset(s, {0.01, 1, false});
    auto run = [&](double speed) {
        std::vector<double> x; t.begin();
        for (int i = 1; i <= 8; ++i) {
            auto const& f = t.next(ease); assert(!f.barrier); x.push_back(f.bodies[0].pose.position.x);
            t.afterCollisions({i * speed, 0}, ease);
        }
        return x;
    };
    auto first = run(1); assert(close(first[0], 10) && close(first[2], 10) && close(first[3], 11));
    auto steps = t.worldSteps; assert(run(1) == first && t.worldSteps == steps);
    auto slow = run(0.5); assert(close(slow[4], 10) && close(slow[5], 11) && slow != first);
    assert(t.rebuilds > 0);
    auto again = run(1); assert(again == first); // rebuilding the branch must not duplicate an action
    // Native queue order is authoritative: a later near trigger waits behind far.
    s.events.push_back(actionEvent(move(0, {0, 100})));
    s.queue = {{0, {20, 0}, false}, {1, {1, 0}, false}};
    t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.afterCollisions({10, 0}, ease);
    same(t.next(ease).bodies[0].pose.position, {10, 0});
    s.reverse = true; s.vertical = true; s.queue = {{1, {0, -2}, false}};
    t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.afterCollisions({100, -2}, ease);
    same(t.next(ease).bodies[0].pose.position, {10, 1}); // equality, vertical, reverse
    s.queue[0].touchBarrier = true;
    t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.afterCollisions({0, -2}, ease);
    assert(t.next(ease).barrier); // unsupported touch cannot masquerade as an empty queue
    // A death before afterCollisions leaves an unfinished prefix that another run can complete.
    s = simple(); t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.begin(); t.next(ease);
    t.afterCollisions({}, ease); assert(!t.next(ease).barrier);
}
static void spawnsTogglesAndLimits() {
    auto s = simple();
    Event child = actionEvent(move(0, {100, 0})); child.once = true; child.action.curve.skipFirstStep = true;
    Event spawn; spawn.kind = EventKind::Spawn; spawn.children = {0}; spawn.target = 0; spawn.delay = 0.02; spawn.source = 77;
    s.events = {child, spawn}; s.queue = {{1, {1, 0}, false}, {1, {4, 0}, false}};
    Timeline t; t.reset(s, {0.01, 1, false}); t.begin();
    for (int i = 1; i <= 8; ++i) {
        auto x = t.next(ease).bodies[0].pose.position.x;
        assert(close(x, i < 4 ? 10 : 10 + i - 3, 0.001));
        t.afterCollisions({static_cast<double>(i), 0}, ease);
    }
    // A toggle also updates the private collision-enabled counter. Its source
    // and spawned targets observe that state, with no live flags touched.
    s = simple(); s.bodies[0].enabledCounter = 1;
    Event off; off.kind = EventKind::Toggle; off.target = 0;
    Event on = off; on.activate = true;
    s.events = {off, on, actionEvent(move(0, {100, 0}))};
    s.events[2].sourceBody = 0;
    s.queue = {{0, {1, 0}, false}, {2, {1, 0}, false}, {1, {3, 0}, false}, {2, {3, 0}, false}};
    t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.afterCollisions({1, 0}, ease);
    auto f = t.next(ease); assert(f.bodies[0].disabled && f.bodies[0].enabledCounter == 0);
    same(f.bodies[0].pose.position, {10, 0}); t.afterCollisions({3, 0}, ease);
    f = t.next(ease); assert(!f.bodies[0].disabled && f.bodies[0].enabledCounter == 1);
    same(f.bodies[0].pose.position, {11, 0});
    // A group loop cannot recurse unboundedly in the same phase.
    s = simple(); spawn = {}; spawn.kind = EventKind::Spawn; spawn.target = 0; spawn.children = {0};
    s.events = {spawn}; s.queue = {{0, {}, false}};
    t.reset(s, {0.01, 1, false}); t.begin(); t.next(ease); t.afterCollisions({}, ease);
    assert(!t.next(ease).barrier);
    // Explicit uncertainty propagates through a moving pivot and Follow leader.
    s = simple(); s.bodies[1].uncertain = true; s.actions = {rotate(0, 1, 90)};
    Engine e; e.reset(s); e.step(0.01, ease); assert(!e.bodies[0].certain);
    s.actions = {follow(0, 1, {1, 1})}; e.reset(s); e.step(0.01, ease); assert(!e.bodies[0].certain);
    s.truncated = true; t.reset(s, {0.01, 1, false}); t.begin(); assert(t.next(ease).barrier);
    s = simple(); s.groups[0].members.push_back(99); assert(!s.bounded());
    s = simple(); s.events.resize(Limits::EVENTS + 1); assert(!s.bounded());
    s = simple(); t.reset(s, {0.01, 1, false}); t.begin();
    for (int i = 0; i < Limits::STEPS; ++i) { assert(!t.next(ease).barrier); t.afterCollisions({}, ease); }
    assert(t.next(ease).barrier && t.cachedFrames() <= Limits::CACHE_FRAMES);
    // Cache cap: repeated candidates rebuild only private scalar state and remain identical.
    s.bodies.resize(2048, body()); s.actions = {move(0, {100, 0})};
    t.reset(s, {0.01, 1, false});
    for (int run = 0; run < 3; ++run) {
        t.begin(); for (int i = 1; i <= 100; ++i) {
            same(t.next(ease).bodies[0].pose.position, {10.0 + i, 0}, 0.001); t.afterCollisions({}, ease);
        }
    }
    assert(t.cachedFrames() == Limits::CACHE_CELLS / s.bodies.size());
}
static void ordinaryInputPreview() {
    auto exact = simple(); exact.truncated = true;
    exact.actions = {move(0, {100, 0})}; exact.bodies[1].uncertain = true;
    Event barrier; barrier.kind = EventKind::Barrier;
    Event uncertain; uncertain.kind = EventKind::Uncertain; uncertain.children = {0};
    exact.events = {barrier, uncertain};
    exact.queue = {{0, {0, 0}, false}, {1, {1, 0}, true}};
    auto preview = inputPreview(exact);
    assert(preview && preview->bounded() && !exact.bounded());
    assert(exact.events[0].kind == EventKind::Barrier && exact.queue[1].touchBarrier && !exact.queue[1].alreadyTouched);
    assert(preview->events[0].kind == EventKind::Ignore && preview->events[1].kind == EventKind::Uncertain);
    assert(preview->queue[1].alreadyTouched && !preview->queue[1].touchBarrier && preview->bodies[1].uncertain);
    Timeline strict, ordinary;
    strict.reset(exact, {0.01, 1, false}); strict.begin(); assert(strict.next(ease).barrier);
    ordinary.reset(*preview, {0.01, 1, false}); ordinary.begin();
    for (int i = 1; i <= 8; ++i) {
        auto const& frame = ordinary.next(ease); assert(!frame.barrier && !frame.bodies[1].certain);
        same(frame.bodies[0].pose.position, {10.0 + i, 0}); // known motion still advances
        ordinary.afterCollisions({static_cast<double>(i), 0}, ease); assert(ordinary.coveredAfterCollisions());
    }
    // A preview relaxes coverage only, NEVER bounds/indices/graph validation.
    auto invalid = exact; invalid.groups[0].members.push_back(999); assert(!inputPreview(invalid));
    invalid = exact; invalid.queue[0].event = 99; assert(!inputPreview(invalid));
    invalid = exact; invalid.events.resize(Limits::EVENTS + 1); assert(!inputPreview(invalid));
    invalid = exact; invalid.moveOrder = {0, 0}; assert(!inputPreview(invalid));
    invalid = exact; invalid.pending = {{99, 0}}; assert(!inputPreview(invalid));
    invalid = exact; invalid.queue[0].at.x = std::numeric_limits<double>::infinity(); assert(!inputPreview(invalid));
    // Ordinary estimates still stop at the same bounded work/step limits.
    ordinary.reset(*preview, {0.01, 1, false}); ordinary.begin();
    for (int i = 0; i < Limits::STEPS; ++i) { assert(!ordinary.next(ease).barrier); ordinary.afterCollisions({}, ease); }
    assert(ordinary.next(ease).barrier);
}
static void verificationAndReversals() {
    Verification v;
    Pose expected{{100, 20}, 359.99, 12};
    Pose actual{{100.005, 20}, -0.01, 12};
    assert(v.observe(expected, actual, 10, 12) && !v.suspect(10));
    actual.position.x += 1;
    assert(!v.observe(expected, actual, 11, 12) && v.suspect(22) && !v.suspect(23));
    for (int i = 0; i < 3; ++i) assert(v.observe(expected, expected, 12 + i, 12));
    assert(!v.suspect(14) && v.failures == 1);
    actual.position.x = std::numeric_limits<double>::quiet_NaN();
    assert(!v.observe(expected, actual, 20, 12));
    auto s = simple(); auto a = move(0, {200, -300}); a.curve.time.easing = 6;
    s.actions = {a}; Engine e; e.reset(s);
    auto oscillating = [](double t, int, double) { return t + 0.8 * std::sin(t * 4.0 * moving_object_policy::PI); };
    float clock = 0; Vec cumulative, applied;
    bool reversed = false; double previous = 0;
    for (int i = 0; i < 100; ++i) {
        if (clock < 1.f) {
            clock += 0.01f;
            double t = static_cast<float>(std::min(1.0, static_cast<double>(clock)));
            double progress = oscillating(t, 6, 2);
            Vec share{a.curve.share(200, progress), a.curve.share(-300, progress)};
            auto delta = share - applied; applied = share;
            cumulative = cumulative + Vec{static_cast<float>(delta.x), static_cast<float>(delta.y)};
            reversed = reversed || progress < previous; previous = progress;
        }
        e.step(0.01, oscillating);
        same(e.bodies[0].pose.position, Vec{10, 0} + cumulative);
    }
    assert(reversed); e.step(1, oscillating); // completes; no constant-speed tail after the endpoint
    auto final = e.bodies[0].pose; e.step(1, oscillating); assert(e.bodies[0].pose == final);
}
static void randomizedBranchOracle() {
    auto s = simple();
    Event toggle; toggle.kind = EventKind::Toggle; toggle.target = 0; toggle.activate = false;
    s.events = {actionEvent(move(0, {100, 50})), toggle, actionEvent(rotate(0, 1, 360))};
    s.queue = {{0, {3, 0}, false}, {1, {7, 0}, false}, {2, {9, 0}, false}};
    Timeline t; t.reset(s, {0.01, 0.35, false});
    std::mt19937 rng(137);
    for (int run = 0; run < 100; ++run) {
        Engine reference; reference.reset(s); t.begin(); Index cursor = 0;
        double x = 0;
        int length = 5 + static_cast<int>(rng() % 35); // includes death before a cached tail
        for (int step = 1; step <= length; ++step) {
            reference.step(step == 1 ? 0.0035 : 0.01, ease);
            auto const& frame = t.next(ease);
            assert(frame.bodies.size() == reference.bodies.size() && !frame.barrier);
            for (Index i = 0; i < frame.bodies.size(); ++i) {
                assert(frame.bodies[i].pose == reference.bodies[i].pose);
                assert(frame.bodies[i].disabled == reference.bodies[i].disabled);
            }
            x += static_cast<double>(rng() % 100) / 100;
            Index after = cursor;
            while (after < s.queue.size() && x >= s.queue[after].at.x) ++after;
            reference.cross(cursor, after); cursor = after; t.afterCollisions({x, 0}, ease);
            assert(t.coveredAfterCollisions());
        }
    }
    assert(t.rebuilds > 0 && t.cacheHits > 0);
}
static void spatial() {
    std::mt19937 rng(7291); std::uniform_real_distribution<double> coord(-6000, 6000), size(1, 300);
    std::vector<Bounds> b;
    for (int i = 0; i < 1000; ++i) { double x = coord(rng), y = coord(rng); b.push_back({x, y, x + size(rng), y + size(rng)}); }
    b.push_back({-100000, -20, 100000, 20}); // overflow; negative X; spanning cell boundaries
    SpatialIndex index; index.reset(b);
    for (int i = 0; i < 2000; ++i) {
        double x = coord(rng), y = coord(rng); Bounds q{x, y, x + size(rng), y + size(rng)};
        std::vector<Index> actual, expected;
        index.query(q, [&](Index n) { actual.push_back(n); });
        for (Index n = 0; n < b.size(); ++n) if (b[n].intersects(q)) expected.push_back(n);
        std::sort(actual.begin(), actual.end()); assert(actual == expected);
    }
}
static void denseStress() {
    Scene s; s.bodies.push_back(body()); s.groups.push_back({{0}, true});
    for (int i = 0; i < 600; ++i) {
        s.bodies.push_back(body({static_cast<double>(i * 3), 20})); s.groups.push_back({{static_cast<Index>(i + 1)}, true});
        auto m = move(static_cast<Index>(i + 1), {i % 2 ? 800.0 : -800.0, 50}, 0.8);
        m.curve.time.easing = 2; s.actions.push_back(m);
        if (i % 2 == 0) s.actions.push_back(rotate(static_cast<Index>(i + 1), 0, 720));
    }
    Timeline t; t.reset(s, {1.0 / 240, 1, false});
    auto start = std::chrono::steady_clock::now();
    double checksum = 0;
    for (int run = 0; run < 40; ++run) {
        t.begin(); for (int i = 0; i < 160; ++i) {
            auto const& f = t.next(ease); assert(!f.barrier && f.bodies.size() == 601);
            checksum += f.bodies[300].pose.position.x;
            t.afterCollisions({static_cast<double>(i), 0}, ease);
        }
    }
    assert(std::isfinite(checksum) && t.worldSteps == 160 && t.cacheHits == 39 * 160 && t.rebuilds == 0);
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "Synthetic scene: 900 actions, 601 bodies, 40 x 160 frames: " << ms << " ms; "
              << t.worldSteps << " world steps, " << t.cacheHits << " cached frames (not a game benchmark)\n";
}
int main() {
    activeAndPhase(); compoundTransforms(); followsAndControls(); futureAndBranches();
    spawnsTogglesAndLimits(); ordinaryInputPreview(); verificationAndReversals(); randomizedBranchOracle(); spatial(); denseStress();
}
