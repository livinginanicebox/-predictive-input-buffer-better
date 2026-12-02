# GDR2 compatibility fixtures

These tiny binary files contain original synthetic input/metadata values exported
by the **actual upstream writer** in
[maxnut/GDReplayFormat](https://github.com/maxnut/GDReplayFormat/tree/d8d2f0b1193a46cdf47b413dc832616dd052b6a9),
branch `gdr2`, revision `d8d2f0b1193a46cdf47b413dc832616dd052b6a9`.
They are not recordings of a completed Geometry Dash level.

- `gdr2-v2-plain.gdr2`: 240 TPS, GD 22091, P1 changes at 12/24/120/132.
- `gdr2-v2-phys.gdr2`: standard `Phys` input extensions, changes at 24/48.

`make_gdr2_fixtures.cpp.txt` is the original fixture-generation source. Compile it
against an **external** checkout's `include/gdr/`, then run it in this directory.
The upstream writer requires GCC's `-fpermissive` for its unqualified template
aliases; that flag is **not** needed or used for this mod's reader or tests.
No upstream implementation is vendored here.

SHA-256:

```text
0ccd743029286fb1c2e7895b207445c06f6096a8ecc75c5d2d19d988e1161e12  gdr2-v2-plain.gdr2
17accebd97e97d23690f20d01ed7c37fdc0cd53a4c85fd186b82d7e5ac870a90  gdr2-v2-phys.gdr2
```

`main_runtime_test.cpp.in` is a deterministic **control-flow** harness. The test
extractor inserts the real production simulation, guided-input delivery,
checkpoint/clock and auto-release functions from `src/main.cpp`; simple mocks
provide collisions, players and clocks. This catches premature safe-landings,
wrong event ordering, unwanted live playback and unsafe automatic releases. It
is not an in-game physics evaluator or a claim of live Geode/GD parity.
