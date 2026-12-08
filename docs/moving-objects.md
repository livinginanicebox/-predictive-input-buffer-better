# Moving-object prediction (v2.103)

This implementation is a bounded shadow **motion scene**, not a second game instance or a bit-exact GD emulator. It is intended to improve dense ordinary Move/Rotate/Follow sections. No Cobwebs or Amethyst gameplay result is asserted by these changes.

## Components and phase contract

- `src/moving_scene_policy.hpp`: engine-independent scalar scene, private actions/events/spawn timers, candidate-prefix timeline and spatial broad phase.
- `src/moving_object_policy.hpp`: native easing snapshots, float-clock/creation semantics and bounded observation fallback. GD supplies the real easing evaluator.
- `src/moving_object_state.hpp`: borrowed geometry snapshots and restoration, including previous position, enablement, native rect/OBB data and relevant dirty/offset state.
- `src/main.cpp`: read-only collection from the existing group tables, command vectors, registrations, current trigger channel/cursor and pending spawns; native collision integration; real-step mismatch checks.

A simulated step is **world head/actions → both players' physics and collisions → one P1 queue tail**. Both ghosts see the same world pose. An input delivered inside a real player update sees the already-advanced world on its first step; it must not advance it twice. The first CBF remainder affects player physics separately from that world phase. Shadow trigger activation uses post-collision P1 position and the saved native queue order/direction, not an extrapolated speed-based timestamp.

The scalar engine owns copies only. It cannot step GD's action manager, mutate native trigger activation/cursors, or invoke real triggers. Native object positions/rotations/previous positions and enablement are temporarily placed for the collision solver. Overriding native Spawn and TriggerControl virtuals are separately guarded and invalidate real-world snapshots. Player-generated group/spawn/item side effects are explicitly unsupported branches instead of silently reusing an autonomous-queue cache. Native real rect/outer caches are materialized before snapshotting; speculative changes after that snapshot are restored after every candidate, including aborts. Ring/dash state restoration precedes final geometry restoration so its scale setters cannot dirty the returned collision snapshot. Node float positions remain distinct from GD double positions. A native position is not a hitbox centre: asymmetric box offsets are applied by GD's getters, not rotated as a position offset.

## Composition and branching

Per-step moves accumulate into private group move nodes. Rotation contributions combine by `(target group, centre)` in first registration order; a centred operation claims the target's translation once. Different centres and overlapping memberships operate on the shared evolving pose. Lock-rotation and per-object own-rotation permissions are independent. No valid centre means own-spin in place. Ordinary group Follow consumes the leader's post-transform displacement; same-pair modifiers overwrite, different pairs add, and chains retain order.

The timeline caches collision-time body states. A cached prefix is valid only while every earlier candidate's post-collision queue cursor agrees. At a different crossing tick, reconstruct scalar state, keep the common prefix and discard the old suffix. This is safe only because supported motion has no other candidate-player dependency: player/camera locks and other such dependencies are not passed off as ordinary autonomous actions. Phases, live trigger changes, attempts, time steps and coverage changes invalidate collection. A dead candidate's unexecuted tail cannot be mistaken for an executed tail.

Incoming collection includes decorative centre/trigger dependencies without making every decoration a collision mover. Selection sums overlapping group reach **before** assigning all memberships, so a far object selected by a later group cannot lose an earlier group transform. Cyclic/unbounded dependencies expand collection. Native collision lists are supplemented through an X-bucket index, deduplicated with stable supplementary ordering; native source entries retain their own order and real section tables remain untouched.

## Confidence and non-goals

Supported lookahead includes ordinary unremapped movement, simple unremapped/unordered Spawn/Toggle chains, native pending spawns, and creator-UID/control-ID Stop/Pause/Resume. Active touch/count/collision/event/timer registrations are traced for possible affected motion, not executed on guessed outcomes. Known area/enter/exit, advanced/dynamic/player-follow and linked/parent transforms are uncertain. Channel/timewarp/gameplay changes, random/remapped/ordered spawns and unknown trigger kinds end coverage when crossed. A small allowlist of visual/camera/audio entries avoids unnecessary barriers; camera-dependent movement itself is not supported.

An observed curve is useful fallback geometry but **not a bound on an unsupported future**. An unbounded unknown potentially affecting collision cannot be excluded just because its guessed position is far away, or because its current group is disabled. It can stop the whole forecast. This is deliberately more conservative than returning a false safe horizon. The current real already-advanced world pose is still known even when a future step is not.

Where the real world phase and next time step are comparable, an independent one-step probe is compared with the next actual update. Mismatches quarantine the object's forecast for a short interval (or until repeated comparable agreement). They do not fit a new supposedly exact curve. Reset/attempt/policy invalidation clears that history. A one-step agreement is not validation of future trigger semantics.

Unknown coverage, step/storage limits and motion-time-budget expiry return an aborted/zero-score prediction, **not a witnessed hold death**. Full-horizon auto-release and literal guide/manual-route checks must reject aborted routes. Ordinary activation-first same-orb fallbacks remain best effort for a physically supplied press; they are not permission for new automatic inputs. GDR2 stays explicitly armed, session-only timing assistance.

## Limits and diagnostics

Limits are explicit in `moving_scene_policy::Limits`: 8,192 total bodies; 10,000 group slots; 4,096 action, event, queue and pending entries each; 131,072 graph links and cached body-frame cells; 1,024 cached frames; 4,096 simulated world steps; bounded event firings/recursion. The native collision adapter also caps movers at 4,096. Cache exhaustion uses an uncached tail; coverage exhaustion stops rather than declaring the remainder clear. Graphs that exceed collection limits are not partially accepted as complete scenes.

The F8 console export reports scene/collider/action/event/pending counts, uncertain bodies, truncation, cache hits/branches, measured one-step mismatches and the latest motion stop reason. `Don't buffer near moving objects` remains an independent veto; keep it off when testing prediction. Saved defaults/types/bounds and replay/memory file formats are unchanged.

## Validation boundaries

Standalone suites test noncommuting/compound transforms, multiple/moving pivots, Follow ordering, creation/easing/endpoints, private controls/spawns/toggles, reverse/vertical crossing, candidate divergence, bounded caches, randomized broad-phase queries and mismatch quarantine. Extracted fixtures compile the actual production simulation and motion adapter against deliberately small native test doubles. They verify placement/restoration and integration contracts, **not** GD's collision solver or real SDK behavior. The dense benchmark contains 900 actions, 601 bodies and 40 candidate runs of 160 steps; its wall time is not a game/FPS benchmark.

Windows Geode compilation/package checks provide native API/build compatibility only. In-game testing, including named levels, remains necessary; arbitrary trigger combinations, engine ordering, platform carry, mod interactions and native cache behavior are not exhaustively validated here.

## References and provenance

The scalar policy and adapter are independently written for this mod. No external solver source is compiled or vendored.

- [Geode bindings, GD 2.2091](https://github.com/geode-sdk/bindings/tree/main/bindings/2.2091): field/layout and read-only API references, including `GeometryDash.bro`, `Extras.bro` and inline helpers. Initial GeometryDash reference blob: `ae7de031190b3b0e0367eb2387066145ecc728ac`. Bindings can evolve; successful SDK compilation does not establish all behavioral assumptions.
- [gdsolver](https://github.com/gdsolver/gdsolver) (MIT): external timing/ordering research used to cross-check hypotheses about creation-skipped float clocks, compound transforms, previous positions and trigger phases. These reports are evidence to test, not our own live-game validation.
