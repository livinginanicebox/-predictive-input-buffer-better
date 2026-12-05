# Click Before Frames (Geode)

## Keys
F6 cycle stage | F3 x4 menu | F8 copy the console log | F9 open/close the in-game console | F10 path view | F11 forget this level's memory

The buffer menu opens with four quick F3 taps while in a level (it used to be one F3, and before that Alt+F10); there is no pause-menu button. Hold Tab to switch the buffer off until you let go - no text or overlay announces it. The other keys can be rebound in mod settings. The path view always starts turned off when you launch the game - F10 (or the menu switch) turns it on for the session.

## Survival scan (v2.97)
While you play, the buffer now also looks at what is about to happen *without* an input. Every
'Survival scan: how often' ticks it runs the ghost three ways from exactly where you are: keep
holding, stay released, and tapping on a fixed rhythm ('Survival tap'). Each run is a real
survival run - no early "landed, so it's safe" exit - so the numbers are how long you would
actually live, and the one that lives longest is what the game is then told to do.

- `Survival scan: how far ahead` is 2400 ticks by default, i.e. 10 seconds of ghost ticks, and a
  scan never costs more than that in total: the action you are already doing runs first and the
  other two stop as soon as they beat it.
- It only steps in when what you are doing **dies soon** - inside `Survival scan: only step in when
  you die within`, 1 second by default - and when another input lives at least 12 ticks (3 frames)
  longer. If nothing is imminent it does nothing at all and the game follows what you are really
  holding, so the button is never pressed for no reason.
- Your own click always wins: it cancels the pick and goes through the normal buffer, and the
  next scan re-decides from there.
- It follows the practice-mode gate, is off in platformer and two-player levels, and stays quiet -
  no on-screen text. A scan that costs more than the click budget quietly runs less often.
- `Survival scan: may press for you` is **off by default**: the scan is a pure auto-release, it can only
  let go, never press or hold on its own. Turn it on if you want it to also hold or tap when that clearly
  lives longer (a hold it starts is then kept until letting go is itself safe).
- Turn it off with the 'Auto survival' setting; horizon and stride are the perf knobs.

Practice use only; do not use for verified or leaderboard runs. Auto-input features can act without an on-screen watermark.

## Geometry Dash 2.2091 (Geode 6.1.0, v3.9)
This build targets **Geometry Dash 2.2091** with **Geode 6.1.0**; it no longer loads on 2.2081. All v2.95–v3.8 features (including **F3 x4** to open the menu, **hold Tab** to temporarily bypass the buffer silently, respawn button-up cleanup, auto survival scan, and orb-first alignment) are preserved, together with full **19-easing-style moving-object prediction at any move time**.

- 2.209 removed the replay path: `PlayLayer::init` is `(GJGameLevel*, bool dontCreateObjects)` now, so the level hook follows that signature.
- Geode v6 dropped the `gd::` namespace (`gd::vector` is `std::vector`), and `Mod::getSaveDir()` returns an `asp::fs::Path`. Saved level memory, run-check recordings and `console-export.txt` still live in the same folder; the path is converted through its native form so Windows user names outside the ANSI codepage keep working.
- 2.2091 renamed a lot of `PlayerObject` state (`m_isOnGround2` is `m_touchingGround`, `m_maybeIsFalling` is `m_hasStartedFalling`, `m_yVelocityRelated3` is `m_diagonalYStep`, and so on). The full ghost state copy uses the new names, drops the per-step "no stick" bytes 2.2091 merged into one unused float, and copies the new between-steps collision flag instead.
- Platformer saving (2.209) restores checkpoints for you, and the mod still never buffers platformer levels.
- The shortcut keys are read from the game's keyboard events, which 2.209's new custom keybinds also feed. If you bind a game action to F3 / F6 / F8 / F9 / F10 / F11, the mod still takes that key first - pick another key for either side.

## Stronger buffering and orb control
New installs start at the 4-frame stage. Choose **Aggressive** in the buffer menu for a 16-frame window, ship buffering, a shorter wave spam threshold and a larger prediction budget; this can cause noticeable frame hitches. Existing stage and settings are preserved until you change them.

A press already touching an orb passes through without a safety veto when no earlier input is queued. With 'Orb timing' on (v2.86) that click is checked first: if it does not survive the look-ahead, the other ticks inside the same orb are tried and the longest-living one is used, so orb timing now actually changes orb clicks (it used to return before ever re-timing a real orb press). For early airborne presses, alignment targets the first detected orb and can choose an activation even when no safe trajectory is predicted. If inputs are already queued, their order is preserved. Ground-to-orb alignment remains optional to avoid replacing ordinary jumps. Predictions are not guaranteed: two-player P2 and platformer movement remain unsupported, and prediction budgets, stage limits and settings still apply.

## Tight wave corridors
Wave predictions account for gravity portals even with smart prediction off, and each player in dual can activate the portal in a prediction. While a normal-wave sequence is queued, fast inputs keep their timing instead of being collapsed by the spam guard. Both release-to-press and press-to-release follow-up turns are checked, including after gravity changes. Wave saves are checked through the full lookahead or a validated turn-away rather than accepting a short-lived improvement. These checks are limited by the selected stage and prediction time budget; the old v4.6 wave option retains its original queue rules.

## Gravity and mirror portals
The ghost copies the player's gravity and direction for both upright and upside-down play. Mirror portals only flip the camera, so predictions continue in level coordinates without activating the portal for real. Inverted wave uses a shorter spam threshold and stricter recovery checks; the stage, time budget, practice-only setting, and optional old wave logic still apply. Tight sections may need a larger F6 stage or prediction budget.

## v2.4 options (mod settings)
- Wave auto-release (practice only, off by default): lets go for you when holding would crash within the window and letting go survives.
- Orbs: also try the other choice: if a prediction dies after touching an orb, it is retried with the opposite click/skip choice.
- Don't buffer near moving objects (experimental, off by default): inputs are left untouched when the ghost's path hits recently moved spikes/blocks.
- Drift check (debug): logs in the in-game console how far you strayed from the prediction after each input.
- Wave (v2.7): cube-style. A crash you could still turn away from counts as safe; the smallest delay that clears the obstacle wins; inputs during a delay keep their rhythm. "Wave: old v4.6 logic" brings back the v4.6 rules. Platformer levels are never buffered.
- Orb alignment (v2.6): a press made up to 4 frames before an orb is held back until you're inside the orb, so it hits.
- v2.8: the ghost copies the full player state (slopes, reverse, sideways, forces, dash), size portals are simulated and mirror portals no longer stop the prediction.
- v2.10: wave tries 3 turn-away points, stops runs as soon as they are good enough (faster), and centers saves with a 1-tick safety margin. Console is see-through.
- v2.12 robot: presses count as safe if some hold length survives; robot auto-release (practice only).
- v2.13 level memory: learns per spot from your runs (delays that worked are tried first, spots where saves failed are left alone, risky spots marked in the path view).
- v2.15 spider: flips are judged by landing on the new surface, and crashes you could flip away from count as safe.
- v2.16 orbs: orbs usable on any tick inside them in predictions, orb alignment picks the best tick inside the orb, dash orbs held through in predictions, dash releases buffered, dash auto-release.
- v2.23 unlocked FPS: all windows (look-ahead, delays, landing, spam gap, auto-release window, memory) are converted from 240/s ticks to the real physics step rate, and the ghost uses the average step length.
- v2.24 FPS: prediction ghosts no longer spawn visual effects or leave nodes/actions behind (the FPS used to sink a little with every save).
- v2.25 ship (opt-in): ship presses/releases buffered with recovery-aware scoring, own small max delay, feathering passes through.
- v2.26 orb timing: presses already inside an orb are re-timed within the orb if that survives, learned orb timings are tried first, predictions try later clicks inside orbs.
- v2.27: late cube/ball crashes skip the search; experimental moving-object prediction (straight-line motion).
- v2.28 robust saves: each save is checked with the player slightly ahead/behind; fragile edge saves are swapped for a nearby delay that survives all three.
- v2.31: hazards overlapping you at the click (player-following spikes, noclip) are ignored by predictions.
- v2.34: with noclip, being inside a spike no longer makes the mod re-press the held button every tick.
- v2.35: Click Between Frames sync is back; low latency mode (no chained delays, max 1 frame, 3 ms searches).
- v2.36 CBF: rest of a split tick is collision-checked like the game does; logs show where in the tick a CBF click landed (@0.43) and separate 'safe' from 'safe only if you react by tX'.
- v2.37: position read from the per-step node position (CBF sync actually active now, drift check / path view / memory slices correct; memory restarts per level).
- v2.39: CBF Extrapolate is detected and shown in the console/export (it's visual only; predictions are unaffected).
- v2.40 UFO: crashes you could have flapped away from count as safe, landing counts as safe, smallest delay wins, spam guard for fast flapping.
- v2.41 FPS: moving-object tracking drops far objects and keeps a short moving-now list (was checking up to 4096 objects every step and every prediction).
- v2.43: more time at death spots - where you keep dying, react-only-safe inputs get the delay that pushes the crash furthest away.
- v2.44: in-game menu (originally opened via the pause-menu button or F7; Alt+F10 until v2.84, now F3): stage, main switches, status, all settings / copy log / forget level. Ship: own spam gap (feathering is buffered), max delay 4, on by default.
- v2.45 ball: short flips count as landings, landings must last 8 ticks, spam guard for fast flipping; menu switch.
- v2.46 watermark (always on, not configurable): 'Basu Input Buffer | stage' in the level while the buffer is on, and 'Basu Input Buffer was on' on the level complete screen if it was on during the attempt.
- v2.49: ghost no longer touches collision blocks (could break collision triggers); spam guard sends waiting inputs instead of dropping them (lost clicks broke click/event triggers).
- v2.50: cuter menu: pink theme, pulsing hearts, floating hearts and sparkles, your own icon in the corner; switches turn pink when on.
- v2.51: cube jumps that bump a ceiling count as landings (buffer works under blocks); smart swing (flip-back scoring + spam guard); per-level settings; practice stats (per attempt + Stats button); training mode (hints only, no delays); death heatmap on the progress bar.
- v2.52: no popup after a death; attempt stats stay in the console, the Stats button and the level complete screen.
- v2.53: ghosts respect 'disable controls' from Options triggers (a hidden Player 2 parked under spikes no longer jumps into them in predictions; fixes 'no save: press dies in 0t' on every jump in Relief).
- v2.54: when the level disables Player 1's controls and you play Player 2 (Relief's wave parts), Player 2 is predicted; death log shows both players' modes.
- v2.55: in two-player levels, P2-side inputs made outside dual mode move Player 1, and are now buffered as P1 inputs (Relief's wave parts were predicted on the idle Player 2).
- v2.56: ding when a click is saved (setting + menu switch, on by default); menu opens smaller (78%).
- v2.57: watermark hidden in practice mode (always shown in normal mode while the buffer is on).
- v2.58: fix v2.51 regression (every cube landing counted as a ceiling bump, so short hops were called safe too early); settings changed in the settings popup during a level are kept for that level; ding sound preloaded.
- v2.59: low latency on by default and on every level (not per level); the F6 stage is one setting for every level and is kept between levels and restarts.
- v2.60: low latency off by default and switched off once on every install (still one setting for all levels).
- v2.61: prediction back to v2.48 behaviour: collision objects collide again in predictions, spam drops waiting inputs again, no ceiling-bump landing rule.
- v2.62: per-level settings off by default (switched off once): every level uses the same switches, like v2.43.1.
- v2.63: late-crash rule only skips clicks whose jump already landed (long jumps like Acheron's first were never saved); cube saves prefer the smallest delay whose jump lands safely.
- v2.64: a spot memory marked as 'saves failed here' gets saves again after you die there with the input left alone (it no longer blocks a jump forever).
- v2.65: live path view (F10): between clicks the path keeps updating (blue = do nothing, yellow = click now); a click's own path stays up briefly.
- v2.66: spam guard no longer drops waiting clicks: they fire one per tick in order, then the new input (no lost wave turns).
- v2.67: 'more time' at death spots delays wave / ship inputs by at most 1 frame (was up to the full max delay, which made fast zigzags feel late).
- v2.68: moving-object prediction follows curved / circular paths (rotate triggers) and spinning objects, not only straight lines; objects are put back exactly after each prediction.
- v2.69: cube / ball jump saves must land safely (no more 8-10 frame 'saves' that only moved the crash later in the same jump); memory delays are only reused if they land safely.
- v2.70: performance: a click's extra runs (robust check, drift check, path view) are skipped once the click has used its time budget; live path view updates 20x a second instead of 40x.
- v2.71: performance mode (menu switch): 4 ms per click, no robustness runs, no late orb-click retries, no drift check / live path; in-game console redraws once per step instead of per line.
- v2.72: searches stop after 4 delays when the crash comes at the same moment however late you click (next obstacle, not this click): far fewer budget hits and frame drops, mostly for robot and UFO.
- v2.73: robot / UFO / spider searches do a quick pass over every delay first (plain runs only), then the full scoring with the time left: saves further out are no longer missed because the time ran out after a few delays.
- v2.74: predictions can never change the real level: group toggles / spawns, item pickups, counters and item triggers caused by the hidden ghost are blocked (toggle orbs etc. could break triggers).
- v2.75: run check (records your longest run from the start, replays it on the hidden player to compare versions); level memory starts fresh (v3 files) and fades after 12 h away; robot / UFO / swing saves must be fully safe; auto time budget from your FPS; eased moving objects predicted; toggle orbs switching groups off are followed in predictions; presets (Safe / Balanced / Aggressive); rebindable keys; menu themes (Pink / Blue / Green / Dark).
- v2.76: auto budget fixed: no longer caps every click at 45% of a frame (2 ms at 240 fps cut cube searches short); it only lowers the budget to 4 ms while the game is already dropping frames. 'No save' lines say when a click was too late.
- v2.77: frame drops: each click's prediction time is capped at about one frame at your FPS (at least 4 ms); the run-check recording is saved when you leave or finish the level instead of on every new-best death.
- v2.78: no buffer cap: F6 stages now go 0.5f / 1f / 2f / 4f / 6f / 8f / 16f / 32f / CUSTOM (any number of ticks) / UNLIMITED / OFF, and the max delay is the same for every gamemode (cube, wave, ship, ball, UFO, robot, spider, swing) - the separate wave delay, ship's own max delay (was clamped to 16 ticks) and the 64-tick (16f) caps on the custom stage and orb alignment are gone. Very big delays need a bigger prediction time budget (now up to 500 ms) with auto budget off, or the search runs out of time before reaching them. Your saved F6 stage is carried over (CUSTOM / OFF stay CUSTOM / OFF).
- v2.79: big buffers actually save big early clicks. The v2.72 'same crash' abort (stop searching after 4 delays that die at the same moment) is gone: a click 10 frames early dies at the same absolute tick for dozens of delays in a row (jump, land, run into the spike) right up until the delay is big enough, so searches now scan tick by tick up to your stage's max delay and use the first delay whose path is safe - how early you were is how much you're delayed (all modes; wave already scanned like this). The late-crash rule now only skips a cube/ball search when the time between landing and crashing is at least your whole buffer, so with a big/unlimited stage an early jump that lands and then runs into its spike is searched and saved. Stages over 16f are exempt from the auto budget's ~1-frame cap (the budget setting still bounds them), since far-out saves can't be reached in 1 frame of prediction time.
- v2.80: early releases after a delayed click are saved too. A release made while a buffered press was still waiting used to be shifted without being checked, so letting go too soon after a delayed wave/ship turn or robot jump could still drop you onto the hazard right past it; that exact queued sequence is now simulated and, if letting go crashes shortly afterwards, the release is held until the first hold length that clears it. Robot and grounded-dash early releases also have to land safely now (like their presses), instead of accepting a release that only lives 12 ticks longer and dies in the same jump/fall.
- v2.81: the other gamemodes get a real pass. Ship/UFO/swing lookahead was fixed at 48 ticks (12f) - shorter than one ship arc, UFO flap or swing flip, so most crashes an early input caused landed past it and the input passed as "safe"; it's now its own setting (default 80t = 20f). Ship and spider saves must fully clear like cube/robot/UFO ones (was: live 12 ticks longer). "You could have recovered" now has to clear by more: ship recovery / UFO reflap must survive 28t (7f, was 16/20t) and spider flip-back 24t (was 16t), so barely-recoverable early inputs get buffered instead of passed. Robot: only hold lengths you can actually end up with make a press safe (your usual hold, or longer via the buffered release up to your stage; much shorter holds only with robot auto-release) - before, any theoretical hold counted, so presses needing a short hop you weren't doing were never delayed. Ball gets spider-style flip-back scoring, flips must fully clear, and a flip only counts as landed-safe after rolling 16t (was 8t); spider flips count as done after standing 20t (was 12t), so spikes just past the landing spot are seen.
- v2.82: orb timing actually covers frame perfects. Re-timing a press inside an orb (and moving an early press onto one) used to only try up to +6 ticks (1.5f) inside the orb; it now tries every tick of the whole pass through the orb (the probe run measures exactly how long you're inside) and, when several ticks fully survive, picks the middle of the longest safe click window instead of the first edge tick, so the chosen frame has margin on both sides. Predictions of chained orbs try clicking them 3/6/10/14/20 ticks in (was 3/6) and no longer silently depend on "also try the other choice" being on. The orb alignment window defaults to 32 ticks (8f) and existing installs under that are raised to 32 once. Scans are bounded by the per-click time budget.
- v2.83: cube buffering restored after the v2.82 orb pass. The original +6-tick orb scan always finishes again (the new whole-orb scan could previously be cut off by the time budget before even those ticks were tried); cube presses are only moved onto / re-timed inside an orb ahead of the normal jump search when that orb path is fully safe, so a partial orb path can't steal a jump the cube search could have saved (the same fully-safe rule applies to the new deep-orb range in other modes); and chained-orb predictions only try the deepest 10/14/20-tick clicks while at least half the click budget remains, so they can't starve ordinary cube saves of search time. The cube late-crash shortcut also no longer skips presses made while airborne, where its first recorded touchdown can be the landing that starts the buffered jump rather than the landing after it.
- v2.84: watermarks removed (no in-level label and no 'was on' label on the level complete screen; attempt stats / run-check bookkeeping stay). Robot is buffered like cube in all cases: early robot clicks are delayed and early robot releases are held longer whether 'smart' alternate holds are on or not, and a press can no longer be excused by a shorter hop you cannot actually produce (only robot auto-release can shorten a hold). Ship straight-flying gets a real assist: three or more alternating feather taps within 6f of each other are recognised as a straight-fly rhythm, exempt from the spam guard, and a tap in that rhythm only counts as safe if its recovered path stays within a tight vertical band (about 1.6 blocks, 1 block mini) - wobbly early taps are retimed to level the ship instead of being passed as 'you could have recovered'.
- v2.85: F3 opens the menu (no Alt needed; F10 stays the path view and the path view no longer turns itself on when the game starts - it always starts off). The level complete screen no longer shows the 'N saves | avg ... early' line. Prediction ghosts no longer draw the effects of the orbs, pads and dash orbs they use: at high CPS that piled hundreds of rings on one orb, and the grown ring of a predicted dash stayed on the real dash orb. Orbs a prediction used also get their claimed flag / scale / opacity (and, after a predicted dash, the ring size) put back, so an orb looks and behaves the way it did before the prediction.
- v2.86: orb timing works on real orb clicks. A press made while already inside an orb was always passed straight to the game, so 'Orb timing' / 'Orb alignment: max delay' could never change an orb click and cranking them did nothing. Now, with orb timing on, a click inside an orb that does not survive the look-ahead is re-timed tick by tick inside that same orb (a strictly longer-living timing wins, the middle of a fully-safe window is preferred, the window setting decides how deep the scan goes), and a click that is already safe is left exactly where it is. Performance mode no longer quietly switches orb timing off.
- v2.87: orb timing only claims saves that hold up. Re-timing a click that already used an orb counted a gain of a single tick as a save, so 'ORB timing' showed up right before the death ('sometimes it works, mostly it doesn't'). Now a re-timed click must survive the whole look-ahead, the very last tick you are still touching the orb on is never used (sub-tick prediction error would put the press outside the orb), and with 'Robust saves' on the tick must also survive with the ghost half a tick ahead of and half a tick behind you - the middle of a fully-safe window first, then the rest of that window. If none of them qualifies, your click is passed through untouched and no save is claimed. The console line now reads 'ORB timing +Nt (Xf): your click At -> Bt' and an unchecked marginal timing is never reported as a save. A press also only counts as 'using an orb' when the press itself activates one right away (or its path already survives), not when the held player merely passes through an orb later.
- v2.88: far less pessimistic. No delay surviving the whole look-ahead no longer means 'no save, no click': when the delay that lives longest buys at least 3 frames over pressing now and its crash is at least the 'cube-late-crash' distance away (90t by default), that delay is used and the console shows 'best effort, crash tN' - a crash that far out is the next obstacle's, and clicking was the better of the two. Orb re-timing uses the same rule instead of refusing to touch a click that only dies to what comes after the orb. A re-timed orb click that is fragile (only works at the exact predicted spot) is also used now, marked 'fragile', instead of being thrown away: the middle of the safe window, the rest of that window and the next few delays are still preferred. Setting 'cube-late-crash' to 0 turns best-effort saves back off.
- v2.89: a few more frames of look-ahead. The ghost stopped exactly at the 'lookahead' setting, so an input that only died a couple of frames later - to the obstacle right behind the one being checked - still read 'safe now' and was passed to the game untouched. That is the remaining 'no click, we die' case: the crash was real, just past the end of the look-ahead. Cube / ball / spider / ship / UFO / swing predictions now simulate 12 more ticks (3 frames at 60 fps) than the setting says before calling an input safe, so those near-miss cases get searched (and, when nothing clears it, the v2.88 best-effort save applies) instead of being passed through. Wave keeps its own tuned look-ahead.
- v2.90: 'safe as it is' now has to hold up like a save does. The v2.28 robust test (half a tick ahead and behind) was only applied to delayed saves, so a click that survived at the exact predicted spot alone was passed straight to the game and called safe - then a fraction of a tick either way killed you. That is why almost every orb click read safe and never got saved, and why clicks in general read safe when they were not: a press inside an orb now counts as safe only if it holds up with you half a tick ahead and behind, otherwise it is re-timed inside the same orb (v2.86-v2.88 rules) and, if no delay holds up better than your click, the click still goes through untouched. The console now also says how many orbs the prediction clicked for you ('the ghost clicked 2 orbs for you'), because an assumed orb click is the other reason a run can look safer than it is.
- v2.91: predictions stop ignoring hazards you are merely close to. v2.31's 'a hazard you're touching can't kill the ghost' test used the full object rect of every hazard against your full hitbox, but GD's hazard rects are bigger than the boxes that kill you, so in tight sections almost any spike you passed close to was ignored for the whole look-ahead - the run read 'safe now' and the mod never saved the click. A hazard now has to reach the middle 40% of your hitbox (a spike actually on you still qualifies). Together with the v2.90 half-tick check this is what makes 'safe now' mean safe again; the explain log also reports assumed orb clicks and ignored hazards, so the reason for a verdict is visible.
- v2.92: three more reasons a click could read safe while killing you. (1) Orb timing never moved a click that was itself a death: every candidate had to live two frames longer, so when your click (and everything else inside the orb) died within the same window the mod said 'your click beats the timing' and left a wrong click alone - a tick that lives longer than your click is now used (logged as 'lives longer but still dies later'). The 'is your click safe' half-tick check also no longer demands that the shifted ghost touch the exact same orb (0.6px away it may enter the orb a tick earlier), which was sending every orb click down the re-time path. (2) Landing is no longer instantly safe: a jump used to count as safe the moment the ghost had 3 grounded ticks, so a click that landed on or right into a hazard read safe; it now keeps stepping 3 frames past the landing. (3) A missing prediction ghost used to return 'survives the whole look-ahead' - i.e. every click safe - and now counts as a failed prediction and says so in the console.
- v2.93: orbs you click while standing on the ground. A press on the ground is a jump, so clicking a gravity / dash orb from a platform jumped you into whatever was in front of it and the orb never fired. Ground presses now go through orb alignment too: if the jump you made is predicted to kill you, the press is held back until the ghost is inside the orb (running off the ledge or rolling into it), so the click flips / boosts you and you fall where you meant to go. The console shows 'ORB press +Nt: your ground jump died at Xt, the click now lands in the orb -> Yt'. A jump that works is never turned into an orb hit, and only timings where the click really fires the orb are used. 'Orb alignment: also from the ground' now means 'always, even when the jump is fine'.
- v2.94: orbs in open air, ship control and wave spam. (1) Orbs outside the alignment window were never seen: with nothing above or below an orb, pressing now is "safe", so the press was applied immediately and you just fell through the orb - airborne cube presses now probe up to 120 ticks (or the F6 stage) ahead and are held until a tick inside the orb clears the whole look-ahead. An orb with nothing above or below it whose path is not fully safe is still snapped onto the orb when that path lives past the late-crash line (the same line best-effort saves use), instead of missing it. An airborne press that already works is only moved onto an orb for a fully-safe timing (no more "orb clicks" that die later), and on the ground an orb the press is already on (within a frame) is clicked even when the jump is fine. (2) Ship was easier to break than to buffer: fast ship taps are never spam (3 quick taps used to go straight to the game untouched), a tap that already survives the look-ahead is left exactly where it is (the half-tick "safe only at the exact spot" re-search retimed straight-fly feathers and pushed the ship off its line), and the straight-fly band went from 48 units (1.6 blocks) to 90 (180 mini) so ordinary feather recovery is no longer called wobbly. Ship orb clicks are buffered like cube ones: early ship presses are held onto an orb, a ship press inside an orb is re-timed within it, a press that already works is never moved, and both only move for a path that clears the whole look-ahead. (3) Wave: with the default (cube-style) rules the spam guard no longer bypasses fast wave clicks at all (v4.6 rules keep it, with a 5-input streak instead of 3), the best-effort save (v2.88) now applies to wave instead of being cube-only, and the wave look-ahead gets the same 8-tick tail the other modes have, so frame-perfect clicks on Tidal Wave style spam get buffered instead of passed through.
- v2.95: Geometry Dash 2.2091 / Geode v6. PlayLayer lost its replay parameter (the level hook follows the new `(level, dontCreateObjects)` signature), `gd::vector` is `std::vector`, and the save folder comes back as an `asp::fs::Path` that is converted for the existing memory / run-check / export files. The ghost's full-state copy uses the 2.2091 `PlayerObject` field names (including the renamed landing, slope, reverse and platform-momentum state), drops the removed per-step no-stick bytes and copies the new between-steps collision flag. No change to the prediction rules themselves.
- v2.96: hold Tab to bypass the buffer. While Tab is down the buffer predicts nothing, holds nothing
  back and drops what it was still waiting to deliver, so the game gets exactly the inputs you make;
  letting go brings the same stage and settings straight back. Nothing is drawn, logged or announced
  about it - it is silent on purpose. The menu goes back to four quick F3 taps (a tap later than 400 ms
  starts the count over), so one stray F3 can no longer pause the level and open a popup.
- v2.96.1: the Tab bypass never outlives an attempt. Dying (or restarting) while Tab is held used to start
  the next attempt with the buffer still switched off; every attempt now starts on the stage it says it
  is on, and Tab has to be pressed again. A held ghost button is cleared with the attempt too.
- v2.96.2: dying while holding a click no longer leaves a button stuck down. The release that the buffer
  was still holding back is dropped with the death, and a press it had already delivered could keep the
  game holding (practice-mode checkpoint respawns keep the same PlayLayer, so PlayLayer::init never ran
  and the stale "still holding" state survived into the new body). The first live step after a death now
  clears the queue, the held/pressed flags and the ghost button state, and releases the button in the game
  if the buffer had applied a press whose release was lost.
- v2.96.3: the first live step after a death always starts the new body with the button up. Wave keeps its
  own hold alive across a checkpoint respawn and a press made during the death animation does too, so the
  release is sent even when the buffer does not think it delivered a press. (A hold you carry through a
  death is let go at the respawn; press again to keep holding.)
- v2.97: survival scan. Every 'Survival scan: how often' ticks the ghost is run under three scripted
  inputs - hold, release, and tap (hold N, let go N, repeat) - each as a pure survival run, and the one
  that lives longest is what the game is told to do until the next scan. Your own click cancels it. A
  scan costs at most the horizon in ghost ticks (the current action first, the others stop when they beat
  it), backs off when it costs more than the click budget, and is gated to practice / P1 / non-platformer.
- v2.97.1: the survival pick no longer presses or lets go while you are fine. It only takes over when
  what you are doing dies inside the 'only step in' window (1 s by default) and another scripted input
  lives at least 12 ticks longer; otherwise it hands control back to what you are really holding. The
  action-you-are-doing run now stops just past that window, so a scan is far cheaper too.
- v2.97.2: the scan no longer clicks for you by default ('may press for you' is off), so a normal run never
  gets a press it didn't make. With pressing switched on, a hold the scan starts is kept until letting go is
  itself safe past the window, instead of being handed back after one stride (that early hand-back was a
  short click the player never made, and it wasn't what the simulation tested).
- v2.97.3: no more clicks you didn't make. Letting go is now handed to the game exactly like wave auto-release
  (released once, your own release swallowed, nothing driven), instead of being re-driven and then handed back -
  that hand-back was pressing the button again while you were still physically holding. The scan also stays out
  of ship (a press there is a held climb and the ship path re-syncs the button constantly) unless ship buffering
  is on, and a press the scan drives clears the auto-release flag so your own release is never swallowed.
- v2.98: early orb presses are buffered again. "Is this click an orb click?" was answered by `orbUsedTick >= 0 &&
  now >= horizon`, i.e. by any orb the ghost happened to activate later in the run while the button was still
  held. Pressing early looked like a working orb click, the click was passed through untouched, and a real tap
  (which ends long before the ring) never fired it - "nothing else beats my click" on an orb with ticks to
  spare. An orb now only counts as this press's click when it fires at the press itself (4 ticks of slack,
  `prediction_policy::orbFiresAtPress`), for the press-now run, the learned timing and every candidate tick, so
  the search compares real orb clicks and moves an early press onto the orb.
- v2.99: an early orb press is now judged against doing nothing, not against a press-now run that clicked a ring
  on the way down. When the press does not fire the orb itself, the bar to beat is the idle run, and a tick that
  lands on the orb is taken when it clears the look-ahead OR clearly buys time with the crash left being the
  next obstacle (the late-crash line) - the "two frames of buffer would get me past" case. The whole-look-ahead
  rule now only applies to presses that already work, and the miss-the-orb fallback needs a frame of gain.
- v3.0: early releases get buffered for real. A release no longer has to clear the whole look-ahead (or a
  90-tick late line) to be moved: if letting go now dies, holding a frame and a half longer and pushing the
  crash further out is enough, and the log says `release late save`. Auto-release now simulates holding both
  ways (pressing and staying pressed, and continuing the hold) so holding can actually read as dangerous, and
  it says once why it is silent in a normal run (practice-only) or why letting go was not worth doing.
- v3.1: the orb you click is never skipped. A press that fires an orb is only delivered on a tick that still fires
  that same orb; if the delay the search picked would leave the orb behind, the press goes through as you made it.
  The log says `orb kept: ...` either way, so a held click that would have missed the orb is now visible.
- v3.2: a click that already fires an orb is only nudged, never re-planned. The re-time was capped at
  the whole "still touching the orb" window and could pick the middle of a safe run, so a click on an orb
  could be delayed 10+ frames (`ORB timing +43t (10.75f)`) and the orb never fired. It is now limited to
  2 frames after the click and takes the earliest tick that clears.
- v3.3: orb clicks are scored as the tap they are. Every orb run used to model your usual hold (~12t), so a
  click that was fine read as a death, got re-timed, and landed late (`the orb clicks too late and i die`).
  Hold and tap are now both tried for your click and for every candidate tick, so a click that survives as a
  tap is left exactly where you made it.
- v3.6 (this version): **the macro feature is gone.** Reading a replay to re-time your clicks answered before
  the orb rules did, so with a replay in the save folder a press that should have been held onto an orb was moved
  to some other tick instead - "the orbs are barely being buffered anymore". No macro file is read, no click is
  ever re-timed to a file, and the `macro-timing` / `macro-window` / `macro-fps` / `key-macro` settings and the F7
  binding are removed (a leftover `macro.gdr2` or `macro.txt` in the save folder is ignored; you can delete it).
  Every press now goes to the orb rules first, exactly like v3.3.
- v3.6 ship orb reach: in ship, a press that already flies fine used to be left alone even when it flew straight
  past an orb you meant to hit. It is now offered to the orb search, and it is only ever moved for an orb timing
  that clears the whole look-ahead - a press that was safe is never turned into a later death, and if no tick
  inside the orb clears it, your press is delivered exactly as you made it. The log says
  `ORB ship reach +Nt (Mf): your ship press flew past the orb, holding it clicks the orb -> Kt`.
  This is the Sweater Weather case: narrow ship corridors where the orb is the click and the safe-looking press is
  the wrong one.
- v3.8 **orb timings and alignment back on, unconditionally.** Two things could switch orb alignment off behind your
  back and neither said anything:
  - **level memory.** A spot where a made-up delay kept dying was remembered as "skip", and that skip also returned
    `0` from the orb stage - so orb presses at spots you had died at stopped being aligned at all. Memory now only
    skips the generic delay search; a press that is an orb press is always aligned. The log says
    `orb: memory says skip this spot, the orb press is aligned anyway (memory only skips made-up delays)`.
  - **the v3.6 "ship orb reach" rule** (a safe ship press that missed an orb was handed to the orb search). It took
    presses away from the normal ship rules and did not restore anything, so it is gone; ship is back to the v3.5.1
    rule: a ship press that already survives the look-ahead is left exactly where it is.
  Every level now starts with one line saying what the orb rules will do, so an off switch is never silent:
  `orbs: align on, timing on, assume hit on, window 16t | an orb press is decided before any other rule`
  (if it reads `OFF`, it also tells you which setting to turn back on).
- v3.7 **moving objects, for real** (Sweater Weather and every level with hundreds of movers). "Predict moving objects"
  already moved objects during a prediction, but the guard ignored that: touching *any* object that had moved in the last
  120 ticks threw the whole prediction away, so a level full of movers vetoed almost every press - "almost never buffered
  properly". Now a mover can only veto a save the prediction did **not** place, i.e. the collision was tested against the
  object's real future position, so the save stands:
  - objects are placed on **every** step of the prediction, including movers that only update every other step
  - curved / circular paths are followed up to **1.2 rad a step** (69 degrees; was 0.5 rad, which sent fast orbit and saw
    movers down a straight line that immediately left the curve)
  - easing is followed until the object stops or reaches 3x its speed (was capped at 1000 steps of linear guesswork)
  - movers that **bounce or turn around** between two steps are recognised (`mover_policy::oscillating`) and are never
    extrapolated - they keep vetoing, because their next step is genuinely unpredictable
  - the skip line now counts both sides: `skip +4t save: 1 moving object(s) not predicted, 6 were predicted`, and when
    every mover in a save was placed: `mover: 6 moving object(s) in this save, all at their predicted spot - save kept`
  - the F8 export shows `movers: watched 214 | predicted this step 12 | touched unpredicted 0 predicted 6`
  `mover_policy.hpp` holds these rules as pure functions with their own test (`tests/mover_policy_test.cpp`).
- v3.6 orb count: the log/`F8` export now says how many clicks this level were held onto an orb
  (`held onto an orb this level 17`), so orb buffering is a number you can watch instead of a feeling.
  Settings left: `orb-align`, `orb-align-ground`, `orb-align-ticks` (how far ahead an orb is looked for),
  `orb-timing` and `orb-assume-hit` - all of them on by default, and nothing answers before them.
- v3.9 **all 19 Geometry Dash easing styles at any move time (GD 2.2091 / Geode 6.1.0)**:
  - Evaluates all 19 GD `EasingType` curves (`None = 0`, `EaseInOut / In / Out = 1..3`, `ElasticInOut / In / Out = 4..6`, `BounceInOut / In / Out = 7..9`, `ExponentialInOut / In / Out = 10..12`, `SineInOut / In / Out = 13..15`, `BackInOut / In / Out = 16..18`) with GD's exact `easingRate` and elastic period semantics (`rate <= 0 -> 2.0`).
  - Reads active move and rotate `GroupCommandObject2` entries directly from `GJEffectManager` (`m_unkVector560`, including `m_deltaTimeInFloat`, `m_currentXOffset`, `m_currentYOffset`, `m_currentRotateOrTransformValue`, and `m_alreadyUpdated`) in addition to `GJEffectManager::createMoveCommand` / `createRotateCommand` hooks, so move and rotate triggers of any duration (from 0.05s snaps to multi-second drifts, even started when far away or restored across practice checkpoints) are predicted with zero endpoint drift.
  - Fixes the 60x easing step-time scaling (`stepDt = tickLength / 60.0` seconds per physics step instead of 60-Hz frame units) and prevents `updateWatched()` from running twice per physics step and clearing `movingNow`.
  - Watches and places moving orbs, pads, gravity portals, and size portals (`MOVER_TYPES`) as well as moving spikes, saws, slopes, and blocks, and injects fast cross-section movers into the ghost's collision check when they cross 100x100 spatial sections.
  - Enables `"predict-moving-objects"` by default (`default: true` and one-time migration `predict-movers-v390`).

