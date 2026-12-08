#!/usr/bin/env python3
"""Exercise verbatim production mover collection/placement with bounded test doubles.

This is not an emulator of GD's native commands, easing or collision solver.
"""
import pathlib
import sys
import textwrap

root = pathlib.Path(__file__).resolve().parent.parent
source = (root / "src/main.cpp").read_text(encoding="utf-8")
template = (root / "tests/fixtures/motion_runtime_test.cpp.in").read_text(encoding="utf-8")
start = source.index("    moving_object_policy::Pose motionPose(GameObject* object) {")
end = source.index("    // v2.4 drift check: the ghost run for the input you actually made", start)
production = textwrap.dedent(source[start:end])
assert template.count("@MOTION_PRODUCTION@") == 1
# Integration invariants also covered by the separate simulation runtime fixture.
sim_start = source.index("    int simulate(PlayLayer* layer,")
sim_end = source.index("    // v2.70: when the current click", sim_start)
sim = source[sim_start:sim_end]
assert sim.index("placeMovers(tick + 1)") < sim.index("advanceGhost(buf.ghost1")
assert sim.index("checkGhost(layer, buf.ghost2") < sim.index("moversAfterCollisions(buf.ghost1)")
assert sim.count("moversAfterCollisions(buf.ghost1)") == 1
assert sim.index("restoreObjects()") < sim.index("placeMovers(0)")
assert "motionAborted ? 0" in sim
assert "if (end == SimEnd::StopSearch && base == 0)" in source
for kind in ("SpawnTriggerGameObject", "TriggerControlGameObject"):
    hook = source.index(f"class $modify(Buf{'SpawnTrigger' if kind.startswith('Spawn') else 'TriggerControl'}, {kind})")
    call = source.index(f"{kind}::triggerObject(layer, uniqueID, remapKeys);", hook)
    assert "if (buf.simulating)" in source[hook:call] and "invalidateMovingPrediction()" in source[hook:call]
assert "movers[nearbyMovers[i - sourceCount]].object" in source
assert "movers[i - sourceCount].object" not in source
# The adapter may read native storage, but must never tick live commands/actions.
for forbidden in ("->prepareMoveActions(", "->processMoveActions(", "->updateSpawnTriggers(", "->createMoveCommand(", "->createRotateCommand("):
    assert forbidden not in production, forbidden
output = pathlib.Path(sys.argv[1])
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text(template.replace("@MOTION_PRODUCTION@", production), encoding="utf-8")
