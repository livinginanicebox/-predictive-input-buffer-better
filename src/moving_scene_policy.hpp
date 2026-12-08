#pragma once

#include "moving_object_policy.hpp"
#include <cstdint>
#include <unordered_map>
#include <utility>

// A bounded, private world of scalar snapshots. No engine objects, callbacks to
// triggers, action-manager stepping, or writes through native pointers live here.
// Time is in seconds. Inputs to the queue are the ghost P1's *post-collision*
// position, not an extrapolation of the real player's speed.
namespace moving_scene_policy {
    using moving_object_policy::Command;
    using moving_object_policy::CommandKind;
    using moving_object_policy::Forecast;
    using moving_object_policy::Pose;
    using moving_object_policy::StepTiming;
    using moving_object_policy::Vec;
    using Index = std::size_t;
    constexpr Index NONE = std::numeric_limits<Index>::max();

    struct Limits {
        static constexpr Index BODIES = 8192, GROUPS = 10000, ACTIONS = 4096, EVENTS = 4096;
        static constexpr Index LINKS = 131072, PENDING = 4096, FIRES_PER_STEP = 8192;
        static constexpr Index CACHE_CELLS = 131072, CACHE_FRAMES = 1024;
        static constexpr int STEPS = 4096;
    };

    struct Body {
        Pose base;
        Vec lastPosition, transformOffset;
        Forecast observed;
        int enabledCounter = 0;
        bool disabled = false, ownRotation = true, lockX = false, uncertain = false, temporarilyDisabled = false;
    };
    struct Group {
        std::vector<Index> members;
        bool enabled = true;
    };
    struct Action {
        Command curve;
        Index target = NONE, pivot = NONE;
        int centerKey = 0, source = 0, control = 0;
        bool follow = false, paused = false, done = false;
        Vec followMod;
        double followDuration = -1.0, followElapsed = 0.0;
    };
    enum class EventKind { Ignore, Action, Spawn, Toggle, Control, Uncertain, Barrier };
    enum class Control { Stop, Pause, Resume };
    struct Event {
        EventKind kind = EventKind::Ignore;
        Action action;
        Index sourceBody = NONE, target = NONE;
        std::vector<Index> children; // spawn members OR groups made uncertain
        std::vector<int> sources;   // control by trigger UID (not its target group)
        double delay = 0.0;
        int source = 0, control = 0;
        Control operation = Control::Stop;
        bool activate = false, byControl = false, once = false, used = false;
    };
    struct Crossing {
        Index event = NONE;
        Vec at;
        bool touchBarrier = false, alreadyTouched = false;
    };
    struct Pending {
        Index event = NONE;
        double remaining = 0.0;
        int source = 0, control = 0;
        bool children = false, paused = false, done = false;
    };
    struct Scene {
        std::vector<Body> bodies;
        std::vector<Group> groups;
        std::vector<Action> actions;
        std::vector<Index> moveOrder;
        std::vector<Event> events;
        std::vector<Crossing> queue; // native order and native cursor, never re-sorted
        std::vector<Pending> pending;
        bool reverse = false, vertical = false, replaceRotation = false, truncated = false;

        bool bounded() const {
            if (truncated || bodies.size() > Limits::BODIES || groups.size() > Limits::GROUPS ||
                actions.size() > Limits::ACTIONS || events.size() > Limits::EVENTS ||
                queue.size() > Limits::EVENTS || pending.size() > Limits::PENDING) return false;
            Index links = 0;
            for (auto const& g : groups) {
                links += g.members.size();
                if (links > Limits::LINKS) return false;
                for (auto i : g.members) if (i >= bodies.size()) return false;
            }
            for (auto const& e : events) {
                links += e.children.size() + e.sources.size();
                if (links > Limits::LINKS || (e.sourceBody != NONE && e.sourceBody >= bodies.size())) return false;
                if (e.kind == EventKind::Spawn || e.kind == EventKind::Toggle)
                    for (auto i : e.children) if (i >= events.size()) return false;
                if (e.kind == EventKind::Uncertain) for (auto i : e.children) if (i >= groups.size()) return false;
            }
            if (!moveOrder.empty()) {
                if (moveOrder.size() != groups.size()) return false;
                std::vector<bool> seen(groups.size(), false);
                for (auto i : moveOrder) {
                    if (i >= groups.size() || seen[i]) return false;
                    seen[i] = true;
                }
            }
            for (auto const& q : queue) if (q.event >= events.size() || !q.at.finite()) return false;
            for (auto const& p : pending) if (p.event >= events.size() || !std::isfinite(p.remaining)) return false;
            return true;
        }
    };
    // A user-supplied edge may use an explicitly best-effort preview, just as
    // ordinary buffering could before strict motion coverage was introduced.
    // This COPY never weakens the scene used to justify automatic/literal input.
    // Structural validation still applies: removing a coverage boundary is not
    // permission to follow invalid indices or execute an oversized graph.
    inline std::optional<Scene> inputPreview(Scene const& strict) {
        Scene preview = strict;
        preview.truncated = false;
        for (auto& e : preview.events) if (e.kind == EventKind::Barrier) e.kind = EventKind::Ignore;
        for (auto& q : preview.queue) if (q.touchBarrier) {
            q.touchBarrier = false;
            q.alreadyTouched = true; // do not invent activation from an X crossing
        }
        if (!preview.bounded()) return std::nullopt;
        return preview;
    }

    struct State {
        Pose pose;
        Vec previous;
        int enabledCounter = 0;
        bool disabled = false, certain = true;
    };
    struct Frame {
        std::vector<State> bodies;
        // Queue actions run AFTER this frame's collisions. -1 means that a ghost
        // died before reaching that phase; a later candidate may still reach it.
        int crossedAfter = -1;
        bool barrier = false, afterBarrier = false;
    };

    class Engine {
        Scene const* scene = nullptr;
        std::vector<Action> actions;
        std::vector<Pending> pending;
        std::vector<bool> enabled, used;
        struct Move { Vec delta; bool claimed = false; };
        struct Rotation { Index target, pivot; int key; float angle = 0.f, spin = 0.f; };
        struct Follow { Index target, pivot; int key; Vec mod; };
        std::vector<Move> moves;
        std::vector<Rotation> rotations;
        std::vector<Follow> follows;
        std::unordered_map<std::uint64_t, Index> rotationSlots, followSlots;
        std::vector<bool> spawnedGroups;
        Index fires = 0;
        double elapsed = 0.0;

        static std::uint64_t pairKey(Index target, int center) {
            return (static_cast<std::uint64_t>(target) << 32) | static_cast<std::uint32_t>(center);
        }
        bool validGroup(Index g) const { return scene && g < scene->groups.size(); }
        template <typename Fn> void members(Index group, Fn fn) {
            if (!validGroup(group)) { barrier = true; return; }
            for (auto i : scene->groups[group].members) fn(i, bodies[i]);
        }
        void uncertain(Index group) { members(group, [](Index, State& s) { s.certain = false; }); }
        static bool match(int source, int control, Event const& e) {
            return e.byControl ? control == e.control :
                std::find(e.sources.begin(), e.sources.end(), source) != e.sources.end();
        }
        void spawnChildren(Index index, double overshoot, int depth) {
            if (index >= scene->events.size()) { barrier = true; return; }
            auto const& e = scene->events[index];
            if (validGroup(e.target)) {
                // A group can be spawned only once in a native head/tail phase.
                if (spawnedGroups[e.target]) return;
                spawnedGroups[e.target] = true;
            }
            for (auto child : e.children) fire(child, overshoot, true, depth + 1);
        }
        void schedule(Pending p) {
            if (pending.size() >= Limits::PENDING || !std::isfinite(p.remaining)) barrier = true;
            else pending.push_back(p);
        }
        void addAction(Action a) {
            if (!validGroup(a.target) || (a.pivot != NONE && a.pivot >= bodies.size())) { barrier = true; return; }
            if (scene->replaceRotation && !a.follow && a.curve.kind == CommandKind::Rotate) {
                for (auto& old : actions) if (!old.follow && old.curve.kind == CommandKind::Rotate &&
                    old.target == a.target && old.centerKey == a.centerKey) old.done = true;
            }
            if (actions.size() >= Limits::ACTIONS) {
                std::erase_if(actions, [](Action const& v) { return v.done; });
            }
            if (actions.size() >= Limits::ACTIONS) { barrier = true; return; }
            actions.push_back(std::move(a));
        }
        void fire(Index index, double overshoot, bool spawned, int depth) {
            if (barrier) return;
            if (index >= scene->events.size() || ++fires > Limits::FIRES_PER_STEP || depth > 64) { barrier = true; return; }
            auto const& e = scene->events[index];
            if (e.sourceBody != NONE && (bodies[e.sourceBody].disabled || scene->bodies[e.sourceBody].temporarilyDisabled)) return;
            if (spawned && e.once && used[index]) return;
            if (spawned) used[index] = true;
            switch (e.kind) {
                case EventKind::Ignore: break;
                case EventKind::Action: addAction(e.action); break;
                case EventKind::Spawn:
                    if (e.delay > overshoot) schedule({index, static_cast<float>(e.delay - overshoot), e.source, e.control, true});
                    else spawnChildren(index, std::max(0.0, overshoot - e.delay), depth);
                    break;
                case EventKind::Toggle:
                    if (!validGroup(e.target)) { barrier = true; break; }
                    if (enabled[e.target] != e.activate) {
                        enabled[e.target] = e.activate;
                        members(e.target, [&](Index, State& s) {
                            s.enabledCounter += e.activate ? 1 : -1;
                            s.disabled = s.enabledCounter < 1;
                        });
                    }
                    // Toggle ON also spawns the group's spawn-triggered members.
                    if (e.activate) spawnChildren(index, overshoot, depth);
                    break;
                case EventKind::Control:
                    for (auto& a : actions) if (match(a.source, a.control, e)) {
                        if (e.operation == Control::Stop) a.done = true;
                        else a.paused = e.operation == Control::Pause;
                    }
                    for (auto& p : pending) if (match(p.source, p.control, e)) {
                        if (e.operation == Control::Stop) p.done = true;
                        else p.paused = e.operation == Control::Pause;
                    }
                    break;
                case EventKind::Uncertain:
                    for (auto g : e.children) uncertain(g);
                    break;
                case EventKind::Barrier: barrier = true; break;
            }
        }
        void move(Index target, Vec delta) {
            members(target, [&](Index i, State& s) {
                if (!s.certain) return; // never add a known half to an observed composite
                if (!scene->bodies[i].lockX) s.pose.position.x += delta.x;
                s.pose.position.y += delta.y;
            });
        }
        void rotate(Rotation const& r) {
            Vec center, translation;
            bool centered = r.pivot != NONE;
            if (centered) {
                if (!bodies[r.pivot].certain) uncertain(r.target);
                auto p = bodies[r.pivot].pose.position - scene->bodies[r.pivot].transformOffset;
                center = {static_cast<float>(p.x), static_cast<float>(p.y)};
                auto& m = moves[r.target];
                if (!m.claimed) {
                    translation = {static_cast<float>(m.delta.x), static_cast<float>(m.delta.y)};
                    m.claimed = true;
                }
            }
            // Match the float transform boundary, preserving GD's clockwise sign.
            float radians = -(r.angle * 0.01745329252f);
            float cs = std::cos(radians), sn = std::sin(radians);
            members(r.target, [&](Index i, State& s) {
                if (!s.certain) return;
                auto const& b = scene->bodies[i];
                if (centered) {
                    auto ray = s.pose.position - b.transformOffset - center;
                    float x = static_cast<float>(ray.x), y = static_cast<float>(ray.y);
                    float qx = static_cast<float>(translation.x) + static_cast<float>(cs * static_cast<double>(x) - sn * static_cast<double>(y) + center.x);
                    float qy = static_cast<float>(translation.y) + static_cast<float>(sn * static_cast<double>(x) + cs * static_cast<double>(y) + center.y);
                    s.pose.position = Vec{qx, qy} + b.transformOffset;
                }
                // No centre means spin in place, not an orbit around the target.
                if (b.ownRotation) {
                    s.pose.rotationX = static_cast<float>(static_cast<float>(s.pose.rotationX) + r.spin);
                    s.pose.rotationY = static_cast<float>(static_cast<float>(s.pose.rotationY) + r.spin);
                }
            });
        }
    public:
        std::vector<State> bodies;
        bool barrier = false;
        Index easingSamples = 0;

        void reset(Scene const& definition) {
            scene = &definition;
            barrier = !definition.bounded();
            bodies.clear(); bodies.reserve(definition.bodies.size());
            for (auto const& b : definition.bodies) {
                bodies.push_back({b.base, b.lastPosition, b.enabledCounter, b.disabled, !b.uncertain});
                if (!b.base.finite() || !b.lastPosition.finite() || !b.transformOffset.finite()) barrier = true;
            }
            actions = definition.actions;
            pending = definition.pending;
            enabled.clear(); for (auto const& g : definition.groups) enabled.push_back(g.enabled);
            used.clear(); for (auto const& e : definition.events) used.push_back(e.used);
            moves.assign(definition.groups.size(), {});
            rotations.clear(); follows.clear(); spawnedGroups.assign(definition.groups.size(), false);
            rotationSlots.clear(); followSlots.clear();
            elapsed = 0.0; fires = 0;
        }
        void cross(Index from, Index to) {
            fires = 0; std::fill(spawnedGroups.begin(), spawnedGroups.end(), false); // native tail phase, once after BOTH players
            if (to > scene->queue.size() || from > to) { barrier = true; return; }
            for (Index i = from; i < to; ++i) {
                if (scene->queue[i].alreadyTouched) continue;
                if (scene->queue[i].touchBarrier) { barrier = true; break; }
                fire(scene->queue[i].event, 0.0, false, 0);
            }
        }
        template <typename Ease> void step(double dt, Ease ease) {
            if (barrier || dt == 0.0) return; // real world already advanced before a CBF/P1 callback
            if (!std::isfinite(dt) || dt < 0.0 || dt > 1.0) { barrier = true; return; }
            dt = static_cast<float>(dt);
            for (auto& s : bodies) s.previous = s.pose.position;
            fires = 0; std::fill(spawnedGroups.begin(), spawnedGroups.end(), false);
            Index n = pending.size();
            for (Index i = 0; i < n && !barrier; ++i) {
                if (pending[i].done || pending[i].paused) continue;
                pending[i].remaining -= dt;
                if (pending[i].remaining > 0.0) continue;
                auto p = pending[i]; pending[i].done = true; // callbacks may reallocate the private vector
                if (p.children) spawnChildren(p.event, -p.remaining, 0);
                else fire(p.event, -p.remaining, true, 0);
            }
            std::erase_if(pending, [](Pending const& p) { return p.done; });
            // For unsupported motion use bounded observed increments, never a
            // fresh cumulative guess added on top of a supported component.
            for (Index i = 0; i < bodies.size(); ++i) if (!bodies[i].certain) {
                auto const& b = scene->bodies[i];
                auto before = b.observed.at(b.base, elapsed);
                auto after = b.observed.at(b.base, elapsed + dt);
                bodies[i].pose.position = bodies[i].pose.position + after.position - before.position;
                bodies[i].pose.rotationX += after.rotationX - before.rotationX;
                bodies[i].pose.rotationY += after.rotationY - before.rotationY;
            }
            elapsed += dt;
            std::fill(moves.begin(), moves.end(), Move{});
            rotations.clear(); follows.clear(); rotationSlots.clear(); followSlots.clear();
            for (auto& a : actions) {
                if (a.done || a.paused) continue;
                if (!validGroup(a.target) || (a.pivot != NONE && a.pivot >= bodies.size())) { barrier = true; break; }
                if (a.follow) {
                    if (a.pivot == NONE || !a.followMod.finite() || !std::isfinite(a.followElapsed) ||
                        !std::isfinite(a.followDuration) || a.followDuration < -1.0) { uncertain(a.target); a.done = true; continue; }
                    auto key = pairKey(a.target, a.centerKey);
                    auto [it, added] = followSlots.try_emplace(key, follows.size());
                    if (added) follows.push_back({a.target, a.pivot, a.centerKey, a.followMod});
                    else follows[it->second].mod = a.followMod; // last modifiers, first pair order
                    if (a.curve.skipFirstStep) a.curve.skipFirstStep = false;
                    else a.followElapsed = static_cast<float>(static_cast<float>(a.followElapsed) + static_cast<float>(dt));
                    if (a.followDuration >= 0.0 && a.followElapsed > 0.0 && a.followElapsed >= a.followDuration) a.done = true;
                    continue;
                }
                if (!a.curve.time.valid()) { uncertain(a.target); a.done = true; continue; }
                if (a.curve.skipFirstStep) a.curve.skipFirstStep = false;
                else a.curve.time.elapsed = static_cast<float>(static_cast<float>(a.curve.time.elapsed) + static_cast<float>(dt));
                double progress = a.curve.time.atElapsed(a.curve.time.elapsed, ease);
                ++easingSamples;
                if (!std::isfinite(progress)) { uncertain(a.target); a.done = true; continue; }
                if (a.curve.kind == CommandKind::Move) {
                    moves[a.target].delta = moves[a.target].delta + a.curve.translation(progress);
                    a.curve.applied = a.curve.applied + a.curve.translation(progress);
                }
                else {
                    double delta = a.curve.rotation(progress);
                    a.curve.appliedDegrees += delta;
                    if (delta != 0.0) {
                        auto key = pairKey(a.target, a.centerKey);
                        auto [it, added] = rotationSlots.try_emplace(key, rotations.size());
                        if (added) rotations.push_back({a.target, a.pivot, a.centerKey});
                        auto& r = rotations[it->second];
                        r.angle += static_cast<float>(delta);
                        if (!a.curve.lockRotation) r.spin += static_cast<float>(delta);
                    }
                }
                if (a.curve.time.elapsed > 0.0 && a.curve.time.elapsed >= a.curve.time.duration) a.done = true;
            }
            // Rotations consume the target move node once. A moving centre reads
            // the speculative world at THIS operation, including earlier groups.
            for (auto const& r : rotations) rotate(r);
            auto moveGroup = [&](Index i) {
                if (moves[i].claimed) return;
                auto d = moves[i].delta;
                if (d != Vec{}) move(i, {static_cast<float>(d.x), static_cast<float>(d.y)});
            };
            if (scene->moveOrder.empty()) for (Index i = 0; i < moves.size(); ++i) moveGroup(i);
            else for (auto i : scene->moveOrder) moveGroup(i);
            // Follows run after moves/rotations. Earlier followers can lead later
            // ones; different centres add, identical pairs overwrite modifiers.
            for (auto const& f : follows) {
                if (!bodies[f.pivot].certain) uncertain(f.target);
                Vec d = bodies[f.pivot].pose.position - bodies[f.pivot].previous;
                move(f.target, {static_cast<float>(d.x * f.mod.x), static_cast<float>(d.y * f.mod.y)});
            }
            std::erase_if(actions, [](Action const& a) { return a.done; });
            for (auto const& s : bodies) if (!s.pose.finite()) { barrier = true; break; }
        }
    };

    // Reuse a trajectory prefix across candidates ONLY when the post-collision
    // trigger cursor agrees at every step. At the first divergence rebuild scalar
    // engine state from that prefix, discard its suffix, and branch. No player's
    // candidate, CBF phase, attempt, or live command vector can leak into another.
    class Timeline {
        Scene const* scene = nullptr;
        StepTiming timing;
        Engine engine;
        std::vector<Frame> cache;
        Frame scratch;
        int runStep = 0, engineStep = 0;
        Index cursor = 0, engineCursor = 0;
        bool engineAfter = false;

        double dtAt(int step) const {
            return timing.secondsAt(step) - timing.secondsAt(step - 1);
        }
        template <typename Ease> void sync(int step, Ease ease) {
            if (engineStep == step && !engineAfter) return;
            engine.reset(*scene); engineStep = 0; engineCursor = 0; engineAfter = false; ++rebuilds;
            for (int s = 1; s <= step; ++s) {
                engine.step(dtAt(s), ease); ++worldSteps;
                engineStep = s;
                if (s < step) {
                    int after = cache.at(static_cast<Index>(s - 1)).crossedAfter;
                    if (after < 0) { engine.barrier = true; return; }
                    engine.cross(engineCursor, static_cast<Index>(after));
                    engineCursor = static_cast<Index>(after);
                }
            }
        }
    public:
        Index cacheHits = 0, rebuilds = 0, worldSteps = 0;
        void reset(Scene const& definition, StepTiming phase) {
            scene = &definition; timing = phase; cache.clear(); scratch = {};
            engine.reset(definition); engineStep = 0; engineCursor = 0; engineAfter = false;
            runStep = 0; cursor = 0; cacheHits = rebuilds = worldSteps = 0;
        }
        void begin() { runStep = 0; cursor = 0; }
        template <typename Ease> Frame const& next(Ease ease) {
            ++runStep;
            if (runStep > Limits::STEPS) { scratch.barrier = true; return scratch; }
            if (static_cast<Index>(runStep) <= cache.size()) { ++cacheHits; return cache[static_cast<Index>(runStep - 1)]; }
            if (engineStep != runStep - 1 || (runStep > 1 && !engineAfter)) {
                // The uncached tail is rebuilt on demand, never an unbounded pose table.
                sync(runStep - 1, ease);
                if (runStep > 1 && !engineAfter) { engine.cross(engineCursor, cursor); engineCursor = cursor; }
            }
            engine.step(dtAt(runStep), ease); ++worldSteps;
            engineStep = runStep; engineAfter = false;
            scratch = {engine.bodies, -1, engine.barrier};
            Index maxFrames = std::min(Limits::CACHE_FRAMES, Limits::CACHE_CELLS / std::max<Index>(1, scene->bodies.size()));
            if (cache.size() < maxFrames) { cache.push_back(scratch); return cache.back(); }
            return scratch;
        }
        template <typename Ease> void afterCollisions(Vec player1, Ease ease) {
            if (!scene || runStep <= 0 || runStep > Limits::STEPS) return;
            Index next = cursor;
            while (next < scene->queue.size()) {
                auto const& q = scene->queue[next];
                if (q.alreadyTouched) { ++next; continue; }
                double position = scene->vertical ? player1.y : player1.x;
                double at = scene->vertical ? q.at.y : q.at.x;
                if (!std::isfinite(position) || (scene->reverse ? position > at : position < at)) break;
                ++next;
                if (q.touchBarrier) break;
            }
            bool cached = static_cast<Index>(runStep) <= cache.size();
            int old = cached ? cache[static_cast<Index>(runStep - 1)].crossedAfter : -1;
            if (old == static_cast<int>(next)) { cursor = next; return; }
            if (cached) {
                sync(runStep, ease);
                cache.resize(static_cast<Index>(runStep));
                cache.back().crossedAfter = static_cast<int>(next);
            }
            engine.cross(engineCursor, next);
            if (cached) cache.back().afterBarrier = engine.barrier;
            else scratch.afterBarrier = engine.barrier;
            engineCursor = cursor = next; engineAfter = true;
        }
        Frame const* current() const {
            if (runStep < 1) return nullptr;
            return static_cast<Index>(runStep) <= cache.size() ? &cache[static_cast<Index>(runStep - 1)] : &scratch;
        }
        bool coveredAfterCollisions() const {
            auto const* f = current(); return f && !f->barrier && !f->afterBarrier;
        }
        Index cachedFrames() const { return cache.size(); }
    };

    // Online one-step checks can quarantine a model that disagrees with the
    // actual world. This is evidence of missing/changed motion, not permission to
    // fit a more confident curve to it. Float-scale tolerance avoids flagging
    // distant-coordinate rounding as a new trigger.
    struct Verification {
        int blockedUntil = 0, good = 0, failures = 0;
        double lastError = 0.0;
        bool observe(Pose expected, Pose actual, int tick, int cooldown) {
            lastError = (actual.position - expected.position).length();
            double scale = std::max({1.0, std::abs(actual.position.x), std::abs(actual.position.y)});
            bool agrees = expected.finite() && actual.finite() && lastError <= 0.025 + scale * 2e-6 &&
                std::abs(std::remainder(actual.rotationX - expected.rotationX, 360.0)) <= 0.05 &&
                std::abs(std::remainder(actual.rotationY - expected.rotationY, 360.0)) <= 0.05;
            if (!agrees) { blockedUntil = tick + std::max(1, cooldown); good = 0; ++failures; }
            else if (++good >= 3) blockedUntil = 0;
            return agrees;
        }
        bool suspect(int tick) const { return tick < blockedUntil; }
    };

    struct Bounds {
        double left = 0, bottom = 0, right = 0, top = 0;
        bool intersects(Bounds const& b) const { return left <= b.right && right >= b.left && bottom <= b.top && top >= b.bottom; }
        bool finite() const { return std::isfinite(left) && std::isfinite(bottom) && std::isfinite(right) && std::isfinite(top); }
    };
    // X buckets include tall/sideways geometry without guessing a Y corridor.
    // Huge boxes go in an overflow list instead of allocating thousands of cells.
    class SpatialIndex {
        std::vector<std::pair<int, Index>> cells;
        std::vector<Index> overflow;
        std::vector<Bounds> bounds;
        std::vector<unsigned> seen;
        unsigned stamp = 0;
        static int cell(double x) { return static_cast<int>(std::floor(std::clamp(x / 128.0, -10000000.0, 10000000.0))); }
    public:
        void reset(std::vector<Bounds> boxes) {
            bounds = std::move(boxes); cells.clear(); overflow.clear(); seen.resize(bounds.size());
            for (Index i = 0; i < bounds.size(); ++i) {
                auto const& b = bounds[i];
                if (!b.finite() || cell(b.right) - cell(b.left) > 32) { overflow.push_back(i); continue; }
                for (int c = cell(b.left); c <= cell(b.right); ++c) cells.emplace_back(c, i);
            }
            std::sort(cells.begin(), cells.end());
        }
        template <typename Fn> void query(Bounds q, Fn found) {
            if (++stamp == 0) { std::fill(seen.begin(), seen.end(), 0); stamp = 1; }
            auto visit = [&](Index i) {
                if (seen[i] != stamp && bounds[i].intersects(q)) { seen[i] = stamp; found(i); }
            };
            if (!q.finite() || cell(q.right) - cell(q.left) > 64) {
                for (Index i = 0; i < bounds.size(); ++i) visit(i);
                return;
            }
            auto begin = std::lower_bound(cells.begin(), cells.end(), std::pair<int, Index>{cell(q.left), 0});
            for (auto it = begin; it != cells.end() && it->first <= cell(q.right); ++it) visit(it->second);
            for (auto i : overflow) visit(i);
        }
    };
}
