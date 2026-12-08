// Click Before Frames v2.104 (cube-style wave, wave auto-release, orb alignment, full ghost state, drift check, in-game console on F9)
//
// When you click (or release, in wave / robot), a hidden "ghost" player is simulated
// ahead with your input. If the ghost dies, the input is retried with 1..N ticks of
// delay and, if a delayed version clearly survives longer, your input is held back
// and delivered that many physics ticks later. 1 tick = 1/240 s = 0.25 frames @ 60fps.
//
// v2 changes:
//  - Bigger windows: F6 stages up to 128 ticks (32 frames), a CUSTOM stage (settings, any
//    number of ticks) and an UNLIMITED stage. v2.78: one max delay for every gamemode
//    (cube, wave, ship, ball, UFO, robot, spider, swing) - no per-mode caps anymore.
//  - Smart prediction: ghost uses orbs, pads, gravity portals and speed portals; mode /
//    dual / teleport portals end the prediction as "safe"; mirror is visual only.
//  - Input queue: every input arriving during a delay is shifted by the same amount,
//    so taps and hold lengths are preserved (no more swallowed clicks / 1-tick taps).
//  - Time budget per click so big windows don't hitch.
//  - Fixes: ghost lifetime, init using `this`, time-warp dt, F6 only when GD focused,
//    dead flipGravity hook priority, optional console, in-game console (stage + live log, hidden by default).

#include "prediction_policy.hpp"
#include "orb_buffer_policy.hpp"
#include "wave_rescue_policy.hpp"
#include "menu_shortcut.hpp"
#include "input_override_policy.hpp"
#include "manual_route_policy.hpp"
#include "player_input_state.hpp"
#include "player_runtime_state.hpp"
#include "attempt_state.hpp"
#include "level_memory_policy.hpp"
#include "moving_object_policy.hpp"
#include "moving_scene_policy.hpp"
#include "moving_object_state.hpp"
#include "gdr2_reader.hpp"
#include "replay_guide_policy.hpp"
#include "route_safety_policy.hpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GroupCommandObject2.hpp>
#include <Geode/binding/SpawnTriggerGameObject.hpp>
#include <Geode/binding/TriggerControlGameObject.hpp>
#include <Geode/binding/CCMoveCNode.hpp>
#include <Geode/binding/OBB2D.hpp>
#include <Geode/binding/SpawnTriggerAction.hpp>
#include <Geode/binding/DynamicMoveCalculation.hpp>
#include <Geode/binding/TouchToggleAction.hpp>
#include <Geode/binding/CollisionTriggerAction.hpp>
#include <Geode/binding/CountTriggerAction.hpp>
#include <Geode/binding/TimerItem.hpp>
#include <Geode/binding/EventTriggerInstance.hpp>
#include <Geode/modify/CCCircleWave.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/SpawnTriggerGameObject.hpp>
#include <Geode/modify/TriggerControlGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/file.hpp>
#include <map>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RingObject.hpp>
#include <Windows.h>
#include <asp/fs/std.hpp>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <climits>
#include <cmath>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace {
    // Geode 6 returns UTF-8 asp::fs paths. Convert through its native-path bridge
    // so existing memory / replay text streams keep working with Unicode paths.
    std::filesystem::path saveDirectory() {
        return Mod::get()->getSaveDir().toStdPath().unwrap();
    }

    constexpr int HOOK_PRIORITY = -1000000;
    constexpr float TICK = 0.25f;
    constexpr size_t PANEL_LINES = 8;
    constexpr int SPAM_STREAK = 3;  // this many fast inputs in a row = wave spam
    // v2.87: an orb re-time in a mode without the fully-safe rule must at least push the crash
    // this far out (2 frames) to count as a save.
    constexpr int ORB_RETIME_MARGIN = 8;
    // v2.89: how much further than the look-ahead setting the ghost runs before an input counts
    // as safe (12 ticks = 3 frames at 60 fps). The look-ahead used to end exactly at the
    // setting's distance, so an input that only died a couple of frames later - to the obstacle
    // right behind the one you asked about - still read "safe now" and was passed through
    // untouched. From the outside that looked like the mod refusing to click at all.
    constexpr int LOOKAHEAD_TAIL = 12;
    // v2.78: internal safety ceiling for "unlimited" (= 100 seconds / 6000 frames at 60fps).
    // Never the binding limit in practice: searches end on their own via the time budget,
    // the same-crash rule, or the ghost dying while coasting before a delayed input fires.
    constexpr int MAX_TICKS = 24000;

    constexpr uint64_t typeBit(GameObjectType type) {
        return 1ull << static_cast<int>(type);
    }

    // Objects the ghost always collides with.
    // v2.61: back to the v2.48 set (v2.49 left CollisionObject out; cube and wave got less consistent)
    constexpr uint64_t COLLIDING_TYPES = typeBit(GameObjectType::Solid) | typeBit(GameObjectType::Hazard) | typeBit(GameObjectType::Slope) |
                                         typeBit(GameObjectType::CollisionObject) | typeBit(GameObjectType::AnimatedHazard);

    constexpr uint64_t HAZARD_TYPES = typeBit(GameObjectType::Hazard) | typeBit(GameObjectType::AnimatedHazard);

    // Wave gravity portals must be predicted even when other smart interactions
    // are disabled; otherwise the ghost keeps flying in the wrong direction.
    constexpr uint64_t GRAVITY_PORTAL_TYPES = typeBit(GameObjectType::InverseGravityPortal) |
        typeBit(GameObjectType::NormalGravityPortal) | typeBit(GameObjectType::GravityTogglePortal);

    // Objects the ghost may also interact with when smart prediction is on.
    constexpr uint64_t INTERACT_TYPES =
        typeBit(GameObjectType::YellowJumpPad) | typeBit(GameObjectType::PinkJumpPad) | typeBit(GameObjectType::RedJumpPad) |
        typeBit(GameObjectType::GravityPad) | typeBit(GameObjectType::SpiderPad) | typeBit(GameObjectType::YellowJumpRing) |
        typeBit(GameObjectType::PinkJumpRing) | typeBit(GameObjectType::RedJumpRing) | typeBit(GameObjectType::GravityRing) |
        typeBit(GameObjectType::GreenRing) | typeBit(GameObjectType::DropRing) | typeBit(GameObjectType::CustomRing) |
        typeBit(GameObjectType::DashRing) | typeBit(GameObjectType::GravityDashRing) | typeBit(GameObjectType::SpiderOrb) |
        typeBit(GameObjectType::InverseGravityPortal) | typeBit(GameObjectType::NormalGravityPortal) |
        typeBit(GameObjectType::GravityTogglePortal);

    // Portals that change too much state to simulate: reaching one ends prediction as "safe".
    constexpr uint64_t STOP_TYPES =
        typeBit(GameObjectType::ShipPortal) | typeBit(GameObjectType::CubePortal) | typeBit(GameObjectType::BallPortal) |
        typeBit(GameObjectType::UfoPortal) | typeBit(GameObjectType::WavePortal) | typeBit(GameObjectType::RobotPortal) |
        typeBit(GameObjectType::SpiderPortal) | typeBit(GameObjectType::SwingPortal) | typeBit(GameObjectType::DualPortal) |
        typeBit(GameObjectType::SoloPortal) | typeBit(GameObjectType::TeleportPortal) | typeBit(GameObjectType::TeleportOrb);

    // v2.8: size portals are applied to the ghost instead of ending the prediction.
    // (Mirror portals only flip the screen, so the ghost simply ignores them.)
    constexpr uint64_t SIZE_TYPES = typeBit(GameObjectType::RegularSizePortal) | typeBit(GameObjectType::MiniSizePortal);

    bool hasType(uint64_t mask, GameObject* object) {
        auto type = static_cast<unsigned>(object->m_objectType);
        return type < 64 && ((mask >> type) & 1);
    }

    float speedPortalValue(int id) {
        switch (id) {
            case 200: return 0.7f;   // slow
            case 201: return 0.9f;   // normal
            case 202: return 1.1f;   // fast
            case 203: return 1.3f;   // faster
            case 1334: return 1.6f;  // fastest
            default: return 0.f;
        }
    }

    struct Stage {
        bool enabled;
        int ticksAll;
        int ticksWave;  // v2.78: always == ticksAll (one max delay for every gamemode)
        bool custom;
        bool unlimited;
    };

    // v2.78: F6 stages - 0.5f, 1f, 2f, 4f, 6f, 8f, 16f, 32f, CUSTOM (any number of ticks
    // from the settings), UNLIMITED (no cap at all), OFF. Same delay in every gamemode.
    constexpr Stage STAGES[] = {
        { true, 2, 2, false, false },
        { true, 4, 4, false, false },
        { true, 8, 8, false, false },
        { true, 16, 16, false, false },
        { true, 24, 24, false, false },
        { true, 32, 32, false, false },
        { true, 64, 64, false, false },
        { true, 128, 128, false, false },
        { true, 0, 0, true, false },
        { true, MAX_TICKS, MAX_TICKS, false, true },
        { false, 0, 0, false, false },
    };
    constexpr int STAGE_COUNT = sizeof(STAGES) / sizeof(STAGES[0]);

    struct QueuedInput {
        int ticksLeft;
        bool down;
        double guideFrame = -1.0; // absolute replay clock; only matching physical edges get queued
        size_t guideIndex = 0;
        bool manualGround = false; // discard if live ground/orb contact changes before delivery
    };

    struct ObjSnapshot {
        GameObject* object;
        bool isActivated;
        EffectGameObject* effect;
        bool activated;
        bool byP1;
        bool byP2;
        // v2.85: an orb / dash orb has visual state of its own (the "claimed" flag, a ring the
        // ghost grows while it predicts a dash). The ghost runs the real activation code, so
        // that state has to be put back exactly like the activation flags above.
        RingObject* ring;
        bool claimTouch;
        float scaleX;
        float scaleY;
        float rScaleX;   // the ring's own radius scale: this is what a dash orb grows while it is used
        float rScaleY;
        unsigned char opacity;
    };

    struct Buffer {
        PlayerObject* ghost1 = nullptr;
        PlayerObject* ghost2 = nullptr;
        bool ghostMissingLogged = false;  // v2.92: warned about a missing ghost already
        CCLayer* ghostLayer = nullptr;
        unsigned ghostLayerBase = 0;  // v2.24: children the ghost layer has right after the ghosts are made

        CCNode* panel = nullptr;
        CCLabelBMFont* panelTitle = nullptr;               // current stage
        std::vector<CCLabelBMFont*> panelLines;            // one label per log line (colored)
        bool panelOpen = false;  // closed by default, remembered for the session
        bool panelDirty = false; // v2.71: new log lines, the panel is redrawn once on the next step
        bool perfMode = false;   // v2.71: performance mode
        double userBudget = 6.0; // v2.75: the budget from the settings (budgetMs is this click's)
        bool autoBudget = true;  // v2.75: budget follows the frame rate
        int keys[5] = { 0, 0, 0, 0, 0 };  // stage, export, console, path, forget
        menu_shortcut::PressSequence menuShortcut;
        bool temporaryBypass = false; // runtime-only, never changes the stage or UI
        std::unordered_set<GameObject*> simDisabled;  // v2.75: objects a toggle orb switched off in this prediction
        std::deque<std::string> logLines;

        bool simulating = false;
        bool injecting = false;
        bool ghostDied = false;
        bool ghostHitPortal = false;
        bool waveGravityChanged = false; // the current/best ghost run crossed a flip
        bool secondInputFired = false; // a simulated follow-up actually occurred
        bool rejectPortalSafety = false; // queued-turn checks must reach the second input
        bool realInput = false;
        bool appliedInput = false;
        bool isPlayer1 = true;
        int restoreDepth = 0;        // nested GD reset / startpos / checkpoint restores
        uint64_t attemptSerial = 0;  // do not measure motion across a restore inside update()

        bool enabled = true;
        int stage = 0;
        int ticksAll = 2;
        int ticksWave = 2;

        std::deque<QueuedInput> queue;
        bool orbQueue = false; // v2.96: rapid follow-ups must not collapse a saved orb timing
        orb_buffer_policy::PendingActivation<GameObject> orbPending;
        int shift = 0;  // delay applied to inputs while the queue is active

        float tickLength = TICK;
        bool haveTickLength = false; // the first real step after a restore replaces the default
        int sinceInput = 999;
        int rapid = 0;

        bool smart = true;
        bool console = false;
        double budgetMs = 6.0;
        bool practiceOnly = true;    // v2.1: only buffer in practice mode
        int groundHorizon = 130;     // v2.1: how far ahead cube/ball/spider predictions look
        int releaseShift = 0;        // outstanding press shift (continuous modes retain their hold rules)
        int correctionQuiet = 0;     // runtime-only: do not buffer the rest of a manual correction
        bool manualGroundBlocked = false; // a canceled ground press cannot reappear while still held
        bool manualRoute = false;    // opt-in: conservative, same-ground tap buffering for memory parts
        int waveHorizon = 65;        // v2.2: how far ahead wave predictions look (mini = 15 less)
        int flyerHorizon = 80;       // v2.81: ship / UFO / swing look-ahead (was fixed at 48t = 12f)
        bool assumeOrbs = true;      // v2.2: the ghost clicks every orb it touches ("calculation mode")
        bool held1 = false, held2 = false;   // button state the ghosts are meant to be in
        bool auto1 = false, auto2 = false;   // an orb auto-click is currently held on this ghost
        bool orbTiming = true;       // v2.26: orb clicks at specific timings inside the orb
        int orbClickDelay = 0;       // v2.26: ghost orb auto-clicks wait this many ticks into the orb
        int autoAt1 = -1, autoAt2 = -1;      // v2.26: tick a delayed orb auto-click fires (-1 none, -2 done)
        bool orbWasTiming = false;   // v2.26: the last orb save re-timed a press that was already in the orb
        bool orbWasGround = false;   // v2.93: the last orb save moved a ground press (a jump) into an orb
        bool orbFragile = false;     // v2.96: the chosen timing failed the extra margin checks
        bool fullOrbHorizon = false; // v2.96: orb probes / scores cannot stop early on landing
        int orbNowRet = 0;           // v2.87: ticks the click you actually made survived (for the log)

        bool tryBothOrbs = true;     // v2.4: if a run touches an orb and dies, retry with the other orb choice
        bool orbClick = true;        // v2.4: orb choice of the current run
        bool touchedOrb = false;     // v2.4: the current run touched an orb
        bool skipPress = false;      // v2.4: run without pressing anything (auto-release hold check)
        bool avoidMovers = true;     // v2.4: don't buffer when the ghost's path has moving objects
        bool sawMover = false;       // v2.4: a run this decision touched a moving object
        bool trackMovers = false;    // v2.5.1: watch objects only in this run (not in every search run)
        bool autoRelease = false;    // v2.4: wave auto-release (practice mode only)
        int autoWindow = 6;          // v2.4: hold must die within this many ticks to auto-release
        bool autoReleased = false;   // v2.4: we released for you; your real release is swallowed
        int spamGap = 16;            // v2.5.2: inputs closer than this (ticks) count toward wave spam
        bool waveMargin = true;      // v2.10: center wave saves in the safe window (1 tick of room)
        bool waveV46 = false;        // v2.7: use the old v4.6 wave rules instead of the cube-style ones
        bool orbAlign = true;        // v2.6: hold an early press back until the ghost is inside the orb
        bool orbAlignGround = false; // v2.11.1: also align presses made on the ground (jumps)
        bool ignoreTouching = true;  // v2.31: hazards you touch right now without dying can't kill the ghost
        bool haveRealRect = false;
        CCRect realRect1, realRect2;  // your hitboxes when the prediction starts
        CCRect coreRect1, coreRect2;  // v2.91: the middle of those hitboxes (see coreOf)
        std::unordered_set<GameObject*> harmless;  // hazards on you at the start of this prediction
        int runHarmless = 0;          // v2.91: hazards this run ignored as "you are touching it"
        int baseEscape = -1;         // v2.36: press-now run only survives if you react by this tick
        int baseCrash = -1;          // v2.36: ...otherwise it crashes here
        bool lowLatency = false;     // v2.35: never chain delays, small budget and max delay
        bool explain = false;        // v2.33: log why an input was passed through untouched
        bool deathLog = false;       // v2.32: log what kills the press-now ghost on every no-save
        bool captureKiller = false;  // v2.30: record what kills the ghost in the press-now run
        bool baseTouchedDown = false;  // v2.63: the press-now ghost was back on the ground at some point
        int baseTouchTick = -1;        // v2.79: tick (after the input) when it first landed again
        bool killerSeen = false;
        int killerTick = -1;
        int killerId = 0, killerType = -1;
        bool killerNoTouch = false, killerDisabled = false;
        CCRect killerRect, ghostDeathRect;
        bool robustSaves = true;     // v2.28: a save must also survive with you slightly off
        float ghostShiftX = 0.f;     // v2.28: horizontal offset applied to the ghost's start
        int lateCrash = 90;          // v2.27: cube / ball crashes after this many ticks aren't this click's (0 = off)
        bool predictMovers = false;  // native easing timelines + bounded observed-motion fallback
        bool shipBuffer = false;     // v2.25: buffer ship inputs too
        int shipSpamGap = 6;         // v2.44: ship feathering is normal control, only taps closer than this are spam
        int shipTapStreak = 0;       // v2.84: alternating ship taps in a row (straight-fly rhythm)
        bool lastShipTapDown = false;  // v2.84: direction of the last ship tap in that rhythm
        bool shipStraight = false;   // v2.84: this click is part of a straight-fly rhythm
        float runYRange = 0.f;       // v2.84: vertical travel (max-min y) of the current ship run
        bool perfLog = false;        // v2.21: log time / runs / ghost ticks per click
        int simRuns = 0;             // v2.21: predictions run for the current click
        long simTicks = 0;           // v2.21: ghost ticks stepped for the current click
        bool cbfSync = true;         // v2.18: line the ghost up with Click Between Frames' mid-tick clicks
        float firstStep = 1.f;       // v2.18: fraction of a tick the ghost's first step lasts
        bool inRealUpdate = false;   // v2.18: inside P1's physics step (a CBF click lands here)
        float tickStartX = 0.f;      // v2.18: P1's x at the start of the current tick
        float tickDx = 0.f;          // v2.18: how far P1 moved in the last full tick
        bool dashAutoRelease = false;  // v2.16: let go of a dash for you when it would crash
        bool autoDash = false;       // v2.16: the current auto-release ended a dash
        std::unordered_set<GameObject*> orbsUsed;  // v2.16: orbs the ghost actually used this run
        bool moreTime = true;        // v2.43: at spots you keep dying, delay to give you more time
        bool ballSmart = true;       // v2.45: ball landing rules + spam guard
        bool swingSmart = true;      // v2.51: swing "could you have flipped back" scoring + spam guard
        bool train = false;          // v2.51: training mode: predict, never delay, show how early you were
        bool perLevel = true;        // v2.51: stage + switches remembered per level
        bool heatmap = true;         // v2.51: death marks on the progress bar
        bool saveDing = true;        // v2.56: ding when a click is saved
        CCLabelBMFont* hintLabel = nullptr;  // v2.51: training hint ("2t early")
        CCDrawNode* heatNode = nullptr;      // v2.51: death marks on the progress bar
        bool ufoSmart = true;        // v2.40: UFO landing + "could you have flapped again" scoring
        bool spiderSmart = true;     // v2.15: spider-aware landing + "could you have flipped back" scoring
        int retapAt = -1;            // v2.15: ticks after the input at which the ghost taps again (-1 = never)
        bool robotSmart = true;      // v2.12: alternate reachable hold lengths can make a robot press safe
        bool robotAutoRelease = false;  // v2.12: robot auto-release (practice mode only)
        bool autoNormalRuns = false; // v2.14: let auto-release work outside practice too
        bool usedThisAttempt = false;      // the buffer was on at some point of this attempt
        bool learn = true;           // v2.13: per-level memory learned from your runs
        bool fullState = true;       // v2.11.1: copy the full v2.8 player state into the ghost
        int orbWindow = orb_buffer_policy::DEFAULT_WINDOW; // v2.96: 16-frame orb window
        int simTick = 0;             // v2.6: tick of the current run
        GameObject* firstOrb = nullptr; // first orb encountered by this ghost run
        GameObject* usedOrb = nullptr;  // first orb actually activated by this ghost run
        int firstOrbTick = -1;       // v2.6: first tick the current run touched an orb
        int orbUsedTick = -1;        // v2.6: first tick the current run actually used an orb
        int runOrbs = 0;             // v2.90: orbs the ghost clicked for you in the last run (diagnostic)
        int lastOrbTick = -1;        // v2.82: last tick the current run was still inside an orb
        int lastFirstOrbTick = -1;   // v2.96: contact with the first target, not a later orb
        bool driftCheck = false;     // v2.4: log how far the real player strays from the prediction
        std::vector<CCPoint>* recordPath = nullptr;  // v2.4: ghost1 positions of the current run
        bool showPath = false;       // v2.11: draw the predicted path (F10)
        CCDrawNode* pathNode = nullptr;  // v2.11: owned by the level's object layer
        int pathHoldUntil = 0;       // v2.65: live path waits while a click's path is on screen

        std::unordered_set<GameObject*> simUsed;
        wave_rescue_policy::GravityPortalTracker<GameObject> gravityPortals;
        std::vector<ObjSnapshot> snapshots;
    } buf;

    struct ReplayGuide {
        std::optional<gdr2::Replay> replay;
        replay_guide_policy::Cursor cursor;
        replay_guide_policy::Clock clock;
        replay_guide_policy::ClockMode clockMode = replay_guide_policy::ClockMode::PhysicsTicks;
        bool enabled = false; // session opt-in; importing never switches input control on
        std::string sourceName;
        bool checkpointRestore = false;
        bool loading = false;
        int offset = 0; // live target frame = recorded frame + offset
        uint64_t levelSerial = 0, requestSerial = 0;
    } replayGuide;

    struct GuidePrediction {
        replay_guide_policy::Forecast timing;
        std::chrono::steady_clock::time_point deadline;
    };
    std::optional<GuidePrediction> guidePrediction; // hidden simulation ONLY, never live playback

    // Only the manual-route scorer installs this scope. It tests a literal press,
    // not a guessed future tap/retap/orb route, and cannot wait off the surface.
    struct ManualRoutePrediction {
        std::chrono::steady_clock::time_point deadline;
    };
    std::optional<ManualRoutePrediction> manualRoutePrediction;

    void stopReplayGuide(PlayLayer* layer, std::string reason, bool log = true, bool synchronize = true);
    void resetReplayGuideAttempt(PlayLayer* layer);
    void openReplayGuideMenu();
    void manualRouteChanged();

    std::string stageText();
    void invalidateMovingPrediction();
    void clearMovingPrediction();
    void forgetMovingObjects();
    void verifyMovingPrediction();
    std::string movingPredictionStatus();

    bool gameHasFocus() {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        return process == GetCurrentProcessId();
    }

    bool bypassKeyDown() {
        return gameHasFocus() && (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
    }

    // v2.23 unlocked FPS: GD runs round(max(1, frameTime * 240)) physics steps per frame,
    // so only 60 / 120 / 240 FPS give 240 steps a second (144 FPS -> 288, 360 FPS -> 360).
    // Every window in this mod was written in 240-per-second ticks, so at other frame rates
    // it covered the wrong amount of time (at 360 FPS the cube's look-ahead ended before a
    // jump could land, so every click looked like a death). `st()` converts a 240-tick
    // amount into physics steps at the current rate. At 60 / 120 / 240 FPS it changes nothing.
    float stepScale() {
        float dt = buf.tickLength;
        if (!(dt > 0.001f && dt < 2.f)) {
            return 1.f;
        }
        return std::clamp(TICK / dt, 0.25f, 8.f);
    }

    int st(int ticks240) {
        if (ticks240 <= 0) {
            return ticks240;
        }
        return std::max(1, static_cast<int>(std::lround(ticks240 * stepScale())));
    }

    using Watched = moving_object_policy::History;
    constexpr int MOVER_TICKS = 120;
    constexpr size_t WATCH_LIMIT = 4096;
    std::unordered_map<GameObject*, Watched> watched;

    // v2.4 drift check: the recorded ghost run for your last input and how far you strayed.
    struct Drift {
        std::vector<CCPoint> path;
        bool active = false;
        int index = -1;
        int compared = 0;
        float maxErr = 0.f;
        int maxAt = 0;
    } drift;

    constexpr float PANEL_W = 320.f;
    constexpr float PANEL_H = 178.f;

    // Log line colors: saves green, orbs cyan, auto-release purple, misses grey,
    // budget / skips orange, drift yellow.
    ccColor3B lineColor(std::string const& line) {
        auto starts = [&](char const* prefix) { return line.rfind(prefix, 0) == 0; };
        if (starts("SAVED") || starts("BUFFERED") || starts("MORE TIME")) return { 120, 255, 140 };
        if (starts("ORB") || starts("orb")) return { 90, 220, 255 };
        if (starts("AUTO")) return { 200, 150, 255 };
        if (starts("no save")) return { 175, 175, 190 };
        if (starts("skip") || starts("prediction budget")) return { 255, 180, 80 };
        if (starts("drift")) return { 255, 240, 150 };
        if (starts("ghost killed") || starts("  hitbox")) return { 255, 120, 120 };
        if (starts("perf")) return { 150, 200, 255 };
        if (starts("F6") || starts("v2") || starts("path") || starts("Click") || starts("CBF")) return { 255, 215, 90 };
        if (starts("pass")) return { 140, 150, 170 };
        if (starts("memory")) return { 255, 150, 220 };
        if (starts("console")) return { 150, 255, 200 };
        return { 255, 255, 255 };
    }

    // In-game console (F9): current stage + the same live log the Windows console shows.
    // Hidden by default; only touched when open, so it costs nothing while closed.
    void refreshPanel() {
        if (!buf.panel) {
            return;
        }
        buf.panel->setVisible(buf.panelOpen);
        if (!buf.panelOpen) {
            return;
        }
        buf.panelTitle->setString(stageText().c_str());
        buf.panelTitle->limitLabelWidth(PANEL_W - 20.f, 0.4f, 0.2f);
        size_t first = buf.logLines.size() > buf.panelLines.size() ? buf.logLines.size() - buf.panelLines.size() : 0;
        for (size_t i = 0; i < buf.panelLines.size(); ++i) {
            auto* label = buf.panelLines[i];
            size_t at = first + i;
            if (at < buf.logLines.size()) {
                auto const& line = buf.logLines[at];
                label->setString(line.c_str());
                label->setColor(lineColor(line));
                label->limitLabelWidth(PANEL_W - 20.f, 0.55f, 0.3f);
            }
            else {
                label->setString("");
            }
        }
    }

    // Log line -> in-game panel history, plus the Windows console if enabled.
    // (Formatting a short string is cheap; it was the synchronous console writes
    //  that hitched, and those still only happen with the console setting on.)
    // v2.29: the full log (not just the 8 lines on screen) for the F8 export, with the
    // physics step each line happened on.
    constexpr size_t EXPORT_LINES = 400;
    std::deque<std::string> exportLines;
    int logClock = 0;  // physics steps since the level started, kept by the update hook

    template <class... Args>
    void say(fmt::format_string<Args...> f, Args&&... args) {
        auto msg = fmt::format(f, std::forward<Args>(args)...);
        exportLines.push_back(fmt::format("[{:>6}] {}", logClock, msg));
        while (exportLines.size() > EXPORT_LINES) {
            exportLines.pop_front();
        }
        buf.logLines.push_back(msg);
        while (buf.logLines.size() > PANEL_LINES) {
            buf.logLines.pop_front();
        }
        if (buf.console) {
            std::printf("[InputBuffer] %s\n", msg.c_str());
        }
        // v2.71: redrawn once per physics step instead of on every line (a click that logs
        // 4 lines rebuilt all 8 labels 4 times)
        buf.panelDirty = buf.panelOpen;
    }

    bool isGhost(PlayerObject* p) {
        return p && (p == buf.ghost1 || p == buf.ghost2);
    }

    void resetPending() {
        if (replayGuide.cursor.running) replayGuide.cursor.suspend("Input sequence reset; restart to re-arm");
        buf.queue.clear();
        buf.correctionQuiet = 0;
        buf.manualGroundBlocked = false;
        buf.orbQueue = false;
        buf.orbPending.clear();
        buf.shift = 0;
        buf.releaseShift = 0;
    }

    // v2.75: "F6", "G", "7", "None" -> key code (0 = unbound)
    int parseKey(std::string name) {
        for (auto& c : name) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (name.size() >= 2 && name[0] == 'F') {
            int n = std::atoi(name.c_str() + 1);
            if (n >= 1 && n <= 12) {
                return KEY_F1 + (n - 1);
            }
        }
        if (name.size() == 1 && name[0] >= 'A' && name[0] <= 'Z') {
            return KEY_A + (name[0] - 'A');
        }
        if (name.size() == 1 && name[0] >= '0' && name[0] <= '9') {
            return KEY_Zero + (name[0] - '0');
        }
        return 0;
    }

    void readSettings() {
        auto* mod = Mod::get();
        buf.smart = mod->getSettingValue<bool>("smart-prediction");
        buf.budgetMs = mod->getSettingValue<double>("sim-budget-ms");
        buf.autoBudget = mod->getSettingValue<bool>("auto-budget");
        // v2.75 rebindable keys
        char const* keyNames[] = { "key-stage", "key-export", "key-console", "key-path", "key-forget" };
        for (int i = 0; i < 5; ++i) {
            buf.keys[i] = parseKey(mod->getSettingValue<std::string>(keyNames[i]));
        }
        buf.practiceOnly = mod->getSettingValue<bool>("practice-only");
        buf.groundHorizon = static_cast<int>(mod->getSettingValue<int64_t>("ground-horizon"));
        buf.waveHorizon = static_cast<int>(mod->getSettingValue<int64_t>("wave-horizon"));
        buf.flyerHorizon = static_cast<int>(mod->getSettingValue<int64_t>("flyer-horizon"));
        buf.assumeOrbs = mod->getSettingValue<bool>("orb-assume-hit");
        buf.orbClick = buf.assumeOrbs;
        buf.tryBothOrbs = mod->getSettingValue<bool>("orb-try-both");
        buf.avoidMovers = mod->getSettingValue<bool>("avoid-moving-objects");
        buf.autoRelease = mod->getSettingValue<bool>("wave-auto-release");
        buf.autoWindow = static_cast<int>(mod->getSettingValue<int64_t>("auto-release-window"));
        buf.driftCheck = mod->getSettingValue<bool>("drift-check");
        buf.spamGap = static_cast<int>(mod->getSettingValue<int64_t>("wave-spam-gap"));
        buf.orbAlign = mod->getSettingValue<bool>("orb-align");
        buf.orbTiming = mod->getSettingValue<bool>("orb-timing");
        bool previousRoute = buf.manualRoute;
        buf.manualRoute = mod->getSettingValue<bool>("manual-route");
        if (previousRoute != buf.manualRoute) manualRouteChanged();
        buf.orbAlignGround = mod->getSettingValue<bool>("orb-align-ground");
        buf.fullState = mod->getSettingValue<bool>("full-ghost-state");
        buf.learn = mod->getSettingValue<bool>("level-memory");
        buf.robotSmart = mod->getSettingValue<bool>("robot-smart");
        buf.spiderSmart = mod->getSettingValue<bool>("spider-smart");
        buf.ufoSmart = mod->getSettingValue<bool>("ufo-smart");
        buf.ballSmart = mod->getSettingValue<bool>("ball-smart");
        buf.swingSmart = mod->getSettingValue<bool>("swing-smart");
        buf.train = mod->getSettingValue<bool>("training-mode");
        buf.perLevel = mod->getSettingValue<bool>("per-level-settings");
        buf.heatmap = mod->getSettingValue<bool>("death-heatmap");
        buf.saveDing = mod->getSettingValue<bool>("save-ding");
        buf.moreTime = mod->getSettingValue<bool>("more-time-death-spots");
        buf.dashAutoRelease = mod->getSettingValue<bool>("dash-auto-release");
        buf.perfLog = mod->getSettingValue<bool>("perf-log");
        buf.shipBuffer = mod->getSettingValue<bool>("ship-buffer");
        buf.lateCrash = static_cast<int>(mod->getSettingValue<int64_t>("cube-late-crash"));
        buf.robustSaves = mod->getSettingValue<bool>("robust-saves");
        buf.ignoreTouching = mod->getSettingValue<bool>("ignore-touching-hazards");
        buf.deathLog = mod->getSettingValue<bool>("death-log");
        buf.explain = mod->getSettingValue<bool>("explain-inputs");
        // v2.35 low latency mode: for players who feel the buffer as input lag. Short searches
        // (no frame hitches), at most 1 frame of delay, no extra "margin" ticks, and clicks
        // made while a delay is waiting aren't shifted (see intercept).
        buf.lowLatency = mod->getSettingValue<bool>("low-latency");
        if (buf.lowLatency) {
            buf.budgetMs = std::min(buf.budgetMs, 3.0);
            buf.robustSaves = false;
            buf.waveMargin = false;
        }
        buf.predictMovers = mod->getSettingValue<bool>("predict-moving-objects");
        buf.shipSpamGap = static_cast<int>(mod->getSettingValue<int64_t>("ship-spam-gap"));
        buf.cbfSync = mod->getSettingValue<bool>("cbf-sync");
        buf.robotAutoRelease = mod->getSettingValue<bool>("robot-auto-release");
        buf.autoNormalRuns = mod->getSettingValue<bool>("auto-release-normal-runs");
        buf.waveV46 = mod->getSettingValue<bool>("wave-v46");
        buf.waveMargin = mod->getSettingValue<bool>("wave-safety-margin") && !buf.lowLatency;
        buf.orbWindow = static_cast<int>(mod->getSettingValue<int64_t>("orb-align-ticks"));
        // v2.71 performance mode: for PCs that drop frames on clicks. Shorter searches, no
        // extra robustness runs off, and the debug runs (drift check, live path view) off.
        // v2.86: performance mode no longer switches orb timing off behind your back - the
        // setting said "on", so orb clicks were re-timed never and the setting looked dead.
        buf.perfMode = mod->getSettingValue<bool>("performance-mode");
        if (buf.perfMode) {
            buf.budgetMs = std::min(buf.budgetMs, 4.0);
            buf.robustSaves = false;
            buf.driftCheck = false;
        }
        buf.userBudget = buf.budgetMs;
    }

    // v2.76 auto budget: the budget setting is used as it is, and only cut (to 4 ms) while
    // the game is already dropping frames. v2.75 also capped every click at 45% of a frame:
    // at 240+ fps that was 2 ms, too short for a long cube jump's search (Penumbral's first
    // jump: only +1..+5 delays were ever tried, so most clicks got no save).
    void clickBudget() {
        double budget = buf.userBudget;
        // v2.79: stages over 16f (64 ticks) have to scan more delays than fit in ~1 frame
        // of prediction time, or early clicks beyond that are never reached. Whoever picks
        // such a stage opts out of the auto frame caps; the budget setting still bounds it
        // (and performance / low-latency modes still lower that budget in readSettings()).
        if (buf.autoBudget && buf.ticksAll <= 64) {
            auto* director = CCDirector::get();
            double interval = director->getAnimationInterval() * 1000.0;
            double frame = director->getDeltaTime() * 1000.0;
            // v2.77: at most about one frame per click (never under 4 ms, so long cube jumps
            // still get searched): 4.2 ms at 240 fps, 7 ms at 144, the setting at 60
            if (interval > 0.0) {
                budget = std::min(budget, std::max(4.0, interval));
            }
            if (interval > 0.0 && frame > std::max(interval * 2.0, 20.0)) {
                budget = std::min(budget, 4.0);
            }
        }
        buf.budgetMs = budget;
    }

    void applyStage() {
        auto const& s = STAGES[buf.stage];
        buf.enabled = s.enabled;
        if (s.custom) {
            // v2.78: one custom value for every gamemode (wave and ship included), no cap
            // besides the MAX_TICKS safety ceiling so a typed-in huge number can't overflow.
            int64_t custom = Mod::get()->getSettingValue<int64_t>("custom-ticks");
            buf.ticksAll = buf.ticksWave = static_cast<int>(std::clamp<int64_t>(custom, 0, MAX_TICKS));
        }
        else {
            buf.ticksAll = s.ticksAll;
            buf.ticksWave = s.ticksWave;
        }
    }

    size_t memorySpots();

    // v2.29 F8: copy the console to the clipboard (and save it to console-export.txt in the
    // mod's save folder), with the version, level, physics rate and settings on top, so it
    // can be pasted somewhere in one go.
    void exportConsole() {
        auto* mod = Mod::get();
        auto* layer = GameManager::get()->m_playLayer;
        std::string text;
        text += fmt::format("Click Before Frames {} console export\n", mod->getVersion().toVString());
        if (layer && layer->m_level) {
            text += fmt::format("Level: {} (id {}){}\n", std::string(layer->m_level->m_levelName), layer->m_level->m_levelID.value(),
                layer->m_isPracticeMode ? ", practice" : "");
        }
        float dt = buf.tickLength > 0.001f ? buf.tickLength : TICK;
        text += fmt::format("{} | physics ~{:.0f} steps/s\n", stageText(), 60.f / dt);
        text += fmt::format("budget {:g} ms | smart {} | full state {} | robust {} | late crash {} | practice only {}\n", buf.budgetMs,
            buf.smart, buf.fullState, buf.robustSaves, buf.lateCrash, buf.practiceOnly);
        text += fmt::format("orbs: align {} (ground {}, {}t) timing {} assume {} both {} | memory {} ({} spots)\n", buf.orbAlign,
            buf.orbAlignGround, buf.orbWindow, buf.orbTiming, buf.assumeOrbs, buf.tryBothOrbs, buf.learn, memorySpots());
        text += fmt::format("wave: v4.6 {} margin {} horizon {} spam gap {} | robot smart {} | spider smart {} | ship {} (same max delay as every mode)\n",
            buf.waveV46, buf.waveMargin, buf.waveHorizon, buf.spamGap, buf.robotSmart, buf.spiderSmart, buf.shipBuffer);
        text += fmt::format("auto-release: wave {} robot {} dash {} normal runs {} window {} | movers: avoid {} predict {}\n",
            buf.autoRelease, buf.robotAutoRelease, buf.dashAutoRelease, buf.autoNormalRuns, buf.autoWindow, buf.avoidMovers,
            buf.predictMovers);
        text += movingPredictionStatus();
        text += fmt::format("manual route {} | correction quiet {}t | canceled ground hold {}\n",
            buf.manualRoute, buf.correctionQuiet, buf.manualGroundBlocked);
        text += fmt::format("GDR2: loaded {} armed {} running {} offset {} clock {} | {}\n",
            replayGuide.replay.has_value(), replayGuide.enabled, replayGuide.cursor.running, replayGuide.offset,
            replayGuide.clockMode == replay_guide_policy::ClockMode::PhysicsTicks ? "standard" : "raw",
            replayGuide.cursor.reason);
        text += fmt::format("debug: drift check {} | path view {} | perf log {} | death log {} | ignore touching {}\n", buf.driftCheck,
            buf.showPath, buf.perfLog, buf.deathLog, buf.ignoreTouching);
        text += fmt::format("explain inputs {} | low latency {} | cbf sync {}{}\n", buf.explain, buf.lowLatency, buf.cbfSync,
            Loader::get()->isModLoaded("syzzi.click_between_frames") ? " (CBF loaded)" : "");
        // v2.39: CBF Extrapolate only changes what's drawn (a hidden player run ahead to "now"),
        // never the real player's physics, so predictions aren't affected by it.
        if (Loader::get()->isModLoaded("square3ang.cbfextrapolate")) {
            text += "CBF Extrapolate loaded (visual only)\n";
        }
        text += "----\n";
        for (auto const& line : exportLines) {
            text += line;
            text += '\n';
        }

        bool copied = geode::utils::clipboard::write(text);
        std::error_code ec;
        std::filesystem::create_directories(saveDirectory(), ec);
        std::ofstream(saveDirectory() / "console-export.txt", std::ios::trunc) << text;
        say("console {} ({} lines) + saved to console-export.txt", copied ? "copied to clipboard" : "NOT copied", exportLines.size());
    }

    std::string stageText() {
        if (!buf.enabled) {
            return "Buffer: OFF";
        }
        if (STAGES[buf.stage].unlimited) {
            return fmt::format("Buffer: unlimited (all modes){}", buf.train ? " [training]" : "");
        }
        return fmt::format("Buffer{}: {:g}f (all modes){}", STAGES[buf.stage].custom ? " (custom)" : "", buf.ticksAll * TICK,
            buf.train ? " [training]" : "");
    }

    void dropGhosts() {
        ++replayGuide.levelSerial;
        ++replayGuide.requestSerial;
        replayGuide.replay.reset();
        replayGuide.sourceName.clear();
        replayGuide.enabled = replayGuide.loading = false;
        replayGuide.cursor = {};
        replayGuide.clock.reset();
        replayGuide.offset = 0;
        replayGuide.clockMode = replay_guide_policy::ClockMode::PhysicsTicks;
        guidePrediction.reset();
        for (auto** g : { &buf.ghost1, &buf.ghost2 }) {
            if (*g) {
                (*g)->removeFromParentAndCleanup(true);
                (*g)->release();
                *g = nullptr;
            }
        }
        if (buf.ghostLayer) {
            buf.ghostLayer->removeAllChildrenWithCleanup(true);
            buf.ghostLayer->release();
            buf.ghostLayer = nullptr;
        }
        // panel nodes are owned by the PlayLayer
        buf.panel = nullptr;
        buf.panelTitle = nullptr;
        buf.panelLines.clear();
        buf.pathNode = nullptr;
        buf.simulating = false;
        buf.injecting = false;
        buf.menuShortcut.reset();
        buf.temporaryBypass = false;
        buf.rapid = 0;
        buf.correctionQuiet = 0;
        manualRoutePrediction.reset();
        buf.autoReleased = false;
        buf.recordPath = nullptr;
        forgetMovingObjects();
        drift.active = false;
        resetPending();
    }

    // PERF: v1 created ghosts with the PlayLayer as their parent layer and put them in
    // the object layer. PlayerObject::init adds ~13 particle systems, 2 motion streaks,
    // a wave trail and a ghost trail to that parent layer, so every frame the game was
    // updating and drawing two invisible players' worth of effects (which also kept
    // emitting wherever the ghost was last simulated). Ghosts now live in a detached
    // layer that is never added to the scene: cocos never visits/draws it and its
    // nodes' scheduled updates stay paused, so the ghosts cost nothing between clicks.
    PlayerObject* makeGhost(PlayLayer* layer) {
        if (!buf.ghostLayer) {
            buf.ghostLayer = CCLayer::create();
            buf.ghostLayer->retain();
        }
        auto* ghost = PlayerObject::create(1, 1, layer, buf.ghostLayer, true);
        ghost->retain();
        ghost->setPosition(CCPoint(0.f, 105.f));
        ghost->setVisible(false);
        buf.ghostLayer->addChild(ghost);
        return ghost;
    }

    // v2.24: anything the ghosts left in their layer since they were made (trail fade-outs,
    // effect nodes...) is removed with cleanup, which also takes it off the scheduler and
    // the action manager. Without this every prediction left a few paused nodes behind,
    // and the game iterates all of them every frame: the FPS sank a little with each save.
    void sweepGhostLayer() {
        if (!buf.ghostLayer) {
            return;
        }
        auto* children = buf.ghostLayer->getChildren();
        while (children && children->count() > buf.ghostLayerBase) {
            auto* node = static_cast<CCNode*>(children->lastObject());
            buf.ghostLayer->removeChild(node, true);
        }
    }

    void sendButton(PlayLayer* layer, bool down) {
        buf.injecting = true;
        buf.appliedInput = down;
        layer->handleButton(down, 1, buf.isPlayer1);
        buf.injecting = false;
    }

    void pressGhost(PlayerObject* ghost, bool down) {
        (ghost == buf.ghost1 ? buf.held1 : buf.held2) =
            player_input_state::applyGhostJump(*ghost, down, PlayerButton::Jump);
    }

    void copyState(PlayerObject* ghost, PlayerObject* real) {
        ghost->setVisible(false);
        ghost->resetTouchedRings(true);
        ghost->copyAttributes(real);
        // Preserve both axes: a mirrored or inverted sprite need not have uniform scale.
        ghost->setScaleX(real->getScaleX());
        ghost->setScaleY(real->getScaleY());
        ghost->setContentSize(real->getContentSize());
        ghost->m_width = real->m_width;
        ghost->m_height = real->m_height;
        // These are essential physics state, even when the optional full-state copy is off.
        // Ghosts are reused, so never let a previous normal/inverted run leak into this one.
        ghost->setPosition(real->getPosition());
        ghost->m_position = real->m_position;
        ghost->m_gravityMod = real->m_gravityMod;
        ghost->m_gravity = real->m_gravity;
        ghost->m_yStart = real->m_yStart;
        ghost->m_fixGravityBug = real->m_fixGravityBug;
        ghost->m_yVelocity = real->m_yVelocity;
        ghost->m_fallSpeed = real->m_fallSpeed;
        ghost->m_stateFlipGravity = real->m_stateFlipGravity;
        ghost->m_isGoingLeft = real->m_isGoingLeft;
        ghost->m_isSideways = real->m_isSideways;
        ghost->m_lastPortalPos = real->m_lastPortalPos;
        ghost->m_isOnGround = real->m_isOnGround;
        ghost->m_isShip = real->m_isShip;
        ghost->m_isBird = real->m_isBird;
        ghost->m_isBall = real->m_isBall;
        ghost->m_isDart = real->m_isDart;
        ghost->m_isRobot = real->m_isRobot;
        ghost->m_isSpider = real->m_isSpider;
        ghost->m_isSwing = real->m_isSwing;
        ghost->m_isUpsideDown = real->m_isUpsideDown;
        ghost->m_vehicleSize = real->m_vehicleSize;
        ghost->m_playerSpeed = real->m_playerSpeed;
        ghost->m_isDashing = real->m_isDashing;
        ghost->m_lastActivatedPortal = real->m_lastActivatedPortal;
        if (buf.ghostShiftX != 0.f) {
            // v2.28 robustness check: start the ghost a little ahead of / behind you, the way a
            // real run is a fraction of a tick off from the prediction.
            CCPoint pos = real->getPosition();
            pos.x += buf.ghostShiftX;
            ghost->setPosition(pos);
            ghost->m_position = pos;
        }

        // Button / jump-buffer state. Without this the ghost keeps whatever button
        // state the PREVIOUS simulation left it in (usually "held"), so on some clicks
        // its pushButton() is a no-op or it auto-jumps from hold, and the prediction
        // flips between right and wrong from click to click.
        player_input_state::copy(*ghost, *real);
        player_input_state::copyOrbContacts(*ghost, *real);
        player_runtime_state::copy(*ghost, *real);
        if (!buf.fullState) {
            return;
        }

        // v2.8: everything else the physics step reads, so every mode matches the real
        // player: cube / ball / ufo / wave / robot / spider / swing, mini, upside down,
        // reverse (going left), sideways, dual. copyAttributes() doesn't carry most of
        // it, the slope state above all (wave and cube riding slopes drifted without it).
        ghost->m_reverseSync = real->m_reverseSync;
        ghost->m_reverseCooldown = real->m_reverseCooldown;
        ghost->m_maybeReverseSpeed = real->m_maybeReverseSpeed;
        ghost->m_reverseSyncStep = real->m_reverseSyncStep;
        ghost->m_speedMultiplier = real->m_speedMultiplier;
        // vertical motion
        ghost->m_yVelocityBeforeSlope = real->m_yVelocityBeforeSlope;
        ghost->m_yVelocityRelated = real->m_yVelocityRelated;
        ghost->m_diagonalYStep = real->m_diagonalYStep;
        ghost->m_groundYVelocity = real->m_groundYVelocity;
        ghost->m_accelerationOrSpeed = real->m_accelerationOrSpeed;
        ghost->m_isAccelerating = real->m_isAccelerating;
        ghost->m_hasStartedFalling = real->m_hasStartedFalling;
        ghost->m_touchingGround = real->m_touchingGround;
        ghost->m_landedSinceFlip = real->m_landedSinceFlip;
        ghost->m_wasTouchingGround = real->m_wasTouchingGround;
        ghost->m_stateOnGround = real->m_stateOnGround;
        ghost->m_lastLandTime = real->m_lastLandTime;
        ghost->m_lastJumpTime = real->m_lastJumpTime;
        ghost->m_lastFlipTime = real->m_lastFlipTime;
        ghost->m_lastSpiderFlipTime = real->m_lastSpiderFlipTime;
        ghost->m_lastGroundedPos = real->m_lastGroundedPos;
        ghost->m_lastSlopeSnapOffset = real->m_lastSlopeSnapOffset;

        // slopes
        ghost->m_isOnSlope = real->m_isOnSlope;
        ghost->m_wasOnSlope = real->m_wasOnSlope;
        ghost->m_slopeVelocity = real->m_slopeVelocity;
        ghost->m_slopeResnapped = real->m_slopeResnapped;
        ghost->m_currentSlope = real->m_currentSlope;
        ghost->m_currentSlope2 = real->m_currentSlope2;
        ghost->m_currentPotentialSlope = real->m_currentPotentialSlope;
        ghost->m_isCollidingWithSlope = real->m_isCollidingWithSlope;
        ghost->m_collidingWithSlopeId = real->m_collidingWithSlopeId;
        ghost->m_slopeIsDownhill = real->m_slopeIsDownhill;
        ghost->m_slopeAngle = real->m_slopeAngle;
        ghost->m_slopeAngleRadians = real->m_slopeAngleRadians;
        ghost->m_slopeRotation = real->m_slopeRotation;
        ghost->m_currentSlopeYVelocity = real->m_currentSlopeYVelocity;
        ghost->m_isCurrentSlopeTop = real->m_isCurrentSlopeTop;
        ghost->m_slopeStartTime = real->m_slopeStartTime;
        ghost->m_slopeEndTime = real->m_slopeEndTime;
        ghost->m_slopeSlidingMaybeRotated = real->m_slopeSlidingMaybeRotated;
        ghost->m_stateDartSlide = real->m_stateDartSlide;

        // what it's standing on / touching
        ghost->m_lastGroundObject = real->m_lastGroundObject;
        ghost->m_preLastGroundObject = real->m_preLastGroundObject;
        ghost->m_maybeLastGroundObject = real->m_maybeLastGroundObject;
        ghost->m_collidedObject = real->m_collidedObject;
        ghost->m_objectSnappedTo = real->m_objectSnappedTo;
        ghost->m_snapDistance = real->m_snapDistance;
        ghost->m_lastCollisionBottom = real->m_lastCollisionBottom;
        ghost->m_lastCollisionTop = real->m_lastCollisionTop;
        ghost->m_lastCollisionLeft = real->m_lastCollisionLeft;
        ghost->m_lastCollisionRight = real->m_lastCollisionRight;
        ghost->m_collidedTopMinY = real->m_collidedTopMinY;
        ghost->m_collidedBottomMaxY = real->m_collidedBottomMaxY;
        ghost->m_collidedLeftMaxX = real->m_collidedLeftMaxX;
        ghost->m_collidedRightMinX = real->m_collidedRightMinX;

        // dash orbs
        ghost->m_dashX = real->m_dashX;
        ghost->m_dashY = real->m_dashY;
        ghost->m_dashAngle = real->m_dashAngle;
        ghost->m_dashStartTime = real->m_dashStartTime;
        ghost->m_dashRing = real->m_dashRing;
        ghost->m_dashFireFrame = real->m_dashFireFrame;

        // force / boost / state triggers already acting on the player
        ghost->m_stateForce = real->m_stateForce;
        ghost->m_stateForceVector = real->m_stateForceVector;
        ghost->m_affectedByForces = real->m_affectedByForces;
        ghost->m_touchedForceIds = real->m_touchedForceIds;
        ghost->m_stateBoostX = real->m_stateBoostX;
        ghost->m_stateBoostY = real->m_stateBoostY;
        ghost->m_stateHitHead = real->m_stateHitHead;
        ghost->m_stateNoAutoJump = real->m_stateNoAutoJump;
        ghost->m_stateScale = real->m_stateScale;
        ghost->m_stateNoWallPush = real->m_stateNoWallPush;
    }

    // Your recent input timings, so predictions model what you actually do instead of
    // an infinite hold: cube taps (holding auto-re-jumps) and robot holds (they set the
    // jump height).
    constexpr int HOLD_SAMPLES = 8;

    struct HoldStats {
        int samples[HOLD_SAMPLES] = {};
        int count = 0;
        int index = 0;

        void add(int ticks) {
            samples[index] = std::clamp(ticks, 1, 240);
            index = (index + 1) % HOLD_SAMPLES;
            count = std::min(count + 1, HOLD_SAMPLES);
        }

        // percentile of the recent samples, or `fallback` with no samples yet
        int pick(int fallback, int percent) const {
            if (count == 0) {
                return fallback;
            }
            int tmp[HOLD_SAMPLES];
            std::copy(samples, samples + count, tmp);
            int at = std::min(count - 1, count * percent / 100);
            std::nth_element(tmp, tmp + at, tmp + count);
            return tmp[at];
        }
    };

    HoldStats tapHold, robotHold;
    int tickCount = 0;

    enum class InputKind { Tap, Wave, Robot, Other };
    int pressTick = -1;
    InputKind pressKind = InputKind::Other;

    // Cube / ball / ufo / spider / swing are tapped. Ship, wave and robot are held, and
    // each keeps its own samples so long holds don't pollute the cube's tap length.
    InputKind kindOf(PlayerObject* p) {
        if (!p || p->m_isShip) {
            return InputKind::Other;
        }
        if (p->m_isDart) {
            return InputKind::Wave;
        }
        return p->m_isRobot ? InputKind::Robot : InputKind::Tap;
    }

    void recordRealInput(bool down, PlayerObject* p1) {
        if (down) {
            pressTick = tickCount;
            pressKind = kindOf(p1);
            return;
        }
        if (pressTick < 0) {
            return;
        }
        int held = tickCount - pressTick;
        pressTick = -1;
        if (buf.autoReleased) {
            return;  // the game already let go earlier; this length isn't a real hold
        }
        switch (pressKind) {
            case InputKind::Tap: tapHold.add(held); break;
            case InputKind::Robot: robotHold.add(held); break;
            default: break;
        }
    }

    // A hold that spans a death / restart / new level isn't a real tap length.
    void forgetPress() {
        pressTick = -1;
    }

    int holdEstimate() {
        return tapHold.pick(st(12), 50);  // ~50 ms, a typical tap
    }

    moving_object_policy::Pose motionPose(GameObject* object) {
        return {{object->m_positionX, object->m_positionY}, object->getRotationX(), object->getRotationY()};
    }

    void watchObject(GameObject* object, bool report = true) {
        auto it = watched.find(object);
        if (it == watched.end() && watched.size() < WATCH_LIMIT) {
            auto& history = watched[object];
            history.observe(motionPose(object), tickCount, buf.tickLength / 60.0);
        }
        else if (report && it != watched.end() && tickCount - it->second.movedTick < st(MOVER_TICKS)) {
            buf.sawMover = true;
        }
    }

    std::vector<GameObject*> movingNow;

    void updateWatched() {
        verifyMovingPrediction();
        movingNow.clear();
        double px = 0.0, px2 = 0.0;
        bool prune = false;
        if (auto* layer = GameManager::get()->m_playLayer; layer && layer->m_player1) {
            px = layer->m_player1->getPosition().x;
            px2 = layer->m_gameState.m_isDualMode && layer->m_player2 ? layer->m_player2->getPosition().x : px;
            prune = true;
        }
        for (auto it = watched.begin(); it != watched.end();) {
            auto* object = it->first;
            auto& history = it->second;
            if (prune && std::min(std::abs(object->m_positionX - px), std::abs(object->m_positionX - px2)) > 1600.0) {
                it = watched.erase(it);
                continue;
            }
            history.observe(motionPose(object), tickCount, buf.tickLength / 60.0);
            if (history.moving()) movingNow.push_back(object);
            ++it;
        }
        invalidateMovingPrediction();
    }

    // Scalar scene snapshots and prefix caching are shared by candidate inputs.
    // Native geometry is only borrowed for collision checks, then restored as a
    // transaction. Neither this path nor the policy can step a live action manager.
    using MotionIndex = moving_scene_policy::Index;
    constexpr MotionIndex NO_MOTION = moving_scene_policy::NONE;
    struct Mover {
        GameObject* object;
        moving_object_state::Geometry<GameObject> geometry;
        CCRect originalRect;
        MotionIndex body;
    };
    std::vector<Mover> movers;
    std::unordered_map<GameObject*, size_t> moverIndices;
    std::unordered_set<GameObject*> checkedMovers;
    // Strict is the default. Only an ordinary, physically supplied edge enters
    // the resilient preview scope; guides/manual-route/auto-release override it.
    struct MotionForecastState {
        bool ordinary = false, limited = false;
        char const* reason = "none";
        void limit(char const* why) { if (!limited) reason = why; limited = true; }
    };
    MotionForecastState motionForecast;
    struct MotionForecastScope {
        MotionForecastState saved = motionForecast;
        explicit MotionForecastScope(bool ordinary = false) { motionForecast = {ordinary, false, "none"}; }
        ~MotionForecastScope() {
            if (motionForecast.ordinary && motionForecast.limited && buf.explain)
                say("motion forecast best effort: {} (unverified)", motionForecast.reason);
            motionForecast = saved;
        }
    };
    moving_scene_policy::Scene motionScene;
    moving_scene_policy::Timeline motionTimeline;
    std::optional<moving_scene_policy::Scene> motionPreviewScene;
    moving_scene_policy::Timeline motionPreviewTimeline;
    bool motionPreviewPrepared = false, motionPreviewActive = false;
    char const* motionPreviewSceneIssue = nullptr;
    char const* motionLastPreviewIssue = "none";
    char const* motionCollectionIssue = "scene collection incomplete";
    std::vector<std::pair<int, int>> motionUnsupportedTriggers; // bounded diagnostic sample: object ID, UID
    moving_scene_policy::SpatialIndex moverSpatial;
    std::vector<size_t> nearbyMovers;
    int motionTick = -1, motionHorizon = 0;
    float motionPhase = 1.f, motionStep = TICK;
    bool motionDirty = true, motionRunUncertain = false;
    bool worldAlreadyAdvanced = false, motionWorldAdvanced = false;
    PlayLayer* motionLayer = nullptr;
    struct MotionExpected { moving_object_policy::Pose pose; int tick; float step; };
    std::unordered_map<GameObject*, MotionExpected> motionExpected;
    std::unordered_map<GameObject*, moving_scene_policy::Verification> motionVerification;
    size_t motionMismatches = 0;
    char const* motionLastIssue = "none";

    void verifyMovingPrediction() {
        if (buf.simulating) return;
        for (auto const& [object, expected] : motionExpected) {
            if (tickCount != expected.tick + 1 || expected.step != buf.tickLength) continue;
            if (motionVerification.size() >= moving_scene_policy::Limits::BODIES && !motionVerification.contains(object)) continue;
            auto& verification = motionVerification[object];
            if (!verification.observe(expected.pose, motionPose(object), tickCount, st(12))) ++motionMismatches;
        }
        motionExpected.clear();
    }

    std::string movingPredictionStatus() {
        size_t uncertain = 0;
        for (auto const& b : motionScene.bodies) uncertain += b.uncertain ? 1 : 0;
        return fmt::format("motion scene: {} colliders, {} bodies, {} actions, {} events, {} pending | uncertain {} capped {} | cache {} hits {} branches {} | measured mismatches {} | last stop: {}\n",
            movers.size(), motionScene.bodies.size(), motionScene.actions.size(), motionScene.events.size(), motionScene.pending.size(),
            uncertain, motionScene.truncated, motionTimeline.cachedFrames(), motionTimeline.cacheHits, motionTimeline.rebuilds,
            motionMismatches, motionLastIssue) + fmt::format("motion input preview: {} | cache {} hits {} branches {} | last limit: {} | collection limit: {}\n",
                motionPreviewPrepared, motionPreviewTimeline.cachedFrames(), motionPreviewTimeline.cacheHits, motionPreviewTimeline.rebuilds,
                motionLastPreviewIssue, motionScene.truncated ? motionCollectionIssue : "none") + [&] {
                    std::string details;
                    for (auto [id, uid] : motionUnsupportedTriggers) details += fmt::format(" obj {} uid {};", id, uid);
                    return details.empty() ? std::string() : fmt::format("unsupported future trigger sample:{}\n", details);
                }();
    }

    void invalidateMovingPrediction() { motionDirty = true; }

    void clearMovingPrediction() {
        movers.clear(); moverIndices.clear(); checkedMovers.clear(); nearbyMovers.clear();
        motionScene = {}; motionTimeline = {}; moverSpatial = {};
        motionPreviewScene.reset(); motionPreviewTimeline = {};
        motionPreviewPrepared = motionPreviewActive = false; motionPreviewSceneIssue = nullptr;
        motionCollectionIssue = "scene collection incomplete"; motionUnsupportedTriggers.clear();
        motionLayer = nullptr; motionTick = -1; motionHorizon = 0;
        motionDirty = true; motionRunUncertain = false;
    }

    void forgetMovingObjects() {
        watched.clear(); movingNow.clear(); clearMovingPrediction();
        motionExpected.clear(); motionVerification.clear(); motionMismatches = 0; motionLastIssue = "none";
        motionLastPreviewIssue = "none";
    }

    double nativeEase(double time, int style, double rate) {
        return GameToolbox::getEasedValue(static_cast<float>(time), style, static_cast<float>(rate));
    }

    // Read the already-built table: getGroup/getOptimizedGroup can allocate.
    CCArray* motionGroup(PlayLayer* layer, int group) {
        return group > 0 && static_cast<size_t>(group) < layer->m_groups.size() ? layer->m_groups[group] : nullptr;
    }

    GameObject* motionCenter(PlayLayer* layer, int group) {
        if (group < 1) return nullptr; // no centre means native spin-in-place
        auto* objects = motionGroup(layer, group);
        if (objects && objects->count() == 1) return static_cast<GameObject*>(objects->objectAtIndex(0));
        if (layer->m_parentGroupsDict)
            return static_cast<GameObject*>(layer->m_parentGroupsDict->objectForKey(group));
        return nullptr;
    }

    bool motionRelevant(GameObject* object) {
        return object && (hasType(COLLIDING_TYPES | INTERACT_TYPES | STOP_TYPES | SIZE_TYPES | GRAVITY_PORTAL_TYPES, object) ||
            speedPortalValue(object->m_objectID) > 0.f);
    }

    bool visualMotionTrigger(EffectGameObject* object) {
        if (object->m_isColorTrigger) return true;
        int id = object->m_objectID;
        bool shader = id >= 2904 && id <= 2924 && id != 2906 && id != 2908 && id != 2918;
        // Camera-only effects cannot move a world collider except through the
        // camera locks already classified as unsupported. Do not stop coverage
        // at every decoration/audio/zoom trigger in a dense modern level.
        bool camera = id == 1913 || id == 1914 || id == 1916 || id == 2015 || id == 2016 || id == 2062 || id == 2901 || id == 2925;
        bool enterVisual = (id >= 22 && id <= 34) || (id >= 55 && id <= 59) || id == 1915 || id == 3020 || id == 3021;
        bool audio = id == 1934 || id == 3602 || id == 3603 || id == 3605 || id == 3642;
        return shader || camera || enterVisual || audio || id == 1006 || id == 1007 || id == 1520 || id == 1585 ||
            id == 1612 || id == 1613 || id == 1818 || id == 1819 || id == 2903 || id == 2999 ||
            id == 3009 || id == 3010 || id == 3014 || id == 3015 || id == 3029 || id == 3030 || id == 3031 ||
            id == 3606 || id == 3608 || id == 3612 || id == 3662;
    }

    void motionCollectionLimit(char const* reason) {
        if (!motionScene.truncated) motionCollectionIssue = reason;
        motionScene.truncated = true;
    }

    void collectMovers(PlayLayer* layer, int horizon = 0) {
        using namespace moving_scene_policy;
        using MotionEvent = moving_scene_policy::Event; // do not collide with geode::Event
        if (!buf.predictMovers || !layer) { clearMovingPrediction(); return; }
        int coverage = 512;
        while (coverage < std::min(horizon, Limits::STEPS)) coverage *= 2;
        if (!motionDirty && motionTick == tickCount && motionLayer == layer && motionHorizon >= coverage &&
            motionPhase == buf.firstStep && motionStep == buf.tickLength && motionWorldAdvanced == worldAlreadyAdvanced) return;
        clearMovingPrediction();
        motionTick = tickCount; motionLayer = layer; motionHorizon = coverage;
        motionPhase = buf.firstStep; motionStep = buf.tickLength; motionWorldAdvanced = worldAlreadyAdvanced; motionDirty = false;
        auto* manager = layer->m_effectManager;
        if (!manager) { motionCollectionLimit("effect manager unavailable"); motionTimeline.reset(motionScene, {motionStep / 60.0, motionPhase, motionWorldAdvanced}); return; }
        motionScene.replaceRotation = manager->m_unk798;
        motionScene.vertical = layer->m_player1 && layer->m_player1->m_isSideways;
        auto channel = layer->m_gameState.m_currentChannel;
        if (auto it = layer->m_gameState.m_spawnChannelRelated1.find(channel); it != layer->m_gameState.m_spawnChannelRelated1.end())
            motionScene.reverse = it->second;

        struct GroupInfo {
            int id = 0;
            double moveReach = 0.0, radius = 0.0;
            std::vector<std::pair<GameObject*, double>> dependencies;
            std::vector<GameObject*> centers;
            bool unknown = false, repeatReach = false;
        };
        std::vector<GroupInfo> info;
        std::unordered_map<int, MotionIndex> groupIndices;
        std::unordered_map<GameObject*, MotionIndex> bodyIndices, eventIndices;
        std::vector<GameObject*> bodies;
        auto group = [&](int id) -> MotionIndex {
            if (id < 1 || id >= 10000) return NO_MOTION;
            if (auto it = groupIndices.find(id); it != groupIndices.end()) return it->second;
            if (info.size() >= Limits::GROUPS) { motionCollectionLimit("group snapshot capacity"); return NO_MOTION; }
            MotionIndex index = info.size(); groupIndices.emplace(id, index);
            GroupInfo g; g.id = id; info.push_back(std::move(g));
            Group model;
            if (static_cast<size_t>(id) < manager->m_unkVector438.size()) model.enabled = manager->m_unkVector438[id];
            motionScene.groups.push_back(std::move(model));
            return index;
        };
        auto body = [&](GameObject* object) -> MotionIndex {
            if (!object || object == layer->m_player1 || object == layer->m_player2) return NO_MOTION;
            if (auto it = bodyIndices.find(object); it != bodyIndices.end()) return it->second;
            if (bodies.size() >= Limits::BODIES) { motionCollectionLimit("body snapshot capacity"); return NO_MOTION; }
            Body b; b.base = motionPose(object);
            if (!b.base.finite()) { motionCollectionLimit("non-finite native body pose"); return NO_MOTION; }
            b.lastPosition = {object->m_lastPosition.x, object->m_lastPosition.y};
            // m_positionX/Y are native positions, NOT hitbox centres. Only
            // area offsets are removed by native centred transforms; GD's own
            // rect/OBB getters apply any asymmetric box offset after placement.
            b.transformOffset = {object->m_positionXOffset, object->m_positionYOffset};
            b.enabledCounter = object->m_enabledGroupsCounter; b.disabled = object->m_isGroupDisabled;
            b.temporarilyDisabled = object->m_isGroupDisabledTemp;
            b.ownRotation = object->m_canRotateFree; b.lockX = object->m_tempOffsetXRelated;
            b.uncertain = object->m_hasGroupParentsString || object->m_hasAreaParent || object->m_parentMode != 0 || object->m_isUIObject;
            if (auto it = watched.find(object); it != watched.end() && tickCount - it->second.lastTick <= 1)
                b.observed = moving_object_policy::Forecast::from(it->second);
            MotionIndex index = bodies.size(); bodies.push_back(object); bodyIndices.emplace(object, index);
            motionScene.bodies.push_back(b); return index;
        };
        auto describe = [&](Action const& a, GameObject* pivot) {
            if (a.target == NO_MOTION) return;
            if (a.follow) info[a.target].dependencies.emplace_back(pivot, std::max(std::abs(a.followMod.x), std::abs(a.followMod.y)));
            else if (a.curve.kind == CommandKind::Move) info[a.target].moveReach += a.curve.offset.length() * 2.0;
            else if (pivot) {
                info[a.target].centers.push_back(pivot);
                info[a.target].dependencies.emplace_back(pivot, 2.0);
            }
        };
        auto unknown = [&](int id) {
            auto g = group(id); if (g != NO_MOTION) info[g].unknown = true;
        };
        // Live active commands: no pointers into the vector survive collection.
        std::unordered_set<MotionIndex> liveTargets;
        for (auto const& native : manager->m_unkVector560) {
            auto target = group(native.m_targetGroupID);
            if (target == NO_MOTION) continue;
            liveTargets.insert(target);
            if (native.m_finished) continue;
            Action a; a.target = target; a.source = native.m_triggerUniqueID; a.control = native.m_controlID;
            a.paused = native.m_disabled;
            GameObject* pivot = nullptr;
            if (native.m_commandType == 2) {
                a.follow = true; a.followMod = {native.m_followXMod, native.m_followYMod};
                a.followDuration = native.m_duration; a.followElapsed = native.m_deltaTimeInFloat;
                a.curve.skipFirstStep = native.m_alreadyUpdated;
                pivot = motionCenter(layer, native.m_centerGroupID); a.pivot = body(pivot); a.centerKey = native.m_centerGroupID;
                if (!pivot || !a.followMod.finite() || !std::isfinite(a.followDuration) || a.followDuration < -1.0 ||
                    !std::isfinite(a.followElapsed) || a.followElapsed < 0.0) { info[target].unknown = true; continue; }
            }
            else {
                auto curve = moving_object_policy::snapshot(native, nativeEase);
                if (!curve) { info[target].unknown = true; continue; }
                a.curve = *curve; a.curve.time.frozen = false;
                if (!a.curve.consistent(nativeEase)) { info[target].unknown = true; continue; }
                if (a.curve.kind == CommandKind::Rotate) {
                    pivot = motionCenter(layer, native.m_centerGroupID); a.pivot = body(pivot); a.centerKey = native.m_centerGroupID;
                    if (native.m_centerGroupID > 0 && !pivot) { info[target].unknown = true; continue; }
                }
            }
            if (motionScene.actions.size() >= Limits::ACTIONS) { motionCollectionLimit("active action snapshot capacity"); break; }
            describe(a, pivot); motionScene.actions.push_back(a);
        }
        // Player/camera/dynamic/area/keyframe dependencies are not disguised as
        // exact ordinary motion merely because another supported command overlaps.
        for (auto const& a : layer->m_gameState.m_dynamicMoveActions) unknown(a.m_targetGroupID);
        for (auto const& a : layer->m_gameState.m_dynamicRotateActions) unknown(a.m_targetGroupID);
        for (auto const& a : layer->m_gameState.m_advanceFollowInstances) if (!a.m_finished) unknown(a.m_group);
        for (auto const* actions : {&layer->m_gameState.m_moveEffectInstances, &layer->m_gameState.m_rotateEffectInstances,
                &layer->m_gameState.m_scaleEffectInstances}) for (auto const& a : *actions) unknown(a.m_targetID);
        for (auto const& a : manager->m_unkVector708) {
            for (auto const& [id, node] : manager->m_unkMap618) if (node == a.m_moveNode) unknown(id);
        }

        // A bounded trigger graph. The native channel cursor and queue order are
        // preserved; pure spawn chains use private timers and never call GD.
        std::function<MotionIndex(EffectGameObject*, int)> event;
        std::function<std::vector<MotionIndex>(int, int)> spawnMembers;
        auto appendEvent = [&](MotionEvent e) -> MotionIndex {
            if (motionScene.events.size() >= Limits::EVENTS) { motionCollectionLimit("trigger graph capacity"); return NO_MOTION; }
            MotionIndex i = motionScene.events.size(); motionScene.events.push_back(std::move(e)); return i;
        };
        size_t graphLinks = 0;
        spawnMembers = [&](int id, int depth) {
            std::vector<MotionIndex> result;
            if (depth > 32) { motionCollectionLimit("spawn graph recursion depth"); return result; }
            auto* objects = motionGroup(layer, id);
            if (!objects) return result;
            for (auto* object : CCArrayExt<GameObject*>(objects)) {
                if (++graphLinks > Limits::LINKS) { motionCollectionLimit("trigger graph link capacity"); break; }
                auto* trigger = typeinfo_cast<EffectGameObject*>(object);
                if (!trigger || !trigger->m_isSpawnTriggered) continue;
                auto i = event(trigger, depth + 1); if (i != NO_MOTION) result.push_back(i);
            }
            return result;
        };
        event = [&](EffectGameObject* trigger, int depth) -> MotionIndex {
            if (!trigger) return NO_MOTION;
            if (auto it = eventIndices.find(trigger); it != eventIndices.end()) return it->second;
            if (depth > 32) { motionCollectionLimit("spawn graph recursion depth"); return NO_MOTION; }
            MotionEvent e; e.source = trigger->m_uniqueID; e.control = trigger->m_controlID;
            e.sourceBody = body(trigger); e.once = !trigger->m_isMultiTriggered;
            e.used = trigger->m_activated || trigger->m_activatedByPlayer1 || trigger->m_activatedByPlayer2;
            auto index = appendEvent(e); if (index == NO_MOTION) return index;
            eventIndices.emplace(trigger, index); // cycle guard BEFORE following a spawn graph
            auto target = group(trigger->m_targetGroupID);
            e.target = target;
            int id = trigger->m_objectID;
            if (id == 901 || id == 1346 || id == 1347) {
                e.kind = EventKind::Action;
                auto& a = e.action; a.target = target; a.source = e.source; a.control = e.control;
                a.curve.time = {trigger->m_duration, 0.0, static_cast<int>(trigger->m_easingType), trigger->m_easingRate, false, true};
                a.curve.skipFirstStep = true;
                GameObject* pivot = nullptr;
                bool supported = target != NO_MOTION && !trigger->m_isDynamicMode && !trigger->m_targetPlayer1 &&
                    !trigger->m_targetPlayer2 && !trigger->m_followCPP;
                if (id == 901) {
                    a.curve.offset = {trigger->m_moveOffset.x, trigger->m_moveOffset.y};
                    supported = supported && !trigger->m_useMoveTarget && !trigger->m_lockToPlayerX && !trigger->m_lockToPlayerY &&
                        !trigger->m_lockToCameraX && !trigger->m_lockToCameraY && trigger->m_specialTarget == 0 && a.curve.consistent(nativeEase);
                }
                else {
                    pivot = motionCenter(layer, trigger->m_centerGroupID); a.pivot = body(pivot); a.centerKey = trigger->m_centerGroupID;
                    if (id == 1347) {
                        a.follow = true; a.followMod = {trigger->m_followXMod, trigger->m_followYMod};
                        a.followDuration = trigger->m_duration;
                        supported = supported && pivot && a.followMod.finite() && std::isfinite(a.followDuration) && a.followDuration >= -1.0;
                    }
                    else {
                        a.curve.kind = CommandKind::Rotate;
                        a.curve.degrees = trigger->m_rotationDegrees + 360.f * static_cast<float>(trigger->m_times360);
                        a.curve.lockRotation = trigger->m_lockObjectRotation;
                        supported = supported && trigger->m_rotationTargetID == 0 && !trigger->m_rotateFollowP1 &&
                            !trigger->m_rotateFollowP2 && (trigger->m_centerGroupID < 1 || pivot) && a.curve.consistent(nativeEase);
                    }
                }
                if (supported) {
                    describe(a, pivot);
                    if (trigger->m_isSpawnTriggered && trigger->m_isMultiTriggered) info[target].repeatReach = true;
                }
                else {
                    e.kind = EventKind::Uncertain;
                    if (target != NO_MOTION) { e.children.push_back(target); info[target].moveReach = 1000000.0; }
                }
            }
            else if (id == 1268) {
                auto* spawn = typeinfo_cast<SpawnTriggerGameObject*>(trigger);
                if (spawn && !trigger->m_spawnOrdered && spawn->m_remapObjects.empty() && spawn->m_remapKeys.empty() &&
                    spawn->m_delayRange == 0.f && std::isfinite(spawn->m_spawnDelay) && spawn->m_spawnDelay >= 0.f) {
                    e.kind = EventKind::Spawn; e.delay = spawn->m_spawnDelay;
                    e.children = spawnMembers(trigger->m_targetGroupID, depth + 1);
                }
                else e.kind = EventKind::Barrier;
            }
            else if (id == 1049) {
                e.kind = EventKind::Toggle; e.activate = trigger->m_activateGroup;
                if (e.activate) e.children = spawnMembers(trigger->m_targetGroupID, depth + 1);
                if (target == NO_MOTION) e.kind = EventKind::Ignore;
            }
            else if (id == 1616) {
                auto* control = typeinfo_cast<TriggerControlGameObject*>(trigger);
                int mode = control ? static_cast<int>(control->m_customTriggerValue) : -1;
                if (mode >= 0 && mode <= 2) {
                    e.kind = EventKind::Control; e.operation = static_cast<Control>(mode);
                    e.byControl = trigger->m_targetControlID; e.control = trigger->m_targetGroupID;
                    if (!e.byControl) {
                        if (auto* objects = motionGroup(layer, trigger->m_targetGroupID)) {
                            for (auto* object : CCArrayExt<GameObject*>(objects)) {
                                if (++graphLinks > Limits::LINKS) { motionCollectionLimit("trigger graph link capacity"); break; }
                                e.sources.push_back(object->m_uniqueID);
                            }
                        }
                    }
                }
                else e.kind = EventKind::Barrier;
            }
            else if (visualMotionTrigger(trigger)) e.kind = EventKind::Ignore;
            else {
                // Unknown chains/physics changes cannot be called a full safe
                // horizon. Deliberately end coverage instead of firing real code.
                e.kind = EventKind::Barrier;
            }
            if (trigger->m_spawnTriggerDelay != 0.f) e.kind = EventKind::Barrier;
            if (e.kind == EventKind::Barrier && motionUnsupportedTriggers.size() < 8)
                motionUnsupportedTriggers.emplace_back(id, e.source);
            motionScene.events[index] = std::move(e); return index;
        };
        double band = 1600.0 + coverage * std::max(0.01f, motionStep) * 12.0;
        auto* p1 = layer->m_player1;
        if (auto* queue = layer->m_spawnObjects ? static_cast<CCArray*>(layer->m_spawnObjects->objectForKey(channel)) : nullptr) {
            int cursor = 0;
            if (auto it = layer->m_gameState.m_spawnChannelRelated0.find(channel); it != layer->m_gameState.m_spawnChannelRelated0.end()) cursor = it->second;
            if (cursor < 0 || static_cast<unsigned>(cursor) > queue->count()) motionCollectionLimit("invalid native trigger queue cursor");
            for (unsigned i = static_cast<unsigned>(std::max(0, cursor)); i < queue->count(); ++i) {
                if (motionScene.queue.size() >= Limits::EVENTS - 1) { motionCollectionLimit("trigger queue snapshot capacity"); break; }
                auto* trigger = typeinfo_cast<EffectGameObject*>(queue->objectAtIndex(i));
                if (!trigger) { motionCollectionLimit("unrecognized native trigger queue entry"); break; }
                Vec at{trigger->m_speedStart.x, trigger->m_speedStart.y};
                double reference = p1 ? (motionScene.vertical ? p1->getPosition().y : p1->getPosition().x) : 0.0;
                double coordinate = motionScene.vertical ? at.y : at.x;
                bool beyond = motionScene.reverse ? coordinate < reference - band : coordinate > reference + band;
                if (beyond) {
                    MotionEvent stop; stop.kind = EventKind::Barrier; auto idx = appendEvent(stop);
                    if (idx != NO_MOTION) motionScene.queue.push_back({idx, at, false});
                    break; // keep a coverage boundary, not a false empty future
                }
                auto idx = event(trigger, 0);
                if (idx == NO_MOTION) break;
                bool touch = trigger->m_isTouchTriggered && !trigger->m_activated;
                motionScene.queue.push_back({idx, at, touch, trigger->m_isTouchTriggered && trigger->m_activated});
                if (touch) break;
            }
        }
        for (auto const& native : manager->m_spawnTriggerActions) {
            if (native.m_finished) continue;
            if (motionScene.pending.size() >= Limits::PENDING) { motionCollectionLimit("pending spawn snapshot capacity"); break; }
            MotionIndex idx = NO_MOTION;
            bool children = native.m_gameObject == nullptr;
            if (native.m_spawnOrdered || !native.m_remapKeys.empty()) {
                MotionEvent stop; stop.kind = EventKind::Barrier; idx = appendEvent(stop); children = false;
            }
            else if (native.m_gameObject) idx = event(typeinfo_cast<EffectGameObject*>(native.m_gameObject), 0);
            else {
                MotionEvent spawn; spawn.kind = EventKind::Spawn; spawn.target = group(native.m_targetGroupID);
                spawn.children = spawnMembers(native.m_targetGroupID, 0); idx = appendEvent(std::move(spawn));
            }
            if (idx == NO_MOTION || !std::isfinite(native.m_duration) || !std::isfinite(native.m_deltaTime)) {
                motionCollectionLimit("missing or non-finite pending spawn"); continue;
            }
            Pending p; p.event = idx; p.remaining = native.m_duration - native.m_deltaTime;
            p.source = native.m_triggerUniqueID; p.control = native.m_controlID; p.children = children; p.paused = native.m_disabled;
            motionScene.pending.push_back(p);
        }
        // Already-registered callbacks can start motion without crossing an X
        // trigger. Trace their possible spawn targets, but do not guess the next
        // physical button, item count, game event, collision, RNG or timer outcome.
        std::unordered_set<MotionIndex> uncertainEvents;
        std::function<void(MotionIndex, int)> uncertainEvent = [&](MotionIndex index, int depth) {
            if (index == NO_MOTION || depth > 32) { motionCollectionLimit("unsupported registered trigger graph depth"); return; }
            if (!uncertainEvents.insert(index).second) return;
            auto const& e = motionScene.events[index];
            auto mark = [&](MotionIndex g) { if (g != NO_MOTION) info[g].unknown = true; };
            if (e.kind == EventKind::Action) mark(e.action.target);
            else if (e.kind == EventKind::Toggle) mark(e.target);
            else if (e.kind == EventKind::Uncertain) { for (auto g : e.children) mark(g); return; }
            else if (e.kind == EventKind::Barrier) { motionCollectionLimit("unsupported registered trigger dependency"); return; }
            else if (e.kind == EventKind::Control) {
                auto matches = [&](int source, int control) { return e.byControl ? control == e.control :
                    std::find(e.sources.begin(), e.sources.end(), source) != e.sources.end(); };
                for (auto const& a : motionScene.actions) if (matches(a.source, a.control)) mark(a.target);
                for (auto const& candidate : motionScene.events) if (candidate.kind == EventKind::Action &&
                    matches(candidate.action.source, candidate.action.control)) mark(candidate.action.target);
                for (auto const& p : motionScene.pending) if (matches(p.source, p.control)) uncertainEvent(p.event, depth + 1);
            }
            if (e.kind == EventKind::Spawn || e.kind == EventKind::Toggle)
                for (auto child : e.children) uncertainEvent(child, depth + 1);
        };
        auto registration = [&](int id, std::vector<int> const& remap, bool toggles) {
            if (id <= 0) return;
            if (!remap.empty()) { motionCollectionLimit("remapped registered trigger dependency"); return; }
            auto g = group(id); if (g == NO_MOTION) return;
            if (toggles) info[g].unknown = true;
            auto children = spawnMembers(id, 0);
            for (auto child : children) uncertainEvent(child, 0);
        };
        for (auto const& a : manager->m_unkVector1e0) if (!a.m_disabled) registration(a.m_targetGroupID, a.m_remapKeys, true);
        for (auto const& a : manager->m_unkVector230) if (!a.m_disabled) registration(a.m_targetGroupID, a.m_remapKeys, true);
        for (auto const& [id, actions] : manager->m_countTriggerActions) {
            (void)id;
            for (auto const& a : actions) if (!a.m_disabled) registration(a.m_targetGroupID, a.m_remapKeys, true);
        }
        for (auto const& [id, timer] : manager->m_timerItemMap) {
            (void)id;
            if (timer.m_active && !timer.m_disabled) registration(timer.m_targetGroupID, timer.m_remapKeys, false);
        }
        for (auto const& [key, actions] : layer->m_gameState.m_gameEventTriggers) {
            (void)key;
            for (auto const& a : actions) if (!a.m_inactive) registration(a.m_targetID, a.m_remapKeys, false);
        }
        for (auto const* channels : {&layer->m_gameState.m_enterEffectInstanceVectors, &layer->m_gameState.m_exitEffectInstanceVectors}) {
            for (auto const& [id, instances] : *channels) {
                (void)id;
                for (auto const& a : instances) unknown(a.m_targetID);
            }
        }
        // First identify dependency memberships, including decorative pivots and
        // trigger sources, without allocating a mover for every decorative object.
        std::vector<std::vector<MotionIndex>> memberships(bodies.size());
        std::vector<std::vector<GameObject*>> groupObjects(info.size());
        size_t membershipWork = 0;
        for (MotionIndex g = 0; g < info.size(); ++g) {
            auto* objects = motionGroup(layer, info[g].id);
            if (!objects) continue;
            for (auto* object : CCArrayExt<GameObject*>(objects)) {
                if (++membershipWork > Limits::LINKS) { motionCollectionLimit("group membership snapshot capacity"); break; }
                if (!object) continue;
                groupObjects[g].push_back(object);
                if (auto it = bodyIndices.find(object); it != bodyIndices.end()) memberships[it->second].push_back(g);
                if (motionRelevant(object)) for (auto* pivot : info[g].centers) {
                    info[g].radius = std::max(info[g].radius, 2.0 * std::hypot(object->m_positionX - pivot->m_positionX,
                        object->m_positionY - pivot->m_positionY));
                }
            }
            // An unsupported registration lowers coverage, but is NOT a
            // membership-work overflow. Continue collecting independent groups
            // so the ordinary preview does not lose all later known movers.
            if (membershipWork > Limits::LINKS) break;
        }
        // Conservative incoming reach, including dependencies. Cycles/unbounded
        // unsupported effects expand coverage instead of silently culling them.
        std::vector<double> reaches(info.size(), -1.0);
        std::vector<bool> visiting(info.size(), false);
        std::function<double(MotionIndex, int)> reach = [&](MotionIndex g, int depth) -> double {
            if (depth > 32 || visiting[g] || info[g].unknown) return std::numeric_limits<double>::infinity();
            if (reaches[g] >= 0.0) return reaches[g];
            visiting[g] = true;
            double value = info[g].moveReach + info[g].radius;
            for (auto const& [pivot, mod] : info[g].dependencies) {
                auto it = bodyIndices.find(pivot); if (it == bodyIndices.end()) continue;
                if (mod > 0.0) for (auto parent : memberships[it->second]) value += mod * reach(parent, depth + 1);
            }
            // Different rotation centres, or repeated spawn activation, can
            // accumulate travel outside a single static orbit. Collection must
            // include their whole collision group, not guess a small circle.
            if (info[g].centers.size() > 1 || info[g].repeatReach) value = std::numeric_limits<double>::infinity();
            visiting[g] = false; return reaches[g] = value;
        };
        auto nearby = [&](GameObject* object, double extra) {
            if (!motionRelevant(object) || object == layer->m_player1 || object == layer->m_player2) return false;
            double x = object->m_positionX;
            return !p1 || std::abs(x - p1->getPosition().x) <= band + extra ||
                (layer->m_gameState.m_isDualMode && layer->m_player2 && std::abs(x - layer->m_player2->getPosition().x) <= band + extra);
        };
        std::unordered_set<GameObject*> affected, explained;
        std::unordered_map<GameObject*, double> incomingReach;
        std::vector<GameObject*> incomingOrder;
        for (MotionIndex g = 0; g < info.size(); ++g) {
            double distance = reach(g, 0);
            for (auto* object : groupObjects[g]) if (motionRelevant(object)) {
                auto [it, added] = incomingReach.try_emplace(object, 0.0);
                if (added) incomingOrder.push_back(object);
                it->second += distance;
            }
        }
        // Select bodies from the SUM of overlapping groups first; only then
        // assign every membership in native order. Otherwise a far object first
        // discovered through a later group silently loses an earlier transform.
        for (auto* object : incomingOrder) if (nearby(object, incomingReach.at(object))) body(object);
        for (MotionIndex g = 0; g < info.size(); ++g) {
            for (auto* object : groupObjects[g]) {
                auto it = bodyIndices.find(object); if (it == bodyIndices.end()) continue;
                auto index = it->second;
                motionScene.groups[g].members.push_back(index);
                motionScene.bodies[index].uncertain = motionScene.bodies[index].uncertain || info[g].unknown;
                affected.insert(object);
                if (liveTargets.contains(g)) explained.insert(object);
            }
        }
        for (auto* object : movingNow) if (nearby(object, 0.0) && !affected.contains(object)) {
            auto index = body(object);
            if (index != NO_MOTION) { motionScene.bodies[index].uncertain = true; affected.insert(object); }
        }
        for (auto* object : bodies) {
            if (explained.contains(object)) continue;
            auto it = watched.find(object);
            if (it != watched.end() && it->second.moving() && tickCount - it->second.lastTick <= 1)
                motionScene.bodies[bodyIndices.at(object)].uncertain = true;
        }
        // Native move-node registration order matters for float rounding on
        // overlapping groups. New groups follow in first-registration order.
        std::unordered_map<CCMoveCNode*, int> nodeGroups;
        for (auto const& [id, node] : manager->m_unkMap618) nodeGroups.emplace(node, id);
        std::unordered_set<MotionIndex> ordered;
        for (auto* node : manager->m_unkVector6c0) {
            auto n = nodeGroups.find(node); if (n == nodeGroups.end()) continue;
            auto g = groupIndices.find(n->second);
            if (g != groupIndices.end() && ordered.insert(g->second).second) motionScene.moveOrder.push_back(g->second);
        }
        for (MotionIndex i = 0; i < info.size(); ++i) if (ordered.insert(i).second) motionScene.moveOrder.push_back(i);
        for (auto* object : bodies) {
            if (!motionRelevant(object)) continue;
            if (movers.size() >= WATCH_LIMIT) { motionCollectionLimit("collision mover snapshot capacity"); break; }
            // Materialize the REAL rect/OBB caches once. Every speculative write
            // after this snapshot (including oriented bounds) is restored.
            auto rect = object->getObjectRect();
            object->getOuterObjectRect();
            watchObject(object, false);
            moverIndices.emplace(object, movers.size());
            movers.push_back({object, moving_object_state::Geometry<GameObject>(*object), rect, bodyIndices.at(object)});
        }
        // Verify the next full real world step where its phase is known. This is
        // a separate scalar probe; it cannot change a ghost candidate or the live
        // scene. Unexpected real triggers/ordering discrepancies lower confidence.
        if (worldAlreadyAdvanced) {
            Engine probe; probe.reset(motionScene); probe.step(motionStep / 60.0, nativeEase);
            if (!probe.barrier) for (MotionIndex i = 0; i < bodies.size(); ++i) {
                if (probe.bodies[i].certain) motionExpected.insert_or_assign(bodies[i], MotionExpected{probe.bodies[i].pose, tickCount, motionStep});
            }
        }
        for (MotionIndex i = 0; i < bodies.size(); ++i) {
            auto it = motionVerification.find(bodies[i]);
            if (it != motionVerification.end() && it->second.suspect(tickCount)) motionScene.bodies[i].uncertain = true;
        }
        motionTimeline.reset(motionScene, {motionStep / 60.0, motionPhase, motionWorldAdvanced});
    }

    moving_scene_policy::Bounds motionBounds(CCRect const& r, double padding = 0.0) {
        return {r.getMinX() - padding, r.getMinY() - padding, r.getMaxX() + padding, r.getMaxY() + padding};
    }

    void noteMotionPreviewLimit(char const* reason) {
        motionForecast.limit(reason); motionLastPreviewIssue = motionForecast.reason;
    }

    char const* motionEstimateNote() {
        return motionForecast.ordinary && motionForecast.limited ? " (motion estimate; unverified)" : "";
    }

    bool moverChangesPosition(Mover const& mover) {
        // Read the timeline actually being placed, never a stale strict frame
        // when the ordinary preview is active. Observed-only fallback has no
        // timeline; compare its borrowed native position with previous position.
        if (!motionPreviewActive || motionPreviewScene) {
            if (auto const* frame = (motionPreviewActive ? motionPreviewTimeline : motionTimeline).current();
                frame && !frame->barrier)
                return frame->bodies[mover.body].pose.position != frame->bodies[mover.body].previous;
        }
        return moving_object_policy::Vec{mover.object->m_positionX, mover.object->m_positionY} !=
            moving_object_policy::Vec{mover.object->m_lastPosition.x, mover.object->m_lastPosition.y};
    }

    moving_scene_policy::Timeline& currentMotionTimeline() {
        return motionPreviewActive ? motionPreviewTimeline : motionTimeline;
    }

    void unmodeledMotionEffect(char const* reason) {
        if (!buf.simulating || !buf.predictMovers) return;
        if (motionPreviewActive) noteMotionPreviewLimit(reason);
        else { motionRunUncertain = true; motionLastIssue = reason; }
    }

    void beginMovers(bool ordinary = false) {
        motionRunUncertain = false; motionLastIssue = "none";
        motionPreviewActive = ordinary && buf.predictMovers;
        if (!buf.predictMovers) return;
        if (motionPreviewActive) {
            if (!motionPreviewPrepared) {
                motionPreviewScene = moving_scene_policy::inputPreview(motionScene);
                if (motionPreviewScene)
                    motionPreviewTimeline.reset(*motionPreviewScene, {motionStep / 60.0, motionPhase, motionWorldAdvanced});
                if (!motionPreviewScene) motionPreviewSceneIssue = "incomplete scene; observed-motion preview only";
                else if (motionScene.truncated) motionPreviewSceneIssue = motionCollectionIssue;
                else {
                    for (auto const& e : motionScene.events) if (e.kind == moving_scene_policy::EventKind::Barrier)
                        motionPreviewSceneIssue = "unsupported future trigger (omitted from preview)";
                    for (auto const& q : motionScene.queue) if (q.touchBarrier)
                        motionPreviewSceneIssue = "touch-trigger future not known";
                    for (auto const& b : motionScene.bodies) if (b.uncertain)
                        motionPreviewSceneIssue = "unsupported or mismatched motion (observed preview)";
                }
                motionPreviewPrepared = true;
            }
            if (motionPreviewSceneIssue) noteMotionPreviewLimit(motionPreviewSceneIssue);
        }
        if (!motionPreviewActive || motionPreviewScene) currentMotionTimeline().begin();
    }

    void placeMovers(int step) {
        if (step == 0) {
            for (auto const& mover : movers) mover.geometry.restore(*mover.object);
            return;
        }
        moving_scene_policy::Frame const* frame = nullptr;
        if (!motionPreviewActive || motionPreviewScene) {
            frame = &currentMotionTimeline().next(nativeEase);
            if (frame->barrier || frame->bodies.size() != motionScene.bodies.size()) {
                motionRunUncertain = true; motionLastIssue = motionScene.truncated ? motionCollectionIssue : "motion engine / storage coverage limit"; return;
            }
        }
        moving_object_policy::StepTiming timing{motionStep / 60.0, motionPhase, motionWorldAdvanced};
        std::vector<moving_scene_policy::Bounds> boxes; boxes.reserve(movers.size());
        for (auto const& mover : movers) {
            moving_scene_policy::State observed;
            if (!frame) {
                auto const& b = motionScene.bodies[mover.body];
                auto seconds = timing.secondsAt(step);
                observed = {b.observed.at(b.base, seconds), seconds <= 0.0 ? b.lastPosition :
                    b.observed.at(b.base, timing.secondsAt(step - 1)).position, b.enabledCounter, b.disabled, false};
            }
            auto const& state = frame ? frame->bodies[mover.body] : observed;
            mover.geometry.place(*mover.object, state.pose, state.previous, state.disabled, state.enabledCounter);
            auto bounds = motionBounds(mover.object->getObjectRect());
            if (!state.certain) {
                if (motionPreviewActive) {
                    noteMotionPreviewLimit("unsupported or mismatched motion (observed preview)");
                    bounds = motionBounds(mover.object->getObjectRect(), 8.0 + std::min(80.0, step * motionStep * 4.0));
                }
                else {
                    // A finite guessed pose is NOT a bound for a strict safety
                    // proof. Only ordinary physical-edge previews may use it.
                    constexpr double extent = std::numeric_limits<double>::max();
                    bounds = {-extent, -extent, extent, extent};
                }
            }
            boxes.push_back(bounds);
        }
        moverSpatial.reset(std::move(boxes));
    }

    void moversAfterCollisions(PlayerObject* player1) {
        if (buf.predictMovers && player1) {
            if (motionPreviewActive && !motionPreviewScene) return;
            auto& timeline = currentMotionTimeline();
            auto p = player1->getPosition(); timeline.afterCollisions({p.x, p.y}, nativeEase);
            if (!timeline.coveredAfterCollisions()) {
                motionRunUncertain = true; motionLastIssue = "unsupported future trigger / coverage boundary";
            }
        }
    }

    void queryMovers(CCRect const& rect) {
        nearbyMovers.clear();
        moverSpatial.query(motionBounds(rect), [&](size_t i) { nearbyMovers.push_back(i); });
        // Keep supplementary entries stable; unordered buckets must not decide
        // overlapping-platform priority. Native source entries keep their order.
        std::sort(nearbyMovers.begin(), nearbyMovers.end(), [](size_t a, size_t b) {
            int ua = movers[a].object->m_uniqueID, ub = movers[b].object->m_uniqueID;
            return ua != ub ? ua < ub : a < b;
        });
    }

    CCRect moverQuery(PlayerObject* player, float dt) {
        auto rect = player->getObjectRect();
        float px = std::max(6.f, std::abs(player->m_playerSpeed * dt * 6.f));
        float py = std::max(6.f, static_cast<float>(std::abs(player->m_yVelocity * dt)) + 4.f);
        rect.origin.x -= px; rect.origin.y -= py;
        rect.size.width += px * 2.f; rect.size.height += py * 2.f;
        return rect;
    }

    void checkMovingCoverage(PlayerObject* player, float dt) {
        if (!buf.predictMovers || movers.empty() || !player) return;
        auto query = moverQuery(player, dt); queryMovers(query);
        moving_object_policy::StepTiming timing{motionStep / 60.0, motionPhase, motionWorldAdvanced};
        if (timing.secondsAt(buf.simTick + 1) <= 0.0) return; // current real world pose is still known
        // Unknown objects must block an automatic/literal safety certificate,
        // not all ordinary user-input timing searches across the entire level.
        if (motionPreviewActive) return;
        auto const* frame = motionTimeline.current();
        if (!frame || frame->barrier) {
            motionRunUncertain = true; motionLastIssue = "motion frame missing / coverage boundary"; return;
        }
        for (auto i : nearbyMovers) {
            auto const& mover = movers[i]; auto* object = mover.object;
            if (frame->bodies[mover.body].certain || object->m_isNoTouch ||
                buf.simDisabled.contains(object) || buf.harmless.contains(object)) continue;
            if (buf.haveRealRect && buf.simTick <= 1 && hasType(HAZARD_TYPES, object) &&
                (mover.originalRect.intersectsRect(buf.coreRect1) || mover.originalRect.intersectsRect(buf.coreRect2))) continue;
            motionRunUncertain = true; motionLastIssue = "unmodeled or mismatched motion near ghost";
        }
    }

    CCRect movingRectAfter(GameObject* object, double seconds) {
        auto rect = object->getObjectRect();
        if (!buf.predictMovers || buf.simulating || !std::isfinite(seconds) || seconds <= 0.0) return rect;
        collectMovers(GameManager::get()->m_playLayer);
        auto it = moverIndices.find(object); if (it == moverIndices.end()) return rect;
        auto const& mover = movers[it->second];
        moving_scene_policy::Engine contact; contact.reset(motionScene);
        // This guard only asks about the next delivery boundary. It must not fire
        // even private future triggers based on an invented future player route.
        double dt = motionWorldAdvanced ? 0.0 : std::min(seconds, motionStep / 60.0);
        contact.step(dt, nativeEase);
        if (contact.barrier || !contact.bodies[mover.body].certain) return rect;
        auto const& state = contact.bodies[mover.body];
        mover.geometry.place(*object, state.pose, state.previous, state.disabled, state.enabledCounter);
        auto predicted = object->getObjectRect();
        mover.geometry.restore(*object);
        return predicted; // native rotated/resized bounds, not just a shifted original rect
    }

    // v2.4 drift check: the ghost run for the input you actually made is recorded, then
    // compared tick by tick with where the real player goes, until your next input.
    void finishDrift(char const* why) {
        if (!drift.active) {
            return;
        }
        drift.active = false;
        if (drift.compared >= 8) {
            say("drift {:.1f}u max at t{} over {}t{}", drift.maxErr, drift.maxAt, drift.compared, why);
        }
    }

    void driftStep(PlayerObject* real) {
        if (!drift.active) {
            return;
        }
        if (drift.index >= 0) {
            if (drift.index >= static_cast<int>(drift.path.size())) {
                finishDrift("");
                return;
            }
            float err = ccpDistance(real->getPosition(), drift.path[drift.index]);
            if (err > drift.maxErr) {
                drift.maxErr = err;
                drift.maxAt = drift.index;
            }
            ++drift.compared;
        }
        ++drift.index;
    }

    double replayFrame(PlayLayer* layer) {
        return replay_guide_policy::frame(layer->m_gameState.m_currentProgress, replayGuide.clockMode);
    }

    bool hasGuidedQueue() {
        return !buf.queue.empty() && buf.queue.front().guideFrame >= 0.0;
    }

    void stopReplayGuide(PlayLayer* layer, std::string reason, bool log, bool synchronize) {
        bool wasRunning = replayGuide.cursor.running;
        bool queued = hasGuidedQueue();
        replayGuide.cursor.suspend(std::move(reason));
        if (queued) {
            resetPending();
            // Cancel only events the player actually supplied. Never replay the
            // macro's missed edges, or leave an old guided release waiting.
            if (synchronize && layer && layer->m_player1 && !layer->m_player1->m_isDead && buf.appliedInput != buf.realInput)
                sendButton(layer, buf.realInput);
        }
        if (log && wasRunning) say("GDR2 guide paused: {}", replayGuide.cursor.reason);
    }

    void resetReplayGuideAttempt(PlayLayer* layer) {
        replayGuide.clock.reset();
        if (!replayGuide.enabled || !replayGuide.replay || !layer || !layer->m_player1) return;
        if (layer->m_startPosObject) {
            replayGuide.cursor.suspend("Start position has no verified replay clock; use a run from zero");
            return;
        }
        auto const& inputs = replayGuide.replay->inputs;
        replayGuide.cursor.reset(inputs, replayFrame(layer), replayGuide.offset, buf.appliedInput, replayGuide.checkpointRestore);
        // A startpos utility that resets progress to zero but teleports level time
        // must not attach the first recorded click to a completely different spot.
        if (!replayGuide.checkpointRestore && layer->m_gameState.m_levelTime > 0.1 && layer->m_gameState.m_currentProgress < 4)
            replayGuide.cursor.suspend("Unverified start clock; restart from zero");
    }

    bool replayGuideContext(PlayLayer* layer) {
        if (!layer || !layer->m_player1 || !replayGuide.enabled || !replayGuide.replay || !buf.enabled || buf.temporaryBypass ||
            (buf.practiceOnly && !layer->m_isPracticeMode) || layer->m_isPlatformer || !layer->m_level || layer->m_level->m_twoPlayerMode)
            return false;
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        return buf.shipBuffer || !(layer->m_player1->m_isShip || (dual && layer->m_player2->m_isShip));
    }

    void observeReplayGuide(PlayLayer* layer) {
        if (!layer || !replayGuide.enabled || !replayGuide.replay || !replayGuide.cursor.running) return;
        if (!replayGuideContext(layer)) {
            // Transient override transitions are silent, including in the guide.
            std::string reason = buf.temporaryBypass ? "Restart to re-arm" : !buf.enabled ? "F6 stage is off; enable it and restart" :
                buf.practiceOnly && !layer->m_isPracticeMode ? "Practice-only restriction; restart in an allowed mode" :
                "Buffering is disabled for this mode; restart to re-arm";
            stopReplayGuide(layer, std::move(reason), !buf.temporaryBypass);
            return;
        }
        if (!replayGuide.clock.observe(layer->m_gameState.m_currentProgress, layer->m_gameState.m_levelTime)) {
            stopReplayGuide(layer, "Replay clock moved backwards without a native restore");
            return;
        }
        if (replayGuide.clock.ready && !replay_guide_policy::ratesMatch(replayGuide.replay->tps, replayGuide.clock.tps)) {
            stopReplayGuide(layer, fmt::format("TPS mismatch: replay {:g}, game {:.1f}", replayGuide.replay->tps, replayGuide.clock.tps));
            return;
        }
        if (replayGuide.cursor.next >= replayGuide.replay->inputs.size() && !hasGuidedQueue()) {
            stopReplayGuide(layer, "End of recorded inputs", false);
            return;
        }
        auto unit = replay_guide_policy::unitsPerStep(replayGuide.clockMode);
        if (replayGuide.cursor.expired(replayGuide.replay->inputs, replayFrame(layer), replayGuide.offset, unit))
            stopReplayGuide(layer, "A recorded input was missed; no catch-up inputs will be played");
    }

    // v2.13 level memory. Each level is cut into half-block slices along x. Every buffer
    // decision is remembered at the slice where it was made, and ~0.4 s later it is
    // scored: still alive = it worked, died = it didn't. Over your runs this learns, per
    // spot, which delays work there and where you keep dying. Past failures are
    // diagnostics only: a different startpos can reach this X in a different state. Stored per
    // level in the mod's save folder, so it carries over between sessions.
    constexpr float SLICE = 15.f;          // half a block
    constexpr int OUTCOME_TICKS = 90;      // alive this long after a decision = it worked

    using Spot = level_memory_policy::Spot;

    std::unordered_map<int, Spot> memory;
    std::string memoryKey;
    bool memoryDirty = false;
    int memoryUpdates = 0;

    struct PendingOutcome {
        bool active = false;
        int slice = 0;
        int tick = 0;
        int delay = 0;
    } pending;

    int sliceOf(PlayerObject* p) {
        return static_cast<int>(std::floor(p->getPosition().x / SLICE));
    }

    // A spot plus its two neighbours: the same gap is never hit at exactly the same x.
    Spot spotAround(int slice) {
        return level_memory_policy::around(memory, slice);
    }

    std::filesystem::path memoryFile() {
        // v2.37: slices keyed by the real position. v2.75: _v3, a fresh start after the
        // prediction fixes of v2.61-v2.74 (old files learned from the buggy versions)
        return saveDirectory() / "memory" / (memoryKey + "_v3.txt");
    }

    size_t memorySpots() {
        return memory.size();
    }

    void saveMemory() {
        if (!memoryDirty || memoryKey.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(memoryFile().parent_path(), ec);
        std::ofstream out(memoryFile(), std::ios::trunc);
        for (auto const& [slice, spot] : memory) {
            out << slice << ' ' << spot.ok << ' ' << spot.bad << ' ' << spot.deaths << ' ' << spot.delaySum << '\n';
        }
        memoryDirty = false;
    }

    void loadMemory(GJGameLevel* level) {
        memory.clear();
        memoryDirty = false;
        memoryUpdates = 0;
        pending.active = false;
        memoryKey.clear();
        if (!level) {
            return;
        }
        int id = level->m_levelID.value();
        if (id > 0) {
            memoryKey = fmt::format("level_{}", id);
        }
        else {
            std::string name = level->m_levelName;
            for (auto& c : name) {
                if (!std::isalnum(static_cast<unsigned char>(c))) {
                    c = '_';
                }
            }
            memoryKey = "local_" + name;
        }
        std::ifstream in(memoryFile());
        int slice;
        Spot spot;
        while (in >> slice >> spot.ok >> spot.bad >> spot.deaths >> spot.delaySum) {
            memory[slice] = spot;
        }
        // v2.75: memory fades. Opened again more than 12 hours later, everything learned counts
        // a quarter less (the average delay at a spot stays the same), so old mistakes and
        // old death spots don't stick forever.
        std::error_code ec;
        auto written = std::filesystem::last_write_time(memoryFile(), ec);
        if (!ec && std::filesystem::file_time_type::clock::now() - written > std::chrono::hours(12)) {
            for (auto it = memory.begin(); it != memory.end();) {
                auto& s = it->second;
                uint32_t ok = s.ok * 3 / 4;
                s.delaySum = s.ok > 0 ? static_cast<uint32_t>(static_cast<uint64_t>(s.delaySum) * ok / s.ok) : 0;
                s.ok = ok;
                s.bad = s.bad * 3 / 4;
                s.deaths = s.deaths * 3 / 4;
                it = (s.ok | s.bad | s.deaths) == 0 ? memory.erase(it) : std::next(it);
            }
            memoryDirty = true;
            saveMemory();
        }
        if (!memory.empty()) {
            say("memory: {} spots learned on this level", memory.size());
        }
    }

    void memoryChanged() {
        memoryDirty = true;
        if (++memoryUpdates % 10 == 0) {
            saveMemory();
        }
    }

    void creditPending() {
        if (!pending.active) {
            return;
        }
        pending.active = false;
        if (pending.delay > 0) {
            auto& spot = memory[pending.slice];
            ++spot.ok;
            spot.delaySum += static_cast<uint32_t>(std::lround(pending.delay / stepScale()));  // stored at 240/s
            memoryChanged();
        }
    }

    // Called for every decision: remembers it until it can be scored.
    void memoryNote(PlayerObject* p1, int delay) {
        if (!buf.learn || memoryKey.empty()) {
            return;
        }
        // A decision that lived long enough before the next one counts as having worked.
        if (pending.active && tickCount - pending.tick >= st(30)) {
            creditPending();
        }
        pending = { true, sliceOf(p1), tickCount, delay };
    }

    void memoryTick() {
        if (pending.active && tickCount - pending.tick >= st(OUTCOME_TICKS)) {
            creditPending();
        }
    }

    void memoryDeath() {
        if (!pending.active) {
            return;
        }
        pending.active = false;
        auto& spot = memory[pending.slice];
        ++spot.deaths;
        if (pending.delay > 0) {
            ++spot.bad;
        }
        // Failures remain useful diagnostics, but never blacklist this X. A
        // different startpos/checkpoint can reach it in an entirely different state.
        memoryChanged();
    }

    // Successful delays are hints only; current ghost physics always revalidates them.
    int memoryDelay(int slice) {
        return st(level_memory_policy::delayHint(spotAround(slice), buf.learn));
    }

    bool memoryRisky(int slice) {
        auto spot = spotAround(slice);
        return spot.deaths >= 3;
    }

    void snapshotObject(GameObject* object) {
        if (!object || buf.simUsed.contains(object)) {
            return;
        }
        buf.simUsed.insert(object);
        ObjSnapshot s { object, object->m_isActivated, nullptr, false, false, false, nullptr, false, 0.f, 0.f, 0.f, 0.f, 0 };
        if (auto* effect = typeinfo_cast<EffectGameObject*>(object)) {
            s.effect = effect;
            s.activated = effect->m_activated;
            s.byP1 = effect->m_activatedByPlayer1;
            s.byP2 = effect->m_activatedByPlayer2;
        }
        if (auto* ring = typeinfo_cast<RingObject*>(object)) {
            s.ring = ring;
            s.claimTouch = ring->m_claimTouch;
            s.scaleX = ring->getScaleX();
            s.scaleY = ring->getScaleY();
            s.rScaleX = ring->getRScaleX();
            s.rScaleY = ring->getRScaleY();
            s.opacity = ring->getOpacity();
        }
        buf.snapshots.push_back(s);
    }

    void restoreObjects() {
        for (auto const& s : buf.snapshots) {
            if (s.ring) {
                // v2.85: a predicted dash left the real dash orb claimed and its ring grown to
                // the "being dashing" size for good - that is the huge ring around dash orbs.
                // The ghost's activation is only a guess, so put every bit of it back.
                s.ring->m_claimTouch = s.claimTouch;
                if (std::abs(s.scaleX - s.scaleY) < 1e-4f) {
                    s.ring->setScale(s.scaleX);
                }
                else {
                    s.ring->setScaleX(s.scaleX);
                    s.ring->setScaleY(s.scaleY);
                }
                if (std::abs(s.rScaleX - s.rScaleY) < 1e-4f) {
                    s.ring->setRScale(s.rScaleX);
                }
                else {
                    s.ring->setRScaleX(s.rScaleX);
                    s.ring->setRScaleY(s.rScaleY);
                }
                s.ring->setOpacity(s.opacity);
            }
            s.object->m_isActivated = s.isActivated;
            if (s.effect) {
                s.effect->m_activated = s.activated;
                s.effect->m_activatedByPlayer1 = s.byP1;
                s.effect->m_activatedByPlayer2 = s.byP2;
            }
        }
        buf.snapshots.clear();
        buf.simUsed.clear();
        buf.gravityPortals.clear();
        buf.orbsUsed.clear();
        buf.simDisabled.clear();
    }

    // v2.91: the middle 40% of a hitbox. "A hazard you are touching right now can't kill the
    // ghost" (v2.31) used the full object rect, and GD's spike / hazard rects are noticeably
    // bigger than the boxes that actually kill you - so in tight sections almost every spike the
    // player was merely close to got ignored for a whole prediction and the run read safe. Only a
    // hazard that reaches the middle of the player counts now (a spike sitting on you still does).
    CCRect coreOf(CCRect const& r) {
        float w = r.size.width * 0.4f;
        float h = r.size.height * 0.4f;
        return CCRect(r.getMinX() + (r.size.width - w) * 0.5f, r.getMinY() + (r.size.height - h) * 0.5f, w, h);
    }

    void advanceGhost(PlayerObject* ghost, float dt) {
        ghost->update(dt);
        ghost->updateRotation(dt);
    }

    void checkGhost(PlayLayer* layer, PlayerObject* ghost, float dt) {
        ghost->m_collisionLogTop->removeAllObjects();
        ghost->m_collisionLogBottom->removeAllObjects();
        ghost->m_collisionLogLeft->removeAllObjects();
        ghost->m_collisionLogRight->removeAllObjects();
        checkedMovers.clear(); // moved colliders may be reached through several section lists
        layer->checkCollisions(ghost, dt, false);
    }

    bool isFlying(PlayerObject* player) {
        return player->m_isDart || player->m_isBird || player->m_isSwing || player->m_isShip;
    }

    // Orb auto-clicks last one ghost update, then let go (unless the test itself is holding).
    void releaseAutoClicks() {
        if (buf.auto1) {
            if (!buf.held1 && buf.ghost1) {
                player_input_state::applyGhostJump(*buf.ghost1, false, PlayerButton::Jump);
            }
            buf.auto1 = false;
        }
        if (buf.auto2) {
            if (!buf.held2 && buf.ghost2) {
                player_input_state::applyGhostJump(*buf.ghost2, false, PlayerButton::Jump);
            }
            buf.auto2 = false;
        }
    }

    RingObject* firstContactOrb(PlayerObject* player) {
        if (!player || player->m_controlsDisabled || !player->m_touchingRings) {
            return nullptr;
        }
        for (auto* ring : CCArrayExt<RingObject*>(player->m_touchingRings)) {
            if (ring) {
                return ring;
            }
        }
        return nullptr;
    }

    enum class SimEnd { Ok, StopSearch };

    // Some callers require actual simulated clearance rather than treating an
    // unsupported mode/teleport portal as proof of safety.
    struct PortalSafetyGuard {
        bool previous = buf.rejectPortalSafety;
        PortalSafetyGuard() { buf.rejectPortalSafety = true; }
        ~PortalSafetyGuard() { buf.rejectPortalSafety = previous; }
    };

    // Returns ticks survived after the input (horizon = fully safe).
    // releaseAfter: ticks after the input at which the ghost does the opposite (-1 = never).
    // stopAt: stop as soon as this many ticks were survived (the caller already knows
    // that's good enough), instead of always running the full horizon.
    int simulate(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter,
        int stopAt, SimEnd* end) {
        *end = SimEnd::Ok;
        if (!buf.ghost1) {
            // v2.92: a missing ghost used to count as "survives the whole look-ahead", so every
            // click read safe and nothing was ever saved. Never claim a prediction we didn't run.
            if (!buf.ghostMissingLogged) {
                buf.ghostMissingLogged = true;
                say("prediction ghost is missing - predictions are off (leave and re-enter the level)");
            }
            return 0;
        }
        buf.simulating = true;
        buf.ghostDied = false;
        buf.ghostHitPortal = false;
        buf.waveGravityChanged = false;
        buf.secondInputFired = false;
        buf.firstOrbTick = -1;
        buf.firstOrb = nullptr;
        buf.usedOrb = nullptr;
        buf.orbUsedTick = -1;
        buf.lastOrbTick = -1;
        buf.lastFirstOrbTick = -1;
        buf.runYRange = 0.f;

        auto guidedRun = guidePrediction; // each candidate starts at the SAME future input
        auto manualRun = manualRoutePrediction;
        bool literalInput = guidedRun.has_value() || manualRun.has_value() ||
            (buf.manualRoute && manual_route_policy::tapModes(p1, p2, dual));
        struct LiteralInputGuard {
            bool orb = buf.orbClick;
            int retap = buf.retapAt;
            explicit LiteralInputGuard(bool literal) {
                if (literal) { buf.orbClick = false; buf.retapAt = -1; }
            }
            ~LiteralInputGuard() { buf.orbClick = orb; buf.retapAt = retap; }
        } literalInputGuard(literalInput);
        if (literalInput) releaseAfter = -1; // includes manual-route path views, not a guessed tap length

        // Initialize motion coverage BEFORE priming any ghost inputs. In wave
        // mode the pre-delay held state can itself invoke a player side effect;
        // resetting coverage afterwards used to erase that uncertainty.
        int total = delay + horizon;
        auto motionDeadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double, std::milli>(std::max(0.0, buf.budgetMs)));
        bool motionAborted = false;
        collectMovers(layer, total);
        bool ordinaryMotion = motionForecast.ordinary && !literalInput;
        beginMovers(ordinaryMotion);
        if (ordinaryMotion) motionDeadline = std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(std::max(0.0, buf.budgetMs)));

        bool second = dual && buf.ghost2 && p2;
        buf.haveRealRect = buf.ignoreTouching;
        buf.harmless.clear();
        if (buf.haveRealRect) {
            buf.realRect1 = p1->getObjectRect();
            buf.realRect2 = second ? p2->getObjectRect() : buf.realRect1;
            buf.coreRect1 = coreOf(buf.realRect1);
            buf.coreRect2 = coreOf(buf.realRect2);
        }
        copyState(buf.ghost1, p1);
        if (second) {
            copyState(buf.ghost2, p2);
        }
        // GD can restore a held jump without passing through handleButton (practice
        // checkpoints / startpos mods). Each player's actual state is authoritative.
        buf.held1 = player_input_state::jumpHeld(p1);
        buf.held2 = second && player_input_state::jumpHeld(p2);
        buf.auto1 = buf.auto2 = false;
        buf.autoAt1 = buf.autoAt2 = -1;
        // Current contacts exist BEFORE tick zero. The no-press ghost can die
        // before its next collision check, but that must not hide an orb a real
        // click can activate right now.
        auto* currentOrb = firstContactOrb(buf.ghost1);
        if (!currentOrb && second) currentOrb = firstContactOrb(buf.ghost2);
        if (currentOrb) {
            buf.firstOrb = currentOrb;
            buf.firstOrbTick = buf.lastFirstOrbTick = buf.lastOrbTick = 0;
            buf.touchedOrb = true;
        }

        // v2.84 ship straight-fly: remember how wide this run's vertical band gets.
        // A recoverable ship path that swings through a huge band is not "straight".
        bool shipRun = p1->m_isShip || (second && p2->m_isShip);
        float shipMin1 = buf.ghost1->getPosition().y;
        float shipMax1 = shipMin1;
        float shipMin2 = second ? buf.ghost2->getPosition().y : 0.f;
        float shipMax2 = shipMin2;

        // v4.6 wave: before a delayed input fires, the ghost is in the opposite state
        // (holding before a delayed release, released before a delayed press).
        bool waveRun = p1->m_isDart || (second && p2->m_isDart);
        bool upside1 = buf.ghost1->m_isUpsideDown;
        bool upside2 = second && buf.ghost2->m_isUpsideDown;
        if (buf.waveV46 && waveRun && delay > 0 && !buf.skipPress && !literalInput) {
            pressGhost(buf.ghost1, !down);
            if (second) {
                pressGhost(buf.ghost2, !down);
            }
        }

        float dt = buf.tickLength;
        if (!(dt > 0.001f && dt < 2.0f)) {
            dt = TICK;
        }

        // (v1 forced a fake !down button event here for delay > 0, which made delayed
        //  runs start from a different jump-buffer state than the "press now" run.
        //  The ghost now simply mirrors the real player's button state, except in wave,
        //  which keeps the v4.6 behaviour above.)

        int survived = 0;
        bool wasAirborne = false;
        int tick = 0;
        bool died = false;
        bool safe = false;
        bool aborted = false;

        for (; tick < total; ++tick) {
            if (buf.predictMovers && tick % 8 == 0 && std::chrono::steady_clock::now() > motionDeadline) {
                motionLastIssue = "motion prediction time budget"; motionAborted = true; break;
            }
            if (tick % 16 == 0 && ((guidedRun && std::chrono::steady_clock::now() > guidedRun->deadline) ||
                    (manualRun && std::chrono::steady_clock::now() > manualRun->deadline))) {
                aborted = true;
                break;
            }
            buf.simTick = tick;
            if (manualRun && tick <= delay &&
                (!buf.ghost1->m_isOnGround || firstContactOrb(buf.ghost1) ||
                    (second && (!buf.ghost2->m_isOnGround || firstContactOrb(buf.ghost2))))) {
                // A ground jump must stay a ground jump. Do not "save" it by
                // running off a ledge, landing elsewhere, or clicking another orb.
                aborted = true;
                break;
            }
            // v2.26: orb auto-clicks that wait a few ticks into the orb fire here, if the
            // ghost is still inside an orb by then.
            if (buf.autoAt1 >= 0 && tick >= buf.autoAt1) {
                if (!buf.held1 && buf.ghost1->m_touchingRings->count() > 0) {
                    buf.auto1 = player_input_state::applyGhostJump(*buf.ghost1, true, PlayerButton::Jump);
                }
                buf.autoAt1 = -2;
            }
            if (second && buf.autoAt2 >= 0 && tick >= buf.autoAt2) {
                if (!buf.held2 && buf.ghost2->m_touchingRings->count() > 0) {
                    buf.auto2 = player_input_state::applyGhostJump(*buf.ghost2, true, PlayerButton::Jump);
                }
                buf.autoAt2 = -2;
            }
            if (tick == delay && !buf.skipPress && !guidedRun) {
                pressGhost(buf.ghost1, down);
                if (second) {
                    pressGhost(buf.ghost2, down);
                }
            }
            if (guidedRun && !guidedRun->timing.through(tick, [&](bool held) {
                    pressGhost(buf.ghost1, held);
                    if (second) pressGhost(buf.ghost2, held);
                })) {
                aborted = true;
                break;
            }
            if (buf.retapAt >= 0) {
                // v2.15: a second tap (let go, press, let go): "flip back" for the spider
                int t = tick - delay - buf.retapAt;
                if (t == 0 || t == 1 || t == 5) {
                    pressGhost(buf.ghost1, t == 1);
                    if (second) {
                        pressGhost(buf.ghost2, t == 1);
                    }
                }
            }
            // v2.16: a dash lasts as long as you hold, so the ghost doesn't let go mid-dash.
            if (down && releaseAfter >= 0 && tick == delay + releaseAfter && buf.ghost1->m_isDashing) {
                ++releaseAfter;
            }
            if (releaseAfter >= 0 && tick == delay + releaseAfter) {
                buf.secondInputFired = true;
                // let go of a press (or, for a wave release, press again: the turn back)
                pressGhost(buf.ghost1, !down);
                if (second) {
                    pressGhost(buf.ghost2, !down);
                }
            }

            // v2.18: with CBF the click lands partway through a tick, so the ghost's first
            // step is only the rest of that tick; after it, ghost and game are on the same
            // tick boundaries again.
            float stepDt = tick == 0 ? dt * buf.firstStep : dt;
            // Input sees the current contact/position. Only then advance the
            // obstacles to this step's end for physics and collision checks.
            if (buf.predictMovers) {
                placeMovers(tick + 1);
                checkMovingCoverage(buf.ghost1, dt);
                if (second) checkMovingCoverage(buf.ghost2, dt);
                if (motionRunUncertain) { motionAborted = true; break; }
            }
            advanceGhost(buf.ghost1, stepDt);
            if (second) {
                advanceGhost(buf.ghost2, stepDt);
            }
            releaseAutoClicks();
            if (motionRunUncertain) { motionAborted = true; break; }
            if (buf.ghostDied) {
                died = true;
                break;
            }

            // v2.36: after a mid-tick (CBF) click the game finishes the tick and then runs its
            // normal collision check with the full step, so the ghost does the same.
            checkGhost(layer, buf.ghost1, dt);
            if (!buf.ghostDied && second) {
                checkGhost(layer, buf.ghost2, dt);
            }
            if (motionRunUncertain) { motionAborted = true; break; }
            if (buf.ghostDied) {
                died = true;
                break;
            }
            moversAfterCollisions(buf.ghost1); // native trigger tail, once after BOTH players
            if (motionRunUncertain) { motionAborted = true; break; }
            // Also catch gravity changes applied directly to the player rather
            // than through GJBaseGameLayer::flipGravity.
            if ((buf.ghost1->m_isDart && upside1 != buf.ghost1->m_isUpsideDown) ||
                (second && buf.ghost2->m_isDart && upside2 != buf.ghost2->m_isUpsideDown)) {
                buf.waveGravityChanged = true;
            }
            upside1 = buf.ghost1->m_isUpsideDown;
            if (second) {
                upside2 = buf.ghost2->m_isUpsideDown;
            }
            if (buf.ghost1->m_touchingRings->count() > 0 || (second && buf.ghost2->m_touchingRings->count() > 0)) {
                buf.lastOrbTick = tick;  // v2.82: still inside an orb at this tick
            }
            if (buf.firstOrb && (buf.ghost1->m_touchingRings->containsObject(buf.firstOrb) ||
                    (second && buf.ghost2->m_touchingRings->containsObject(buf.firstOrb)))) {
                buf.lastFirstOrbTick = tick;
            }
            if (shipRun) {
                if (p1->m_isShip) {
                    float y = buf.ghost1->getPosition().y;
                    shipMin1 = std::min(shipMin1, y);
                    shipMax1 = std::max(shipMax1, y);
                    buf.runYRange = std::max(buf.runYRange, shipMax1 - shipMin1);
                }
                if (second && p2->m_isShip) {
                    float y = buf.ghost2->getPosition().y;
                    shipMin2 = std::min(shipMin2, y);
                    shipMax2 = std::max(shipMax2, y);
                    buf.runYRange = std::max(buf.runYRange, shipMax2 - shipMin2);
                }
            }
            if (buf.recordPath) {
                buf.recordPath->push_back(buf.ghost1->getPosition());
            }
            if (buf.ghostHitPortal) {
                safe = wave_rescue_policy::portalIsSafe(buf.rejectPortalSafety, tick, delay);
                break;
            }

            if (tick < delay) {
                continue;
            }
            ++survived;
            if (survived >= stopAt) {
                break;
            }
            // Landing is an observation, NOT a proof that the route is safe.
            // Continue the requested horizon across harmless platforms, subsequent
            // drops and spikes. Previously 2 grounded ticks + a short tail (or
            // 20 standing spider ticks) could return the entire horizon as safe.
            bool grounded = buf.ghost1->m_isOnGround && (!second || buf.ghost2->m_isOnGround);
            wasAirborne = wasAirborne || !grounded;
            if (grounded && wasAirborne && buf.captureKiller) {
                buf.baseTouchedDown = true;
                if (buf.baseTouchTick < 0) buf.baseTouchTick = survived;
            }
        }

        ++buf.simRuns;
        buf.simTicks += tick + 1;

        if (motionAborted) {
            // Unknown motion/budget is NOT a witnessed death or a safe horizon.
            aborted = true; safe = false; died = false; buf.ghostDied = false;
        }
        // Died or hit an unsimulated portal before the delayed input even fired:
        // longer delays can't do better, stop searching.
        if (aborted || ((died || buf.ghostHitPortal) && tick < delay)) {
            *end = SimEnd::StopSearch;
        }
        buf.runOrbs = static_cast<int>(buf.orbsUsed.size());
        buf.runHarmless = static_cast<int>(buf.harmless.size());
        restoreObjects();
        if (!movers.empty()) {
            // Ring/dash scale restoration can dirty collision caches. Restore
            // borrowed motion geometry LAST so those setters cannot dirty the
            // exact rect/OBB/offset snapshot we are returning to the real game.
            placeMovers(0);
        }
        buf.ghost1->stopAllActions();
        if (buf.ghost2) {
            buf.ghost2->stopAllActions();
        }
        motionPreviewActive = false;
        buf.simulating = false;
        return motionAborted ? 0 : safe ? horizon : survived;
    }

    // v2.70: when the current click started being processed. Extra work after a
    // decision is skipped once the click has used up its time, and v2.83 also uses
    // this to stop optional deep-orb retries from crowding out delay searches.
    std::chrono::steady_clock::time_point clickStart;

    double clickMs() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clickStart).count();
    }

    // v2.4: simulate() with the orb setting; if that run touched an orb and didn't make
    // it, also try the other choice (click it / skip it) and keep whichever lives longer,
    // like a player who only clicks the orb when they need it.
    int simulateOrbs(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter,
        int stopAt, SimEnd* end) {
        buf.orbClick = buf.assumeOrbs;
        buf.touchedOrb = false;
        int first = simulate(layer, p1, p2, dual, delay, down, horizon, releaseAfter, stopAt, end);
        if (!buf.smart || !buf.touchedOrb || first >= stopAt) {
            return first;
        }
        SimEnd firstEnd = *end;
        int best = first;
        float bestYRange = buf.runYRange;  // v2.84: ship straight-fly metric of the best run
        bool bestWaveGravityChanged = buf.waveGravityChanged;
        bool bestSecondInputFired = buf.secondInputFired;
        if (buf.tryBothOrbs) {
            buf.orbClick = !buf.assumeOrbs;
            int second = simulate(layer, p1, p2, dual, delay, down, horizon, releaseAfter, stopAt, end);
            buf.orbClick = buf.assumeOrbs;
            if (firstEnd != SimEnd::StopSearch) {
                *end = SimEnd::Ok;
            }
            if (second > best || (second == best && buf.runYRange < bestYRange)) {
                best = second;
                bestYRange = buf.runYRange;
                bestWaveGravityChanged = buf.waveGravityChanged;
                bestSecondInputFired = buf.secondInputFired;
            }
        }
        // v2.26: some orbs only work when clicked at a specific moment inside them (levels
        // like Orbit). The ghost's orb clicks are also tried later inside the orb.
        // v2.82: up to 20 ticks (5 frames) in, was only 3/6 (1.5f) - frame-perfect orb
        // chains usually need a click deep inside the orb - and it no longer depends on
        // "also try the other choice" being on, which silently disabled it otherwise.
        if (buf.orbTiming && best < stopAt) {
            for (int late : { 3, 6, 10, 14, 20 }) {
                // v2.83: +10/+14/+20 are opportunistic. Running all five for every
                // dying search candidate made orb-heavy cube searches hit their time
                // budget before reaching the saving delay, so leave at least half of
                // the click budget for the search itself.
                if (late > 6 && clickMs() > buf.budgetMs * 0.5) {
                    break;
                }
                buf.orbClick = true;
                buf.orbClickDelay = st(late);
                SimEnd lateEnd;
                int ret = simulate(layer, p1, p2, dual, delay, down, horizon, releaseAfter, stopAt, &lateEnd);
                buf.orbClickDelay = 0;
                buf.orbClick = buf.assumeOrbs;
                if (ret > best || (ret == best && buf.runYRange < bestYRange)) {
                    best = ret;
                    bestYRange = buf.runYRange;
                    bestWaveGravityChanged = buf.waveGravityChanged;
                    bestSecondInputFired = buf.secondInputFired;
                    if (best >= stopAt && lateEnd != SimEnd::StopSearch) {
                        *end = SimEnd::Ok;  // a late timing reaches the input after all
                    }
                }
                if (best >= stopAt) {
                    break;
                }
            }
        }
        buf.runYRange = bestYRange;
        buf.waveGravityChanged = bestWaveGravityChanged;
        buf.secondInputFired = bestSecondInputFired;
        return best;
    }

    // Ghost 1's position after every tick of one run (until it dies or is safe).
    std::vector<CCPoint> recordRun(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon,
        int releaseAfter, bool* died = nullptr) {
        std::vector<CCPoint> path;
        buf.recordPath = &path;
        buf.orbClick = buf.assumeOrbs;
        SimEnd end;
        simulate(layer, p1, p2, dual, delay, down, horizon, releaseAfter, delay + horizon, &end);
        buf.recordPath = nullptr;
        if (died) {
            *died = buf.ghostDied;
        }
        return path;
    }

    // v2.11 path view (F10): red = what your input would have done right now, green = what
    // the game actually gets. A dot marks where a delayed input fires, a red dot a crash.
    void drawPath(std::vector<CCPoint> const& path, int delay, ccColor4F color, bool died) {
        for (size_t i = 1; i < path.size(); ++i) {
            buf.pathNode->drawSegment(path[i - 1], path[i], 1.2f, color);
        }
        if (delay > 0 && delay <= static_cast<int>(path.size())) {
            buf.pathNode->drawDot(path[delay - 1], 3.f, { 1.f, 1.f, 1.f, 0.9f });
        }
        if (died && !path.empty()) {
            buf.pathNode->drawDot(path.back(), 4.f, { 1.f, 0.2f, 0.2f, 1.f });
        }
    }

    void showPaths(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int chosen, bool down, int horizon, int releaseAfter) {
        if (!buf.showPath || !buf.pathNode) {
            return;
        }
        buf.pathNode->clear();
        buf.pathHoldUntil = tickCount + st(45);
        bool nowDied = false;
        auto now = recordRun(layer, p1, p2, dual, 0, down, horizon, releaseAfter, &nowDied);
        ccColor4F red { 1.f, 0.3f, 0.3f, 0.85f };
        ccColor4F green { 0.3f, 1.f, 0.5f, 0.9f };
        drawPath(now, 0, chosen > 0 ? red : (nowDied ? red : green), nowDied);
        if (chosen > 0) {
            bool died = false;
            auto delayed = recordRun(layer, p1, p2, dual, chosen, down, horizon, releaseAfter, &died);
            drawPath(delayed, chosen, green, died);
        }
        // v2.13: spots on this path where the memory has seen you die a lot.
        if (buf.learn && !memory.empty()) {
            int last = INT_MIN;
            for (auto const& point : now) {
                int slice = static_cast<int>(std::floor(point.x / SLICE));
                if (slice != last && memoryRisky(slice)) {
                    buf.pathNode->drawDot(point, 3.5f, { 1.f, 0.6f, 0.1f, 0.95f });
                }
                last = slice;
            }
        }
    }

    // v2.4: record the ghost run for the input that was actually made (drift check).
    void startDrift(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter) {
        finishDrift("");
        if (!buf.driftCheck) {
            return;
        }
        drift.path = recordRun(layer, p1, p2, dual, delay, down, horizon, releaseAfter);
        drift.active = !drift.path.empty();
        // v2.38: a normal click is handled before the tick runs, so the first comparison is
        // one update later. A mid-tick (CBF) click is handled inside the tick, so the ghost's
        // first (partial) step ends at the very next tick start: compare from there.
        drift.index = buf.firstStep < 1.f ? 0 : -1;
        drift.compared = 0;
        drift.maxErr = 0.f;
        drift.maxAt = 0;
    }

    // After every buffer decision: drift check + path view for the input the game gets.
    void decided(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter) {
        memoryNote(p1, delay);
        if (clickMs() > buf.budgetMs * 1.5) {
            finishDrift("");  // no time left for the debug runs this click
            return;
        }
        startDrift(layer, p1, p2, dual, delay, down, horizon, releaseAfter);
        showPaths(layer, p1, p2, dual, delay, down, horizon, releaseAfter);
    }

    // v2.81: ship / UFO / swing look-ahead from the setting. A fixed 48t (12f) was
    // shorter than one ship arc, UFO flap or swing flip, so the crash an early input
    // caused usually landed past the look-ahead: the input read "safe" and passed.
    int fullFlyerHorizon() {
        return st(std::clamp(buf.flyerHorizon, 48, 240));
    }

    // Full wave look-ahead from the setting (mini = 15 less).
    // v2.94: wave gets the same few frames of tail every other mode has, so an input that only
    // died to the obstacle right behind the one being checked is saved instead of passed.
    int fullWaveHorizon(bool mini) {
        int wh = std::clamp(buf.waveHorizon, 20, 160);
        return st(mini ? std::max(20, wh - 15) : wh) + st(8);
    }

    bool touchingTargetOrb(PlayerObject* player, GameObject* target);
    bool staysInTargetOrb(PlayerObject* player, GameObject* target, float stepFraction = 1.f);

    // v2.96: search across the entire first orb pass before filling in individual
    // ticks, then center the widest verified safe window. Later orbs cannot extend
    // this target's contact range, and every candidate obeys the effective reach.
    int alignOrb(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int horizon, int releaseAfter, int learned, int* landed,
        bool fullOnly, bool preferOrb, bool groundPress, bool& originalOrbUsed, int* judgedWith = nullptr, bool shipAlign = false,
        GameObject** targetOut = nullptr, int* deadlineOut = nullptr) {
        originalOrbUsed = false;
        if (targetOut) *targetOut = nullptr;
        if (deadlineOut) *deadlineOut = 0;
        buf.orbWasTiming = false;
        buf.orbWasGround = false;
        buf.orbFragile = false;
        buf.orbNowRet = 0;
        *landed = 0;
        if (judgedWith) {
            *judgedWith = horizon;
        }
        // Restore simulation-only switches on every return, including safe original clicks.
        struct OrbRunGuard {
            bool click = buf.orbClick;
            bool skip = buf.skipPress;
            bool full = buf.fullOrbHorizon;
            float shift = buf.ghostShiftX;
            ~OrbRunGuard() {
                buf.orbClick = click;
                buf.skipPress = skip;
                buf.fullOrbHorizon = full;
                buf.ghostShiftX = shift;
            }
        } guard;
        buf.orbClick = false; // the press being tested must activate the orb itself
        buf.fullOrbHorizon = true;

        int window = st(std::clamp(buf.orbWindow, 1, MAX_TICKS));
        int reach = orb_buffer_policy::alignmentReach(window, st(std::clamp(buf.ticksAll, 0, MAX_TICKS)),
            shipAlign, buf.lowLatency, st(4));
        if (reach <= 0) {
            return 0;
        }
        // Check activation FIRST when the player already touches an orb. Hazards
        // on the coasting path are not evidence against the path after its boost.
        SimEnd end;
        GameObject* immediateTarget = nullptr;
        if (firstContactOrb(p1) || (dual && firstContactOrb(p2))) {
            int activationHorizon = st(2);
            simulate(layer, p1, p2, dual, 0, true, activationHorizon, releaseAfter, activationHorizon, &end);
            immediateTarget = buf.usedOrb;
            if (immediateTarget && !buf.orbTiming) {
                originalOrbUsed = true;
                return 0;
            }
        }
        // One no-press probe measures contact, never the safety of the orb path.
        buf.skipPress = true;
        simulate(layer, p1, p2, dual, 0, true, reach + 2, -1, reach + 2, &end);
        buf.skipPress = false;
        int touch = buf.firstOrbTick;
        int lastTouch = buf.lastFirstOrbTick;
        int chainLastTouch = buf.lastOrbTick;
        GameObject* targetOrb = buf.firstOrb;
        if (!targetOrb || touch < 0 || touch > reach || (immediateTarget && targetOrb != immediateTarget)) {
            originalOrbUsed = immediateTarget != nullptr;
            return 0;
        }
        auto range = orb_buffer_policy::clickRange(touch, lastTouch, reach);
        if (immediateTarget && orb_buffer_policy::preserveCurrentActivation(true,
                touchingTargetOrb(p1, immediateTarget) || (dual && touchingTargetOrb(p2, immediateTarget)),
                staysInTargetOrb(p1, immediateTarget, buf.firstStep) ||
                    (dual && staysInTargetOrb(p2, immediateTarget, buf.firstStep)), lastTouch)) {
            // The queued-delivery guard cannot help a CBF click that would leave
            // contact during the remainder of THIS update. Let it fire right now.
            originalOrbUsed = true;
            return 0;
        }
        bool onOrb = prediction_policy::pressOnOrb(touch, buf.queue.empty());
        int chain = std::clamp(std::max(touch, chainLastTouch) / st(24) + 1, 1, 4);
        // Ship keeps its existing judgement horizon so working feathers stay untouched.
        int judge = shipAlign ? horizon : prediction_policy::orbChainLookahead(horizon, chain, st(24), st(260));
        if (judgedWith) {
            *judgedWith = judge;
        }
        float orbShift = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
        auto holdsUp = [&](int k, int need, bool sameTarget = true) {
            for (float off : { orbShift, -orbShift }) {
                buf.ghostShiftX = off;
                SimEnd e;
                int checkHorizon = std::min(judge, std::max(st(2), need));
                int ret = simulate(layer, p1, p2, dual, k, true, checkHorizon, releaseAfter, checkHorizon, &e);
                buf.ghostShiftX = guard.shift;
                if (e == SimEnd::StopSearch || ret < need || (sameTarget && !prediction_policy::sameOrb(targetOrb, buf.usedOrb))) {
                    return false;
                }
            }
            return true;
        };
        std::string trace;
        int now = simulate(layer, p1, p2, dual, 0, true, judge, releaseAfter, judge, &end);
        buf.orbNowRet = now;
        bool immediateOrb = buf.orbUsedTick >= 0 && buf.orbUsedTick <= st(2);
        if (prediction_policy::leaveSafeInput(shipAlign, now >= judge) && !immediateOrb) {
            return 0;
        }
        bool nowUses = immediateOrb || (buf.orbUsedTick >= 0 && now >= judge);
        bool retiming = false;
        if (nowUses) {
            // The no-press path and the real click can encounter different overlapping
            // orbs. Never move a real orb click onto the probe's different target.
            if (!prediction_policy::sameOrb(targetOrb, buf.usedOrb)) {
                originalOrbUsed = true;
                return 0;
            }
            bool safe = now >= judge;
            if (safe && buf.robustSaves && !shipAlign && clickMs() < buf.budgetMs && !holdsUp(0, judge, false)) {
                safe = false;
                trace += " (safe only at the exact spot)";
            }
            if (!buf.orbTiming || safe) {
                originalOrbUsed = true;
                return 0;
            }
            retiming = true;
            buf.orbWasTiming = true;
        }
        if (groundPress) {
            bool nearOrb = prediction_policy::groundOrbIntent(touch, st(prediction_policy::GROUND_ORB_REACH));
            if (now >= judge && !buf.orbAlignGround && !nearOrb && !onOrb) {
                return 0; // an ordinary ground jump that works is not an orb request
            }
            buf.orbWasGround = !nowUses;
        }
        if (range.empty()) {
            return 0;
        }

        int found = 0, bestRet = -1;
        int fallbackK = 0, fallbackRet = -1;
        bool wantOrb = preferOrb || onOrb || buf.orbWasGround;
        int legacyEnd = std::min(range.last, touch + st(6));
        int tried = 0;
        int guaranteed = std::min(range.last - range.first + 1, 3); // cheap activation probes, not full route searches
        int lastReachable = range.last;
        std::vector<int> safeTicks;
        std::map<int, int> samples; // only actual activations of this target
        double scanBudget = buf.robustSaves ? buf.budgetMs * 0.8 : buf.budgetMs;
        orb_buffer_policy::scanDelays(range, learned, [&](int k) {
            if (k > lastReachable) {
                return true;
            }
            if (tried >= guaranteed && clickMs() > scanBudget) {
                return false;
            }
            ++tried;
            // Keep a verified activation BEFORE looking for an ideal future route.
            // A hazard many ticks after the boost must not turn an orb press into
            // a late ordinary jump or a press after the orb has gone behind us.
            int activationHorizon = st(2);
            int activatedFor = simulate(layer, p1, p2, dual, k, true, activationHorizon,
                releaseAfter, activationHorizon, &end);
            bool uses = prediction_policy::sameOrb(targetOrb, buf.usedOrb);
            if (end == SimEnd::StopSearch) {
                lastReachable = std::min(lastReachable, k - 1);
                return lastReachable >= range.first;
            }
            if (!uses) {
                return true;
            }
            if (wantOrb && (fallbackK == 0 || k < fallbackK)) {
                fallbackK = k;
                fallbackRet = activatedFor;
            }
            if (clickMs() > scanBudget) {
                return true; // activation survives budget exhaustion, route search is optional
            }
            int ret = simulate(layer, p1, p2, dual, k, true, judge, releaseAfter, judge, &end);
            uses = prediction_policy::sameOrb(targetOrb, buf.usedOrb);
            if (buf.explain) {
                trace += fmt::format(" +{}:{}{}", k, ret, uses ? "o" : "-");
            }
            if (!uses || end == SimEnd::StopSearch) {
                return true;
            }
            samples.emplace(k, ret);
            if (k == fallbackK) {
                fallbackRet = ret;
            }
            bool full = ret >= judge;
            if (full) {
                safeTicks.push_back(k);
            }
            bool late = prediction_policy::orbLateSave(now, ret, judge,
                buf.lateCrash > 0 ? st(buf.lateCrash) : 0, retiming ? st(12) : st(ORB_RETIME_MARGIN));
            bool needsFull = fullOnly || (!retiming && k > legacyEnd);
            if (prediction_policy::orbPickUsable(uses, retiming, full, late, needsFull, now < judge,
                    retiming ? ret > now : ret >= now) &&
                (ret > bestRet || (ret == bestRet && k < found))) {
                bestRet = ret;
                found = k;
                *landed = ret;
            }
            return true;
        });
        auto safeWindow = orb_buffer_policy::widestSafeWindow(std::move(safeTicks), range.center());
        if (!safeWindow.empty()) {
            found = safeWindow.center();
            *landed = judge;
        }
        else if (!retiming && found == 0 && fallbackK > 0) {
            // Activation intent wins even when every long forecast finds a later
            // hazard. A click which already activates the orb stays untouched.
            found = fallbackK;
            *landed = fallbackRet;
        }
        // v2.96: early alignment and learned timings get the same margin check as
        // in-orb re-timing. Alternatives must have actually activated this orb in a
        // nominal run too; shifted-only guesses are not verified safe windows.
        if (found > 0 && buf.robustSaves && clickMs() < buf.budgetMs) {
            int need = *landed;
            if (!holdsUp(found, need)) {
                buf.orbFragile = true;
                std::vector<int> alternatives;
                for (auto const& [k, ret] : samples) {
                    if (k != found && ret >= need) {
                        alternatives.push_back(k);
                    }
                }
                // Coarse sampling may not have reached the neighboring ticks yet.
                // Use any remaining budget to validate them before the shifted tests.
                for (int k = std::max(range.first, found - st(3)); k <= std::min({ range.last, lastReachable, found + st(3) }); ++k) {
                    if (k != found && !samples.contains(k)) {
                        alternatives.push_back(k);
                    }
                }
                std::sort(alternatives.begin(), alternatives.end(), [found](int a, int b) {
                    int da = std::abs(a - found), db = std::abs(b - found);
                    return da != db ? da < db : a < b;
                });
                for (int k : alternatives) {
                    if (clickMs() >= buf.budgetMs) {
                        break;
                    }
                    if (k > lastReachable) {
                        continue;
                    }
                    if (!samples.contains(k)) {
                        SimEnd e;
                        int ret = simulate(layer, p1, p2, dual, k, true, judge, releaseAfter, judge, &e);
                        if (e == SimEnd::StopSearch) {
                            lastReachable = std::min(lastReachable, k - 1);
                            continue;
                        }
                        if (!prediction_policy::sameOrb(targetOrb, buf.usedOrb)) {
                            continue;
                        }
                        samples.emplace(k, ret);
                        if (ret < need || clickMs() >= buf.budgetMs) {
                            continue;
                        }
                    }
                    if (holdsUp(k, need)) {
                        found = k;
                        *landed = samples.at(k);
                        buf.orbFragile = false;
                        break;
                    }
                }
                if (buf.orbFragile) {
                    trace += " fragile";
                }
            }
        }
        if (buf.explain) {
            say("orb: touch at t{}, press now {} -> {}t |{} => {}", touch, nowUses ? "uses it" : "misses it", now,
                trace.empty() ? " (nothing to try)" : trace, found > 0 ? fmt::format("+{}t", found) : std::string("no pick"));
        }
        if (found > 0) {
            if (targetOut) *targetOut = targetOrb;
            if (deadlineOut) *deadlineOut = range.last;
        }
        return found;
    }

    // v2.1: best delayed run seen by the last search (shown in the "no save" log line)
    int dbgBestK = 0;
    int dbgBestRet = -1;

    // v2.7 wave scoring, the wave version of the cube's "landed safely". A wave never
    // lands, so a run that keeps going one way eventually hits a wall even in a normal
    // corridor, where you'd simply turn. So: if the run crashes, try turning back a bit
    // before the crash; if that turn survives, you had time to react and the run counts
    // as safe. Only crashes you couldn't have turned away from count as deaths.
    // v2.10: three turn points are tried (4, 8 and 12 ticks before the crash) instead of
    // one, so "you could have turned away" is found whenever it's true.
    constexpr int WAVE_TURN_MARGINS[] = { 4, 8, 12 };
    constexpr int WAVE_MIN_TURN = 6;      // a turn sooner than this after the input is too fast to count
    constexpr int WAVE_ESCAPE = 16;       // the turn must then survive this many ticks

    // `target`: surviving this long is already good enough, so the run stops there and the
    // turn-away checks are skipped (v2.10: saves most of the work in the search).
    int waveScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int target,
        SimEnd* end) {
        PortalSafetyGuard portalSafetyGuard;
        int ret = simulateOrbs(layer, p1, p2, dual, delay, down, horizon, -1, target, end);
        if (ret >= target || *end == SimEnd::StopSearch) {
            return ret;
        }
        bool strict = prediction_policy::strictWaveRecovery(prediction_policy::invertedWave(p1, p2, dual), buf.waveGravityChanged);
        // Apply inverted-wave recovery rules to a predicted gravity transition too,
        // even if the real player was upright at the beginning of the prediction.
        int minimumTurn = prediction_policy::waveMinimumTurn(strict, st(WAVE_MIN_TURN), st(12));
        int escape = prediction_policy::waveEscape(strict, st(WAVE_ESCAPE), st(24));
        for (int margin : WAVE_TURN_MARGINS) {
            int turnAt = ret - st(margin);
            if (turnAt < minimumTurn) {
                break;
            }
            int length = std::min(horizon, turnAt + escape);
            SimEnd turnEnd;
            int turned = simulateOrbs(layer, p1, p2, dual, delay, down, length, turnAt, length, &turnEnd);
            if (turned >= length) {
                if (buf.captureKiller && buf.baseEscape < 0) {
                    buf.baseEscape = turnAt;
                    buf.baseCrash = ret;
                }
                return horizon;
            }
        }
        return ret;
    }

    // Wave search uses the smallest delay that clears the lookahead or has a
    // validated turn-away, so turns are only held back as long as needed.
    // v2.12 robot scoring. A robot press is a jump whose height you set by when you let go,
    // so "pressing now crashes" only if NO release time saves it. Your usual hold is tried
    // first, then short to long holds. (Before, only your usual hold was tested, so a press
    // that needed a shorter or longer hold looked like a death and got delayed for nothing.)
    constexpr int ROBOT_HOLDS[] = { 6, 14, 26, 45 };
    int robotUsedHold = -1;   // hold length that made the last robot run survive

    // v2.73: quick pass of a robot / UFO / spider search: only the plain run per delay (your
    // usual robot hold, no extra flap / flip). Those modes tried up to 5x more runs per
    // delay, so the search ran out of time after 2-10 delays and missed saves further out.
    bool quickScore = false;

    int robotScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, int horizon, int target, SimEnd* end) {
        int usual = robotHold.pick(st(20), 50);
        int best = simulateOrbs(layer, p1, p2, dual, delay, true, horizon, usual, target, end);
        robotUsedHold = usual;
        if (best >= target || *end == SimEnd::StopSearch || quickScore || !buf.robotSmart) {
            return best;
        }
        for (int hold : ROBOT_HOLDS) {
            if (std::abs(st(hold) - usual) < st(3)) {
                continue;
            }
            // v2.81: only holds you can actually end up with count. A longer hold than
            // usual is reachable (your release itself gets buffered, up to the stage's
            // max delay), but nothing can make you let go *earlier* than you do - a
            // shorter hold only counts with robot auto-release, which lets go for you.
            // v2.84: the old 6-tick short-hold tolerance still excused early robot
            // clicks that needed a hop shorter than the one you were actually doing;
            // only a tick of measurement slack remains.
            if (st(hold) > usual + st(buf.lowLatency ? 4 : buf.ticksAll)) {
                continue;
            }
            if (!buf.robotAutoRelease && st(hold) < usual - st(1)) {
                continue;
            }
            SimEnd e;
            int ret = simulateOrbs(layer, p1, p2, dual, delay, true, horizon, st(hold), target, &e);
            if (ret > best) {
                best = ret;
                robotUsedHold = st(hold);
            }
            if (best >= target) {
                break;
            }
        }
        return best;
    }

    // v2.15 spider scoring, like the wave's: if the run crashes, tap again (flip back) a
    // little before the crash; if that survives, you could have reacted, so it's safe.
    constexpr int SPIDER_RETAP[] = { 4, 8, 12 };
    constexpr int SPIDER_MIN_RETAP = 4;

    int spiderScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, int horizon, int releaseAfter, int target,
        SimEnd* end) {
        int ret = simulateOrbs(layer, p1, p2, dual, delay, true, horizon, releaseAfter, target, end);
        if (ret >= target || *end == SimEnd::StopSearch || quickScore) {
            return ret;
        }
        for (int margin : SPIDER_RETAP) {
            int at = ret - st(margin);
            if (at < st(SPIDER_MIN_RETAP)) {
                break;
            }
            int length = std::min(horizon, at + st(24));  // v2.81: flip-back must clear by 6f, not 4f
            buf.retapAt = at;
            SimEnd e;
            int retapped = simulateOrbs(layer, p1, p2, dual, delay, true, length, releaseAfter, length, &e);
            buf.retapAt = -1;
            if (retapped >= length) {
                if (buf.captureKiller && buf.baseEscape < 0) {
                    buf.baseEscape = at;
                    buf.baseCrash = ret;
                }
                return horizon;
            }
        }
        return ret;
    }

    // v2.81 ball scoring, like the spider's: if the flip crashes, try flipping back a
    // little before the crash; if that survives, you had time to react, so it counts as
    // safe. Ball used the plain cube run before - and a flip counted as landed-safe after
    // rolling just 8 ticks (now 16), so an early flip that landed you rolling straight
    // into a spike just past that was never even seen, let alone delayed.
    constexpr int BALL_REFLIP[] = { 4, 8, 12 };

    int ballScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, int horizon, int releaseAfter, int target,
        SimEnd* end) {
        int ret = simulateOrbs(layer, p1, p2, dual, delay, true, horizon, releaseAfter, target, end);
        if (ret >= target || *end == SimEnd::StopSearch || quickScore) {
            return ret;
        }
        for (int margin : BALL_REFLIP) {
            int at = ret - st(margin);
            if (at < st(4)) {
                break;
            }
            int length = std::min(horizon, at + st(24));
            buf.retapAt = at;
            SimEnd e;
            int reflipped = simulateOrbs(layer, p1, p2, dual, delay, true, length, releaseAfter, length, &e);
            buf.retapAt = -1;
            if (reflipped >= length) {
                if (buf.captureKiller && buf.baseEscape < 0) {
                    buf.baseEscape = at;
                    buf.baseCrash = ret;
                }
                return horizon;
            }
        }
        return ret;
    }

    // Same rules as the cube: the smallest delay that is safe (or clearly better) wins.
    // v2.72: the crash happens at the same moment however late the input comes (delay k
    // dies k ticks sooner): that used to abort the search after 4 such delays, as "the next
    // obstacle's crash, not this input's". v2.79: that abort is gone - it's also exactly what
    // a click that's simply very early looks like. A cube that clicked 10 frames early jumps,
    // lands, and runs into the spike at the same absolute tick for dozens of delays in a row,
    // right up until the delay is big enough that the jump is still in the air over the spike.
    // Aborting after 4 meant big buffers could never save big early clicks. The searches now
    // keep scanning every tick up to the stage's max delay and pick the first delay whose
    // path is safe (how much you were early = how much you're delayed); the time budget and
    // "coasting already died before the delayed input fires" (StopSearch) bound the scan.
    // sameCrash() is kept only for the "no save" log line.
    constexpr int SAME_CRASH_TRIES = 4;
    bool crashFixed = false;  // the crash stayed at the same moment for every delay tried

    bool sameCrash(int k, int ret, int base, int& streak) {
        if (streak >= 0 && std::abs(k + ret - base) <= 1) {
            ++streak;
        }
        else {
            streak = -1;
            crashFixed = false;
        }
        if (streak >= SAME_CRASH_TRIES) {
            crashFixed = true;
            return true;
        }
        return false;
    }

    int searchSmallest(int horizon, int maxDelay, int base, int* landed, std::function<int(int, int, SimEnd*)> const& score,
        double budget = -1.0, bool quiet = false, bool needFull = false) {
        if (budget < 0.0) {
            budget = buf.budgetMs;
        }
        using clock = std::chrono::steady_clock;
        auto start = clock::now();
        int target = needFull ? horizon : std::min(horizon, base + st(12));
        dbgBestK = 0;
        dbgBestRet = -1;
        int streak = 0;
        for (int k = 1; k <= maxDelay; ++k) {
            SimEnd end;
            int ret = score(k, target, &end);
            if (ret > dbgBestRet) {
                dbgBestRet = ret;
                dbgBestK = k;
            }
            if (end == SimEnd::StopSearch) {
                return 0;
            }
            if (ret >= target) {
                *landed = ret;
                return k;
            }
            sameCrash(k, ret, base, streak);  // v2.79: log diagnostic only, keep searching
            if (std::chrono::duration<double, std::milli>(clock::now() - start).count() > budget) {
                if (!quiet) {
                    say("prediction budget hit at +{} ticks", k);
                }
                return 0;
            }
        }
        return 0;
    }

    // v2.73: quick pass over every delay first (half the budget), then the full scoring with
    // whatever time is left.
    int searchTwoPass(int horizon, int maxDelay, int base, int* landed, std::function<int(int, int, SimEnd*)> const& score,
        bool needFull = false) {
        quickScore = true;
        int k = searchSmallest(horizon, maxDelay, base, landed, score, buf.budgetMs * 0.5, true, needFull);
        quickScore = false;
        if (k > 0) {
            return k;
        }
        crashFixed = false;
        // v2.84: the full pass gets the other half of the *search* budget. It used
        // to get only what was left of the whole click budget, so orb alignment and
        // the base run could spend it all and robot's full hold scoring never ran.
        double left = buf.budgetMs * 0.5;
        return searchSmallest(horizon, maxDelay, base, landed, score, left, false, needFull);
    }

    // v2.25 ship scoring. Like the wave: a crash only counts if you couldn't have recovered.
    // Ship has momentum, so recovery (the opposite input) is tried earlier before the crash:
    // 8, 16 and 24 ticks.
    constexpr int SHIP_RECOVER[] = { 8, 16, 24 };

    int shipScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int target,
        SimEnd* end) {
        int ret = simulateOrbs(layer, p1, p2, dual, delay, down, horizon, -1, target, end);
        if (ret >= target || *end == SimEnd::StopSearch) {
            return ret;
        }
        // v2.84 straight-fly: when you're feathering to hold a level line, a tap that
        // is merely recoverable after a big swing is still mistimed. The recovered run
        // must stay within a tight vertical band; otherwise this tap counts as a crash
        // and the search retimes it to level the ship (v2.94: band widened, see policy).
        bool miniShip = (p1->m_isShip && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isShip && p2->m_vehicleSize < 1.f);
        // v2.94: the band was 48 units (about 1.6 blocks), which called ordinary feather
        // recovery "wobbly" and retimed taps that were perfectly fine to fly straight with.
        float straightLimit = prediction_policy::straightBand(miniShip);
        for (int margin : SHIP_RECOVER) {
            int turnAt = ret - st(margin);
            if (turnAt < st(WAVE_MIN_TURN)) {
                break;
            }
            // v2.81: recovery must survive 28t (7f), not the wave's 16t - counting every
            // barely-recoverable ship crash as safe left most early ship inputs untouched.
            int length = std::min(horizon, turnAt + st(28));
            SimEnd turnEnd;
            int turned = simulateOrbs(layer, p1, p2, dual, delay, down, length, turnAt, length, &turnEnd);
            if (turned >= length) {
                if (buf.shipStraight && buf.runYRange > straightLimit) {
                    continue;  // recoverable, but too wobbly for straight flight
                }
                if (buf.captureKiller && buf.baseEscape < 0) {
                    buf.baseEscape = turnAt;
                    buf.baseCrash = ret;
                }
                return horizon;
            }
        }
        return ret;
    }

    // v2.40 UFO scoring. One flap and then nothing falls for the whole look-ahead into
    // whatever is below, which your next flap would have avoided. So if the run crashes,
    // try one more flap 6 / 12 / 18 ticks before the crash; if that survives, you could have
    // flapped, so the click counts as safe. Crashing up into something can't be fixed by
    // flapping, so those stay real crashes.
    constexpr int UFO_REFLAP[] = { 6, 12, 18 };

    int ufoScore(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, int horizon, int releaseAfter, int target,
        SimEnd* end) {
        int ret = simulateOrbs(layer, p1, p2, dual, delay, true, horizon, releaseAfter, target, end);
        if (ret >= target || *end == SimEnd::StopSearch || quickScore) {
            return ret;
        }
        for (int margin : UFO_REFLAP) {
            int at = ret - st(margin);
            if (at < st(4)) {
                break;
            }
            int length = std::min(horizon, at + st(28));  // v2.81: reflap must clear by 7f, not 5f
            buf.retapAt = at;
            SimEnd e;
            int reflapped = simulateOrbs(layer, p1, p2, dual, delay, true, length, releaseAfter, length, &e);
            buf.retapAt = -1;
            if (reflapped >= length) {
                if (buf.captureKiller && buf.baseEscape < 0) {
                    buf.baseEscape = at;
                    buf.baseCrash = ret;
                }
                return horizon;
            }
        }
        return ret;
    }

    bool marginUsed = false;  // the last wave save took the +1 tick safety margin

    int searchWave(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, bool down, int horizon, int maxDelay,
        int* landed) {
        marginUsed = false;
        using clock = std::chrono::steady_clock;
        auto start = clock::now();
        // A short partial gain can still crash in the same tight corridor. Require
        // the full lookahead, or a validated turn-away, in either gravity direction.
        int target = horizon;
        dbgBestK = 0;
        dbgBestRet = -1;
        for (int k = 1; k <= maxDelay; ++k) {
            SimEnd end;
            int ret = waveScore(layer, p1, p2, dual, k, down, horizon, target, &end);
            if (ret > dbgBestRet) {
                dbgBestRet = ret;
                dbgBestK = k;
            }
            if (end == SimEnd::StopSearch) {
                return 0;
            }
            if (ret >= target) {
                *landed = ret;
                // v2.10 safety margin: the first safe delay is the one that only just clears
                // the spike corner, so a pixel of difference in the real run can still clip
                // it. If the next two delays are safe too, take the middle one: a tick of
                // room on both sides.
                if (buf.waveMargin && k + 2 <= maxDelay) {
                    SimEnd e1, e2;
                    if (waveScore(layer, p1, p2, dual, k + 1, down, horizon, target, &e1) >= target &&
                        waveScore(layer, p1, p2, dual, k + 2, down, horizon, target, &e2) >= target) {
                        marginUsed = true;
                        return k + 1;
                    }
                }
                return k;
            }
            if (std::chrono::duration<double, std::milli>(clock::now() - start).count() > buf.budgetMs) {
                say("prediction budget hit at +{} ticks", k);
                return 0;
            }
        }
        return 0;
    }

    // Find the smallest delay that clearly beats pressing now. 0 = don't buffer.
    int searchDelay(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, bool down, bool anyWave, int horizon, int maxDelay,
        int releaseAfter, int base, int* landed, bool needFull = false) {
        using clock = std::chrono::steady_clock;
        auto start = clock::now();
        auto overBudget = [&] {
            return std::chrono::duration<double, std::milli>(clock::now() - start).count() > buf.budgetMs;
        };

        int target = needFull ? horizon : std::min(horizon, base + st(12));
        dbgBestK = 0;
        dbgBestRet = -1;
        int sameStreak = 0;
        int waveBestK = 0;
        int waveBestRet = base;
        for (int k = 1; k <= maxDelay; ++k) {
            SimEnd end;
            // Wave needs the full run to compare gains; elsewhere reaching `target` is enough.
            int ret = simulateOrbs(layer, p1, p2, dual, k, down, horizon, releaseAfter, anyWave ? horizon : target, &end);
            if (ret > dbgBestRet) {
                dbgBestRet = ret;
                dbgBestK = k;
            }
            if (end == SimEnd::StopSearch) {
                break;
            }
            if (anyWave) {
                // v4.6 wave rule: delaying a turn in a flat corridor naturally adds ~2 ticks
                // per tick of delay against the opposite wall, so only buffer when the delayed
                // run clearly clears a spike, saw or corner. A fully safe run needs
                // 2*k+6 extra ticks and ends the search; otherwise keep the best run that
                // gains at least 2*k+10 and beats the previous best by more than 2.
                if (ret >= horizon && ret - base >= k * 2 + 6) {
                    waveBestK = k;
                    waveBestRet = ret;
                    break;
                }
                if (ret >= base + k * 2 + 10 && ret > waveBestRet + 2) {
                    waveBestK = k;
                    waveBestRet = ret;
                    if (ret >= horizon) {
                        break;
                    }
                }
            }
            else if (ret < target) {
                sameCrash(k, ret, base, sameStreak);  // v2.79: log diagnostic only, keep searching
            }
            else if (ret >= target) {
                // v2.63: a delay that only lives 12 ticks longer can still crash later in the same
                // jump (Acheron's first jump: saved, then died on landing). Prefer the smallest
                // delay whose jump lands safely; if none does, keep this one.
                SimEnd full;
                if (ret < horizon && simulateOrbs(layer, p1, p2, dual, k, down, horizon, releaseAfter, horizon, &full) < horizon) {
                    for (int j = k + 1; j <= maxDelay && !overBudget(); ++j) {
                        SimEnd e;
                        int r = simulateOrbs(layer, p1, p2, dual, j, down, horizon, releaseAfter, horizon, &e);
                        if (e == SimEnd::StopSearch) {
                            break;
                        }
                        if (r >= horizon) {
                            *landed = r;
                            return j;
                        }
                    }
                }
                *landed = ret;
                return k;
            }
            if (overBudget()) {
                say("prediction budget hit at +{} ticks", k);
                break;
            }
        }
        if (anyWave && waveBestK > 0) {
            *landed = waveBestRet;
            return waveBestK;
        }
        return 0;
    }

    // v2.75 run check (test bench). Every attempt played from the level start is recorded
    // (the inputs the game got, and where you were on every physics step); the longest one
    // per level is kept. "Check run" replays it on the hidden ghost at the start of your next
    // attempt and reports how long the ghost follows the recording. Run it after an update:
    // if the ghost stops matching much earlier than before, the update changed the physics
    // copy. Moving objects and triggers aren't replayed, so it's a comparison between
    // versions, not a percentage that should reach 100.
    struct BenchRun {
        float startX = 0.f, startY = 0.f, dt = TICK;
        std::vector<std::pair<int, bool>> inputs;
        std::vector<CCPoint> track;
    };
    BenchRun benchLive;
    bool benchRecording = false;
    bool benchNeedStart = false;  // next P1 step is the first of an attempt
    bool benchPending = false;    // "Check run" was pressed
    std::string lastBench;        // last result, for the stats popup

    std::filesystem::path benchFile() {
        return saveDirectory() / "bench" / (memoryKey + ".txt");
    }

    size_t benchSavedTicks() {
        std::ifstream in(benchFile());
        float x, y, dt;
        size_t ticks = 0;
        if (in >> x >> y >> dt >> ticks) {
            return ticks;
        }
        return 0;
    }

    bool benchLoad(BenchRun& r) {
        std::ifstream in(benchFile());
        size_t ticks = 0, inputs = 0;
        if (!(in >> r.startX >> r.startY >> r.dt >> ticks >> inputs)) {
            return false;
        }
        for (size_t i = 0; i < inputs; ++i) {
            int t, d;
            if (!(in >> t >> d)) {
                return false;
            }
            r.inputs.push_back({ t, d != 0 });
        }
        for (size_t i = 0; i < ticks; ++i) {
            float x, y;
            if (!(in >> x >> y)) {
                return false;
            }
            r.track.push_back({ x, y });
        }
        return !r.track.empty();
    }

    void benchStart(PlayLayer* layer, PlayerObject* p1) {
        benchLive = {};
        benchLive.startX = p1->getPosition().x;
        benchLive.startY = p1->getPosition().y;
        benchLive.dt = buf.tickLength;
        // only runs from the level start (no practice checkpoint)
        bool fromCheckpoint = layer->m_isPracticeMode && layer->m_checkpointArray && layer->m_checkpointArray->count() > 0;
        benchRecording = !memoryKey.empty() && !fromCheckpoint;
    }

    void benchInput(bool down) {
        if (benchRecording) {
            benchLive.inputs.push_back({ static_cast<int>(benchLive.track.size()), down });
        }
    }

    void benchStep(PlayerObject* p1) {
        if (benchRecording) {
            benchLive.track.push_back(p1->getPosition());
            if (benchLive.track.size() > 200000) {
                benchRecording = false;
            }
        }
    }

    // end of an attempt: keep it if it's the longest run from the start so far
    // v2.77: the best run is kept in memory and only written when you leave or finish the
    // level; writing it on every new-best death made a hitch right when you died.
    BenchRun benchBest;
    size_t benchBestTicks = 0;   // longest run known for this level (memory or file)
    bool benchBestDirty = false;

    void benchFinish() {
        if (!benchRecording) {
            return;
        }
        benchRecording = false;
        if (benchLive.track.size() < 240 || benchLive.track.size() <= benchBestTicks) {
            return;
        }
        benchBestTicks = benchLive.track.size();
        benchBest = std::move(benchLive);
        benchLive = {};
        benchBestDirty = true;
    }

    void benchFlush() {
        if (!benchBestDirty || memoryKey.empty()) {
            return;
        }
        benchBestDirty = false;
        std::error_code ec;
        std::filesystem::create_directories(benchFile().parent_path(), ec);
        std::ofstream out(benchFile(), std::ios::trunc);
        out << benchBest.startX << ' ' << benchBest.startY << ' ' << benchBest.dt << ' ' << benchBest.track.size() << ' '
            << benchBest.inputs.size() << '\n';
        for (auto const& [t, d] : benchBest.inputs) {
            out << t << ' ' << (d ? 1 : 0) << '\n';
        }
        for (auto const& p : benchBest.track) {
            out << p.x << ' ' << p.y << '\n';
        }
    }

    void benchCheck(PlayLayer* layer, PlayerObject* p1) {
        benchFlush();
        BenchRun r;
        if (!benchLoad(r)) {
            say("run check: no recorded run for this level yet (play one attempt from the start first)");
            return;
        }
        if (std::abs(r.startX - p1->getPosition().x) > 0.5f || std::abs(r.startY - p1->getPosition().y) > 0.5f) {
            say("run check: this attempt doesn't start where the recording did (start from the beginning, no checkpoint)");
            benchPending = true;
            return;
        }
        buf.simulating = true;
        buf.ghostDied = false;
        buf.ghostHitPortal = false;
        buf.haveRealRect = false;
        buf.harmless.clear();
        buf.orbClick = false;  // orbs only through the recorded inputs
        buf.retapAt = -1;
        copyState(buf.ghost1, p1);
        buf.held1 = player_input_state::jumpHeld(p1);
        buf.auto1 = false;
        buf.autoAt1 = -1;
        size_t next = 0;
        int firstOff = -1;
        float maxErr = 0.f;
        int t = 0;
        char const* end = "end of the recording";
        auto clockStart = std::chrono::steady_clock::now();
        for (; t < static_cast<int>(r.track.size()); ++t) {
            while (next < r.inputs.size() && r.inputs[next].first <= t) {
                pressGhost(buf.ghost1, r.inputs[next].second);
                ++next;
            }
            buf.simTick = t;
            advanceGhost(buf.ghost1, r.dt);
            releaseAutoClicks();
            if (!buf.ghostDied) {
                checkGhost(layer, buf.ghost1, r.dt);
            }
            if (buf.ghostDied) {
                end = "the ghost died";
                break;
            }
            if (buf.ghostHitPortal) {
                end = "a mode portal (predictions stop there)";
                break;
            }
            auto g = buf.ghost1->getPosition();
            float err = std::hypot(g.x - r.track[t].x, g.y - r.track[t].y);
            maxErr = std::max(maxErr, err);
            if (err > 3.f && firstOff < 0) {
                firstOff = t;
            }
        }
        restoreObjects();
        if (!movers.empty()) {
            // Ring/dash scale restoration can dirty collision caches. Restore
            // borrowed motion geometry LAST so those setters cannot dirty the
            // exact rect/OBB/offset snapshot we are returning to the real game.
            placeMovers(0);
        }
        buf.ghost1->stopAllActions();
        buf.simulating = false;
        buf.orbClick = buf.assumeOrbs;
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clockStart).count();
        int matched = firstOff < 0 ? t : firstOff;
        lastBench = fmt::format("{}/{} steps ({:.0f}%) match, stopped at {}", matched, r.track.size(),
            100.0 * matched / r.track.size(), end);
        say("run check: {} | max error {:.1f}u{} | {:.0f} ms", lastBench, maxErr,
            std::abs(r.dt - buf.tickLength) > 1e-4f ? " | recorded at another frame rate" : "", ms);
        std::error_code ec;
        std::filesystem::create_directories(saveDirectory(), ec);
        std::ofstream(saveDirectory() / "run-check-results.txt", std::ios::app)
            << Mod::get()->getVersion().toVString() << ' ' << memoryKey << ": " << lastBench << '\n';
    }

    // v2.65 live path (F10): between clicks the path keeps updating (v2.70: 20 times a second):
    // blue = where you go if you do nothing, yellow = where a click right now takes you.
    // After a click, that click's path (red / green) stays up briefly first.
    void livePath(PlayLayer* layer, PlayerObject* p1) {
        if (buf.temporaryBypass || !buf.showPath || buf.perfMode || !buf.pathNode || !buf.ghost1 || buf.simulating || p1->m_isDead || layer->m_isPlatformer) {
            return;
        }
        if (tickCount < buf.pathHoldUntil || !buf.queue.empty() || tickCount % st(12) != 0) {
            return;
        }
        bool twoPlayer = layer->m_level && layer->m_level->m_twoPlayerMode;
        bool dual = !twoPlayer && layer->m_gameState.m_isDualMode && layer->m_player2;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        bool wave = p1->m_isDart || (p2 && p2->m_isDart);
        bool ship = p1->m_isShip || (p2 && p2->m_isShip);
        bool flyer = isFlying(p1) || (p2 && isFlying(p2));
        bool mini = (p1->m_isDart && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);
        int horizon = wave ? fullWaveHorizon(mini) : (flyer ? fullFlyerHorizon() : st(std::clamp(buf.groundHorizon, 48, 240)));
        bool down = !buf.appliedInput;
        int releaseAfter = down && !wave && !ship ? holdEstimate() : -1;

        buf.pathNode->clear();
        bool idleDied = false;
        buf.skipPress = true;
        auto idle = recordRun(layer, p1, p2, dual, 0, down, horizon, -1, &idleDied);
        buf.skipPress = false;
        drawPath(idle, 0, { 0.45f, 0.7f, 1.f, 0.6f }, idleDied);
        bool clickDied = false;
        auto click = recordRun(layer, p1, p2, dual, 0, down, horizon, releaseAfter, &clickDied);
        drawPath(click, 0, { 1.f, 0.85f, 0.3f, 0.85f }, clickDied);
    }

    void queueInput(int ticks, bool down) {
        buf.queue.push_back({ ticks, down });
    }

    // v2.51 practice stats: every save (or, in training, every input that would have been
    // saved) is how early you were, in 240/s ticks.
    struct Stats {
        int saves = 0;
        int earlySum = 0;
        int attempts = 0;            // attempts that had at least one save
        std::map<int, int> savesAt;  // level percent -> saves there
    };
    Stats attemptStats;
    Stats sessionStats;
    std::string statsKey;

    void noteSave(PlayLayer* layer, int ticks) {
        int t = static_cast<int>(std::lround(ticks / stepScale()));
        int pct = std::clamp(static_cast<int>(layer->getCurrentPercent()), 0, 100);
        for (auto* s : { &attemptStats, &sessionStats }) {
            ++s->saves;
            s->earlySum += t;
            ++s->savesAt[pct];
        }
        // v2.56: a ding for every real save (training mode shows its hint instead)
        if (buf.saveDing && !buf.train) {
            FMODAudioEngine::sharedEngine()->playEffect("counter003.ogg");
        }
    }

    std::string attemptSummary() {
        auto const& a = attemptStats;
        return fmt::format("{} {} | avg {:.1f}t ({:.2f}f) early", a.saves, buf.train ? (a.saves == 1 ? "early click" : "early clicks")
            : (a.saves == 1 ? "save" : "saves"), static_cast<double>(a.earlySum) / a.saves, a.earlySum * TICK / a.saves);
    }

    // At the end of an attempt (death, restart or level complete).
    // v2.52: logged to the console only (no popup after a death)
    void endAttempt() {
        if (attemptStats.saves > 0) {
            ++sessionStats.attempts;
            say("attempt: {}", attemptSummary());
        }
        attemptStats = {};
    }

    // v2.51 training mode: the input goes through untouched, and you're told how early it was.
    bool trainInstead(PlayLayer* layer, int ticks, bool down, char const* what) {
        if (!buf.train) {
            return false;
        }
        noteSave(layer, ticks);
        say("TRAIN {} {}: {}t ({:g}f) early{}", what, down ? "press" : "release", ticks, ticks * TICK, motionEstimateNote());
        if (buf.hintLabel) {
            buf.hintLabel->setString(fmt::format("{} {:g}f early", down ? "click" : "release", ticks * TICK).c_str());
            buf.hintLabel->stopAllActions();
            buf.hintLabel->setOpacity(230);
            buf.hintLabel->setScale(0.5f);
            buf.hintLabel->runAction(CCSequence::create(CCEaseBackOut::create(CCScaleTo::create(0.12f, 0.6f)), CCDelayTime::create(0.5f),
                CCFadeOut::create(0.4f), nullptr));
        }
        return true;
    }

    // Returns no value when ordinary predictive buffering should handle the edge.
    // A guide consumes ONLY the next recorded edge, in order; it never scans ahead
    // for a convenient same-direction click and never generates an absent release.
    std::optional<bool> interceptReplayGuide(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,
        bool down, float midTick, bool anyWave, bool mini) {
        MotionForecastScope strictMotion;
        auto passAndPause = [&](std::string reason) -> std::optional<bool> {
            stopReplayGuide(layer, std::move(reason), true, false);
            buf.appliedInput = down;
            return false;
        };
        if (!replayGuideContext(layer) || !replayGuide.cursor.running) {
            // A mode/setting can change between update() and a physical edge.
            // Never append relative ordinary/correction events to absolute targets.
            if (hasGuidedQueue()) return passAndPause("Guided delivery context changed");
            return std::nullopt;
        }
        if (!replayGuide.clock.ready)
            return passAndPause("Input arrived before the replay clock was verified; restart to re-arm");
        if (!replay_guide_policy::ratesMatch(replayGuide.replay->tps, replayGuide.clock.tps))
            return passAndPause("Game TPS differs from the recording");
        auto const& inputs = replayGuide.replay->inputs;
        double unit = replay_guide_policy::unitsPerStep(replayGuide.clockMode);
        double step = unit * replayGuide.clock.stepFrames;
        if (!(step >= 0.25 && step <= 16.0)) return passAndPause("Unverified native step size");
        double now = replayFrame(layer) + midTick * step;
        int cap = st(buf.ticksAll);
        if (buf.lowLatency) cap = std::min(cap, st(4));
        // Guided edges obey the F6 stage, including releases. They are never
        // silently shifted further by an orb-search or queued-rhythm heuristic.
        auto match = replayGuide.cursor.match(inputs, now, replayGuide.offset, down, cap * step, unit);
        using Kind = replay_guide_policy::MatchKind;
        if (match.kind == Kind::Finished) {
            stopReplayGuide(layer, "End of recorded inputs", false, false);
            return std::nullopt;
        }
        if (match.kind == Kind::Mismatch) return passAndPause("Physical edge differs from the next recorded edge");
        if (match.kind == Kind::Missed) return passAndPause("Recorded edge was already missed; late inputs cannot be rewound");
        if (match.kind == Kind::TooEarly) return passAndPause("Input is earlier than the configured buffering window");
        if (match.kind != Kind::Delay && match.kind != Kind::Immediate) return std::nullopt;
        if (buf.queue.size() >= 1024) return passAndPause("Pending physical-input limit reached");
        if (match.kind == Kind::Immediate) {
            replayGuide.cursor.consume(match);
            if (hasGuidedQueue()) {
                buf.queue.push_back({ 0, down, match.target, match.index });
                return true; // preserve the previous physical edge, including same-frame taps
            }
            buf.appliedInput = down;
            return false;
        }

        replay_guide_policy::Forecast forecast { inputs, hasGuidedQueue() ? buf.queue.front().guideIndex : match.index,
            replayGuide.offset, now, step, buf.firstStep };
        int delay = forecast.delayFor(match.target);
        if (std::abs(forecast.frameAt(delay) - match.target) > 0.0001)
            return passAndPause("Recorded substep is not reachable at the current native step size");
        int horizon = std::max(st(240), anyWave ? fullWaveHorizon(mini) :
            (isFlying(p1) || (p2 && isFlying(p2))) ? fullFlyerHorizon() : st(std::clamp(buf.groundHorizon, 48, 240)));
        // Look through at least the following recorded press when it is nearby:
        // a harmless landing before that press is not the end of the route.
        for (size_t i = match.index + 1; i < inputs.size(); ++i) {
            if (inputs[i].down) {
                auto until = static_cast<double>(inputs[i].frame) + replayGuide.offset - match.target;
                int future = static_cast<int>(std::ceil(std::clamp(until / step, 0.0, static_cast<double>(st(480)))));
                horizon = std::max(horizon, std::min(st(480), future + st(LOOKAHEAD_TAIL)));
                break;
            }
        }
        struct PredictionScope {
            bool skip = buf.skipPress;
            bool track = buf.trackMovers;
            ~PredictionScope() { guidePrediction.reset(); buf.skipPress = skip; buf.trackMovers = track; }
        } scope;
        guidePrediction = GuidePrediction { forecast, clickStart +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(buf.budgetMs)) };
        buf.skipPress = false;
        buf.sawMover = false;
        buf.trackMovers = buf.avoidMovers || buf.predictMovers;
        SimEnd end;
        int ret = simulate(layer, p1, p2, dual, delay, down, horizon, -1, horizon, &end);
        bool portal = buf.ghostHitPortal;
        if (end == SimEnd::StopSearch || ret < horizon)
            return passAndPause("Recorded timing did not clear the reachable forecast (or prediction budget)");
        if (buf.avoidMovers && buf.sawMover)
            return passAndPause("Moving-object guard rejected this forecast");
        if (trainInstead(layer, delay, down, "GDR2")) {
            replayGuide.cursor.consume(match);
            buf.appliedInput = down;
            return false;
        }
        replayGuide.cursor.consume(match);
        // No rhythm shift, fake tap length, learned timing, or automatic release:
        // each press AND release has its own absolute target and physical source.
        buf.shift = buf.releaseShift = 0;
        buf.orbQueue = false;
        buf.orbPending.clear();
        buf.queue.push_back({ delay, down, match.target, match.index });
        noteSave(layer, delay);
        say("GDR2 {} -> frame {:.1f} (+{}t){}", down ? "press" : "release", match.target, delay,
            portal ? " (forecast ends at unsupported portal)" : " (recorded future inputs forecast)");
        return true;
    }

    // v2.51 per-level settings: your switches (v2.59: not the stage, not low latency) are remembered for each level and
    // come back when you open it again. Outside a level (and in levels you haven't changed
    // anything in) the normal settings apply.
    constexpr char const* PROFILE_KEYS[] = { "robust-saves", "orb-align", "orb-timing", "level-memory",
        "more-time-death-spots", "ship-buffer", "ufo-smart", "ball-smart", "swing-smart", "cbf-sync", "predict-moving-objects",
        "training-mode", "manual-route" };

    struct Globals {
        bool have = false;
        std::vector<bool> values;
    } globals;

    std::string profileKey() {
        return memoryKey.empty() ? std::string() : "profile-" + memoryKey;
    }

    void saveProfile() {
        if (!buf.perLevel || profileKey().empty() || !globals.have) {
            return;
        }
        auto v = matjson::Value::object();
        for (auto* key : PROFILE_KEYS) {
            v[key] = Mod::get()->getSettingValue<bool>(key);
        }
        Mod::get()->setSavedValue(profileKey(), v);
    }

    void restoreGlobals() {
        if (!globals.have) {
            return;
        }
        auto* mod = Mod::get();
        for (size_t i = 0; i < std::size(PROFILE_KEYS); ++i) {
            mod->setSettingValue<bool>(PROFILE_KEYS[i], globals.values[i]);
        }
        globals = {};
        mod->setSavedValue("profile-globals", matjson::Value(nullptr));
        readSettings();
        applyStage();
    }

    void loadProfile() {
        if (!buf.perLevel || profileKey().empty()) {
            return;
        }
        auto* mod = Mod::get();
        globals.have = true;
        globals.values.clear();
        auto backup = matjson::Value::object();
        for (auto* key : PROFILE_KEYS) {
            bool value = mod->getSettingValue<bool>(key);
            globals.values.push_back(value);
            backup[key] = value;
        }
        // kept until the level is left, so a crash mid-level can't leave level settings behind
        mod->setSavedValue("profile-globals", backup);
        if (!mod->hasSavedValue(profileKey())) {
            return;
        }
        auto v = mod->getSavedValue<matjson::Value>(profileKey());
        if (!v.isObject()) {
            return;
        }
        for (auto* key : PROFILE_KEYS) {
            if (v.contains(key)) {
                mod->setSettingValue<bool>(key, v[key].asBool().unwrapOr(mod->getSettingValue<bool>(key)));
            }
        }
        readSettings();
        applyStage();
        say("level settings loaded: {}", stageText());
    }

    // Settings a crash left behind are put back when the game starts.
    void recoverGlobals() {
        auto* mod = Mod::get();
        if (!mod->hasSavedValue("profile-globals")) {
            return;
        }
        auto v = mod->getSavedValue<matjson::Value>("profile-globals");
        if (!v.isObject()) {
            return;
        }
        for (auto* key : PROFILE_KEYS) {
            if (v.contains(key)) {
                mod->setSettingValue<bool>(key, v[key].asBool().unwrapOr(mod->getSettingValue<bool>(key)));
            }
        }
        mod->setSavedValue("profile-globals", matjson::Value(nullptr));
    }

    // v2.51 death heatmap: red marks on the progress bar where level memory saw you die,
    // brighter where you die more.
    void refreshHeatmap() {
        auto* layer = GameManager::get()->m_playLayer;
        if (!buf.heatNode || !layer || !layer->m_progressBar) {
            return;
        }
        buf.heatNode->clear();
        float length = layer->m_levelLength;
        if (!buf.heatmap || length <= 0.f) {
            return;
        }
        auto size = layer->m_progressBar->getContentSize();
        uint32_t most = 0;
        for (auto const& [slice, spot] : memory) {
            most = std::max(most, spot.deaths);
        }
        if (most == 0) {
            return;
        }
        for (auto const& [slice, spot] : memory) {
            if (spot.deaths == 0) {
                continue;
            }
            float pct = std::clamp((slice + 0.5f) * SLICE / length, 0.f, 1.f);
            float x = 2.f + pct * (size.width - 4.f);
            float heat = static_cast<float>(spot.deaths) / most;
            buf.heatNode->drawSegment({ x, 2.f }, { x, size.height - 2.f }, 0.7f, { 1.f, 0.35f + 0.3f * (1.f - heat), 0.55f, 0.35f + 0.6f * heat });
        }
    }

    // v2.51 stats popup text
    std::string statsText() {
        auto const& s = sessionStats;
        std::string text;
        if (s.saves == 0) {
            text += "No early clicks yet this session.\n";
        }
        else {
            text += fmt::format("<cp>{}</c> {} in <cp>{}</c> attempts, on average <cp>{:.1f}t</c> ({:.2f}f) early.\n",
                s.saves, buf.train ? "early clicks" : "saves", s.attempts, static_cast<double>(s.earlySum) / s.saves, s.earlySum * TICK / s.saves);
            std::vector<std::pair<int, int>> spots(s.savesAt.begin(), s.savesAt.end());
            std::sort(spots.begin(), spots.end(), [](auto const& a, auto const& b) { return a.second > b.second; });
            text += "Most early clicks at:";
            for (size_t i = 0; i < std::min<size_t>(3, spots.size()); ++i) {
                text += fmt::format(" <cy>{}%</c> ({}x)", spots[i].first, spots[i].second);
            }
            text += "\n";
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && layer->m_levelLength > 0.f) {
            std::map<int, uint32_t> deathsAt;
            for (auto const& [slice, spot] : memory) {
                if (spot.deaths > 0) {
                    deathsAt[std::clamp(static_cast<int>((slice + 0.5f) * SLICE / layer->m_levelLength * 100.f), 0, 100)] += spot.deaths;
                }
            }
            std::vector<std::pair<int, uint32_t>> spots(deathsAt.begin(), deathsAt.end());
            std::sort(spots.begin(), spots.end(), [](auto const& a, auto const& b) { return a.second > b.second; });
            if (!spots.empty()) {
                text += "Most deaths at:";
                for (size_t i = 0; i < std::min<size_t>(3, spots.size()); ++i) {
                    text += fmt::format(" <cr>{}%</c> ({}x)", spots[i].first, spots[i].second);
                }
                text += "\n";
            }
        }
        if (!lastBench.empty()) {
            text += "Run check: " + lastBench + "\n";
        }
        return text;
    }

    // Predict both sides of a queued wave/ship zigzag. Either a press or release
    // can be the first turn; the next turn may need to be delayed to clear a corner.
    // Robot keeps the original press-then-release behaviour.
    bool rescueQueuedTurn(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, bool anyWave, bool anyShip, bool mini,
        int early, bool down) {
        bool anyRobot = p1->m_isRobot || (p2 && p2->m_isRobot);
        if (buf.queue.empty() || !wave_rescue_policy::canRescue(static_cast<int>(buf.queue.size()),
                buf.queue.front().down, down, anyWave, anyShip, anyRobot)) {
            return false;
        }
        // A mode/teleport portal normally ends a simulation as "safe". That is
        // not proof that the queued second input fired, so count only observed ticks.
        PortalSafetyGuard portalSafetyGuard;
        bool firstDown = buf.queue.front().down;
        bool flyer = anyWave || anyShip;
        int firstIn = std::max(0, buf.queue.front().ticksLeft);
        int naturalIn = std::max({ buf.shift - early, firstIn, 0 });
        int naturalInterval = naturalIn - firstIn;
        int cap = st(buf.ticksAll);
        if (buf.lowLatency) {
            cap = std::min(cap, st(4));
        }
        if (cap <= 0) {
            return false;
        }
        int baseHorizon = flyer ? fullFlyerHorizon() : st(std::clamp(buf.groundHorizon, 48, 240));
        if (anyWave) {
            baseHorizon = fullWaveHorizon(mini);
        }
        int clearance = st(20);
        auto horizonFor = [&](int interval) {
            // The old fixed horizon could end before the second turn even happened,
            // or immediately afterwards, and incorrectly call that a safe rescue.
            return wave_rescue_policy::lookahead(baseHorizon, interval, clearance);
        };
        auto accepted = [&](int interval, int ret, int horizon) {
            return flyer ? wave_rescue_policy::clearsNextTurn(buf.secondInputFired, ret, interval, clearance)
                         : (buf.secondInputFired && ret >= horizon);
        };

        int naturalHorizon = horizonFor(naturalInterval);
        SimEnd end;
        int natural = simulateOrbs(layer, p1, p2, dual, firstIn, firstDown, naturalHorizon, naturalInterval, naturalHorizon, &end);
        if (end == SimEnd::StopSearch || wave_rescue_policy::diedBeforeNextTurn(natural, naturalInterval) || accepted(naturalInterval, natural, naturalHorizon)) {
            return false;
        }

        int foundInterval = -1;
        int foundRet = 0;
        for (int interval = naturalInterval + 1; interval <= naturalInterval + cap; ++interval) {
            if (clickMs() > buf.budgetMs) {
                if (buf.explain) {
                    say("queued turn: prediction budget hit at {}t", interval);
                }
                break;
            }
            int horizon = horizonFor(interval);
            SimEnd e;
            int ret = simulateOrbs(layer, p1, p2, dual, firstIn, firstDown, horizon, interval, horizon, &e);
            if (e == SimEnd::StopSearch || wave_rescue_policy::diedBeforeNextTurn(ret, interval)) {
                break;  // the ghost died before this second turn could affect it
            }
            if (accepted(interval, ret, horizon)) {
                foundInterval = interval;
                foundRet = ret;
                break;
            }
        }
        if (foundInterval < 0) {
            return false;
        }
        int extra = foundInterval - naturalInterval;
        if (buf.avoidMovers) {
            SimEnd e;
            buf.sawMover = false;
            buf.trackMovers = true;
            int horizon = horizonFor(foundInterval);
            simulateOrbs(layer, p1, p2, dual, firstIn, firstDown, horizon, foundInterval, horizon, &e);
            buf.trackMovers = false;
            if (buf.sawMover) {
                if (buf.explain) {
                    say("queued turn +{}t skipped: moving objects ahead", extra);
                }
                return false;
            }
        }
        if (trainInstead(layer, extra, down, "queued")) {
            return false;
        }
        noteSave(layer, extra);
        say("{} queued {} +{}t ({:g}f): turn {}t after first, {}t clear{}", motionForecast.limited ? "BUFFERED" : "SAVED",
            down ? "press" : "release", extra, extra * TICK, foundInterval, std::max(0, foundRet - foundInterval), motionEstimateNote());
        buf.shift += extra;
        queueInput(firstIn + foundInterval, down);
        return true;
    }

    // Ordinary tap corrections must not sit behind an older, unresolved tap.
    // A release still finishes its first buffered press; the NEXT physical press
    // takes over. Continuous-control modes and GDR2 keep ordered timing instead.
    std::optional<bool> interceptCorrection(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,
        bool down, bool previouslyHeld) {
        if (buf.manualGroundBlocked) {
            if (down && previouslyHeld) return true; // not a fresh physical edge
            buf.manualGroundBlocked = false;
            if (!down) { buf.appliedInput = false; return false; }
        }
        if (!manual_route_policy::tapModes(p1, p2, dual)) {
            buf.correctionQuiet = 0;
            return std::nullopt;
        }
        if (hasGuidedQueue()) return std::nullopt;
        bool takesOver = manual_route_policy::supersedesTap(buf.queue, down, previouslyHeld, true);
        if (takesOver) {
            auto canceled = buf.queue.size();
            // This release already came from the player. Deliver only what is
            // necessary to re-arm the NEW press, never drain/replay canceled taps.
            bool rearm = buf.appliedInput;
            resetPending();
            pending = {};
            drift.active = false;
            buf.autoReleased = buf.autoDash = false;
            buf.rapid = 0;
            buf.sinceInput = 0;
            buf.correctionQuiet = st(manual_route_policy::CORRECTION_QUIET);
            if (rearm) sendButton(layer, false);
            say("manual correction: canceled {} pending edge(s); new press passed now", canceled);
        }
        if (buf.correctionQuiet > 0) {
            if (down != previouslyHeld) buf.correctionQuiet = st(manual_route_policy::CORRECTION_QUIET);
            buf.appliedInput = down;
            return false;
        }
        if (!down && buf.queue.empty()) {
            // Once a discrete press has FIRED, its old delay must not keep the
            // player holding through an unwanted extra orb/ground activation.
            buf.releaseShift = 0;
            buf.appliedInput = false;
            return false;
        }
        return std::nullopt;
    }

    void manualRouteChanged() {
        // Changing route policy cannot leave an older policy's delay in flight.
        // Initial/restoring layers still install their own buttons themselves.
        resetPending();
        buf.autoReleased = buf.autoDash = false;
        buf.rapid = buf.shipTapStreak = 0;
        buf.shipStraight = false;
        buf.sinceInput = 999;
        pending = {};
        drift.active = false;
        auto* manager = GameManager::get();
        auto* layer = manager ? manager->m_playLayer : nullptr;
        if (buf.restoreDepth == 0 && !buf.simulating && !buf.injecting && layer && layer->m_player1 &&
            !layer->m_player1->m_isDead && buf.appliedInput != buf.realInput)
            sendButton(layer, buf.realInput);
    }

    // Opt-in route protection for discrete tap modes. Without a route recording,
    // an off-orb/airborne click does not identify which future orb to use. Leave
    // it alone. Only an imminently dying ground press may be delayed, and only
    // while both players stay on the ground until that same press can fire.
    std::optional<bool> interceptManualRoute(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,
        bool down, int early) {
        MotionForecastScope strictMotion;
        if (!buf.manualRoute || !manual_route_policy::tapModes(p1, p2, dual)) return std::nullopt;
        auto pass = [&]() -> std::optional<bool> {
            if (buf.explain) say("pass {}: memory-route priority keeps physical timing", down ? "press" : "release");
            buf.appliedInput = down;
            return false;
        };
        if (!buf.queue.empty()) {
            // Preserve one early tap's release. A subsequent press is handled by
            // interceptCorrection before it can reach this queueing path.
            if (buf.queue.back().down != down)
                queueInput(std::max({0, buf.shift - early, buf.queue.back().ticksLeft}), down);
            return true;
        }
        buf.releaseShift = 0;
        if (!down || buf.appliedInput || !p1->m_isOnGround || p1->m_controlsDisabled || firstContactOrb(p1) ||
            (dual && (!p2->m_isOnGround || p2->m_controlsDisabled || firstContactOrb(p2)))) return pass();
        int cap = st(buf.ticksAll);
        if (buf.lowLatency) cap = std::min(cap, st(4));
        if (cap <= 0 || !buf.ghost1 || (dual && !buf.ghost2)) return pass();
        int horizon = st(std::clamp(buf.groundHorizon, 48, 240)) + st(LOOKAHEAD_TAIL);
        PortalSafetyGuard portalGuard;
        struct PredictionScope {
            std::optional<ManualRoutePrediction> previous = manualRoutePrediction;
            bool skip = buf.skipPress, track = buf.trackMovers;
            float shift = buf.ghostShiftX;
            ~PredictionScope() {
                manualRoutePrediction = previous;
                buf.skipPress = skip; buf.trackMovers = track; buf.ghostShiftX = shift;
            }
        } scope;
        manualRoutePrediction = ManualRoutePrediction { clickStart +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(buf.budgetMs)) };
        buf.skipPress = false;
        buf.trackMovers = buf.avoidMovers || buf.predictMovers;
        buf.sawMover = false;
        SimEnd end;
        int base = simulate(layer, p1, p2, dual, 0, true, horizon, -1, horizon, &end);
        // A later death may need another intentional click, not a different route.
        // Nominally surviving inputs are NEVER re-searched for a larger margin.
        if (!buf.ghostDied || buf.ghostHitPortal || end == SimEnd::StopSearch ||
            base > st(manual_route_policy::IMMINENT_DANGER)) return pass();
        float shift = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
        int saved = 0;
        for (int k = 1; k <= cap && clickMs() < buf.budgetMs; ++k) {
            int ret = simulate(layer, p1, p2, dual, k, true, horizon, -1, horizon, &end);
            if (end == SimEnd::StopSearch) break;
            if (ret < horizon || buf.ghostDied || buf.ghostHitPortal) continue;
            bool accepted = true;
            if (buf.robustSaves) {
                for (float off : {shift, -shift}) {
                    if (clickMs() >= buf.budgetMs) { accepted = false; break; }
                    buf.ghostShiftX = off;
                    int marginRet = simulate(layer, p1, p2, dual, k, true, horizon, -1, horizon, &end);
                    buf.ghostShiftX = scope.shift;
                    if (marginRet < horizon || buf.ghostDied || buf.ghostHitPortal || end == SimEnd::StopSearch) {
                        accepted = false;
                        break;
                    }
                }
            }
            if (accepted && clickMs() < buf.budgetMs && !(buf.avoidMovers && buf.sawMover)) {
                saved = k;
                break;
            }
        }
        if (saved == 0) return pass(); // no activation-only, late-death or fragile fallback
        if (trainInstead(layer, saved, true, "manual route")) return pass();
        noteSave(layer, saved);
        say("MANUAL ROUTE ground press +{}t: {}->{}t, no future clicks assumed", saved, base, horizon);
        decided(layer, p1, p2, dual, saved, true, horizon, -1);
        buf.shift = saved;
        buf.orbQueue = false;
        buf.orbPending.clear();
        queueInput(saved - early, true);
        buf.queue.back().manualGround = true;
        return true;
    }

    void setTemporaryBypass(PlayLayer* layer, bool active, bool synchronize = true) {
        if (!input_override_policy::setActive(buf, active)) {
            return;
        }
        replayGuide.cursor.suspend("Restart to re-arm");
        pending = {};
        forgetPress();
        drift.active = false;
        if (synchronize && layer && layer->m_player1 && !layer->m_player1->m_isDead &&
            buf.appliedInput != buf.realInput) {
            sendButton(layer, buf.realInput);
        }
    }

    bool intercept(GJBaseGameLayer* self, bool down, bool isPlayer1) {
        clickStart = std::chrono::steady_clock::now();
        clickBudget();
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer || buf.restoreDepth > 0) {
            return false;
        }

        auto* level = layer->m_level;
        bool twoPlayer = level && level->m_twoPlayerMode;
        // v2.55: a P2-side input in a two-player level only steers Player 2 while dual mode is
        // on; before that it moves Player 1 (Relief's wave parts), so it's buffered like a P1 input.
        if (twoPlayer && !isPlayer1 && layer->m_gameState.m_isDualMode) {
            return false;
        }
        // In two-player levels P2 is someone else: never simulate P1's input on it.
        bool dual = !twoPlayer && layer->m_gameState.m_isDualMode && layer->m_player2;

        // Also sample here: CBF can deliver a click before the next P1 update,
        // and a missed key-up / focus loss must never leave the override latched.
        setTemporaryBypass(layer, bypassKeyDown(), false);
        buf.isPlayer1 = isPlayer1;
        bool previouslyHeld = buf.realInput;
        buf.realInput = down;
        buf.shipStraight = false;
        if (buf.temporaryBypass) {
            buf.appliedInput = down;
            return false;
        }
        if (buf.autoReleased) {
            // the game already let go for you: your real release has nothing left to do
            buf.autoReleased = false;
            buf.autoDash = false;
            if (!down) {
                return true;
            }
        }
        if (!buf.enabled) {
            buf.appliedInput = down;
            return false;
        }
        if (buf.practiceOnly && !layer->m_isPracticeMode) {
            buf.appliedInput = down;
            return false;
        }
        // v2.4: the ghost never presses left/right, so platformer predictions are meaningless.
        if (layer->m_isPlatformer) {
            buf.appliedInput = down;
            return false;
        }

        auto* p1 = self->m_player1;
        auto* p2 = dual ? layer->m_player2 : nullptr;

        // v2.18 Click Between Frames: a click that arrives in the middle of P1's physics step
        // landed `midTick` of the way through the tick (measured from how far P1 has moved
        // since the tick started). The ghost then starts with the rest of that tick, and
        // delayed inputs are queued one tick sooner, because the game's next tick boundary
        // is already the ghost's tick 1.
        float midTick = 0.f;
        if (buf.cbfSync && buf.inRealUpdate && p1 && std::abs(buf.tickDx) > 0.01f) {
            midTick = std::clamp((p1->getPosition().x - buf.tickStartX) / buf.tickDx, 0.f, 0.999f);
        }
        buf.firstStep = 1.f - midTick;
        struct FirstStepReset {
            ~FirstStepReset() {
                buf.firstStep = 1.f;
            }
        } firstStepReset;
        int early = midTick > 0.f ? 1 : 0;
        invalidateMovingPrediction(); // another CBF input can share the same tick/phase

        bool anyShip = p1 && (p1->m_isShip || (p2 && p2->m_isShip));
        if (!p1 || p1->m_isDead || (anyShip && !buf.shipBuffer)) {
            resetPending();
            buf.appliedInput = down;
            return false;
        }

        bool guideWave = p1->m_isDart || (p2 && p2->m_isDart);
        bool guideMini = (p1->m_isDart && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);
        if (auto guided = interceptReplayGuide(layer, p1, p2, dual, down, midTick, guideWave, guideMini))
            return *guided;

        if (auto correction = interceptCorrection(layer, p1, p2, dual, down, previouslyHeld))
            return *correction;
        if (auto manual = interceptManualRoute(layer, p1, p2, dual, down, early))
            return *manual;

        // Ordinary buffering is timing assistance for THIS physical edge. Missing
        // world coverage lowers confidence; it must not disable buffering. This
        // scope is deliberately AFTER guide/correction/manual-route precedence.
        MotionForecastScope ordinaryMotion(true);

        if (down && buf.queue.empty()) {
            buf.releaseShift = 0;
        }

        // A real press while touching an orb belongs to the player, even if the
        // prediction thinks the resulting trajectory is unsafe. Do not retime it
        // to a different orb. Pending input sequences must stay ordered, however.
        bool touchingOrb = (p1->m_touchingRings && p1->m_touchingRings->count() > 0) ||
            (p2 && p2->m_touchingRings && p2->m_touchingRings->count() > 0);
        // v2.95: on the ground a press is a JUMP, so an orb you are standing in never fires -
        // unless "also from the ground" is on. With it off, a ground press went straight to the
        // game through passOrbPress below and the jump into the obstacle was never predicted at
        // all (the "it won't even let me click it" case). Such a press now goes through orb
        // alignment when the jump is a death, so it is held until the ghost is inside the orb.
        bool groundedOnOrb = touchingOrb && p1->m_isOnGround && (!p2 || p2->m_isOnGround) && !buf.orbAlignGround;
        // v2.86: "Orb timing" used to do nothing at all for the clicks that actually hit
        // an orb: a press made inside an orb was always passed straight to the game, so
        // neither the window nor the timing setting could change an orb click. With orb
        // timing on, that press now goes through alignOrb like any other and is only moved
        // when a tick inside the same orb lives longer (see the fallback below).
        // v2.94: ship included - a ship orb click was never checked or re-timed, so frame
        // perfect ship orb clicks (the whole point of ship buffering) were passed through.
        bool orbRetime = down && touchingOrb && buf.queue.empty() && buf.smart && buf.orbAlign && buf.orbTiming &&
            !p1->m_isDart && !(p2 && p2->m_isDart) &&
            (p1->m_isOnGround && (!p2 || p2->m_isOnGround) ? buf.orbAlignGround : true);
        if (prediction_policy::passOrbPress(down, touchingOrb && !groundedOnOrb, buf.queue.empty(), orbRetime)) {
            buf.appliedInput = true;
            if (buf.explain) {
                say("pass press: touching an orb (player's timing)");
            }
            return false;
        }

        bool p1Wave = p1->m_isDart;
        bool anyWave = p1Wave || (p2 && p2->m_isDart);
        bool mini = (p1Wave && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);

        // v2.84: three or more alternating ship taps, each within 24 ticks (6f) of
        // the last, is a straight-fly rhythm. Those taps are the whole point of ship
        // buffering, so they are recognised before (and exempt from) the spam guard.
        if (anyShip && !anyWave) {
            bool alternating = buf.shipTapStreak > 0 && down != buf.lastShipTapDown && buf.sinceInput <= st(24);
            buf.shipTapStreak = alternating ? buf.shipTapStreak + 1 : 1;
            buf.lastShipTapDown = down;
            buf.shipStraight = buf.shipTapStreak >= 3;
        }
        else {
            buf.shipTapStreak = 0;
        }

        // Wave spam: don't fight fast inputs. Counted for every input, including ones made
        // while a delayed input is waiting (v2.5.1 skipped those, so a spam that started
        // with a buffered click never reached the streak and its taps got collapsed).
        // Once the streak is reached, new inputs normally pass through until you pause.
        // Default wave rules preserve an existing queued rhythm instead of collapsing it.
        // v2.94: cube-style wave is never bypassed by the spam guard - passing fast wave clicks
        // straight to the game is exactly the "my frame perfects do nothing" report on
        // spam-heavy levels (Tidal Wave). Only the old v4.6 rules keep that pass-through, and
        // with a longer streak than before.
        bool waveSpamRules = anyWave && buf.waveV46;
        // v2.44: ship is steered by feathering, so it gets its own, much shorter spam gap;
        // otherwise nearly every ship input counted as spam and was never buffered.
        int spamGap = st(anyShip && !anyWave ? std::clamp(buf.shipSpamGap, 2, 40) : std::clamp(buf.spamGap, 4, 40));
        if (waveSpamRules) {
            // Keep tight inverted zigzags buffered instead of mistaking them for spam.
            spamGap = prediction_policy::waveSpamGap(spamGap, prediction_policy::invertedWave(p1, p2, dual), st(6));
        }
        if (buf.sinceInput < spamGap) {
            ++buf.rapid;
        }
        else {
            buf.rapid = 0;
        }
        buf.sinceInput = 0;
        bool anyUfo = p1->m_isBird || (p2 && p2->m_isBird);
        bool anyBall = p1->m_isBall || (p2 && p2->m_isBall);
        bool anySwing = p1->m_isSwing || (p2 && p2->m_isSwing);
        // v2.94: ship taps are NEVER spam (that guard passed fast ship inputs straight to the
        // game, which is why ship buffering ate your flicks); v4.6 wave gets a longer streak.
        int streakLimit = prediction_policy::spamStreak(waveSpamRules, SPAM_STREAK);
        bool bufferOrbPress = prediction_policy::orbSpamExempt(down, touchingOrb, buf.smart && buf.orbAlign && !anyWave,
            buf.orbQueue && !buf.queue.empty());
        if ((waveSpamRules || (anyUfo && buf.ufoSmart) || (anyBall && buf.ballSmart) || (anySwing && buf.swingSmart)) &&
            !bufferOrbPress && !buf.shipStraight && buf.rapid >= streakLimit &&
            !wave_rescue_policy::preserveQueueOnSpam(anyWave, buf.waveV46, buf.queue.empty())) {
            if (buf.explain) {
                say("pass {}: spam ({} fast inputs in a row, gap < {}t)", down ? "press" : "release", buf.rapid, spamGap);
            }
            // v2.47: path view marks inputs that skipped prediction (gray dot on you), so a
            // missing path isn't mistaken for a broken mod
            if (buf.showPath && buf.pathNode) {
                buf.pathNode->clear();
                buf.pathNode->drawDot(p1->getPosition(), 4.f, { 0.6f, 0.6f, 0.65f, 0.9f });
            }
            // v2.66: inputs still waiting aren't dropped any more (a dropped press was a turn
            // that never happened) and aren't all sent at once (v2.49, a zero-length tap):
            // they fire one per tick, in order, starting next tick, and this input right after.
            if (!buf.queue.empty()) {
                for (size_t i = 0; i < buf.queue.size(); ++i) {
                    buf.queue[i].ticksLeft = static_cast<int>(i);
                }
                if (buf.queue.back().down != down) {
                    queueInput(static_cast<int>(buf.queue.size()), down);
                }
                buf.shift = 0;
                return true;
            }
            buf.appliedInput = down;
            return false;
        }

        // v4.6 wave mode only: while a delayed input waits, a quick opposite input fires
        // one tick after it; pressing the same way again cancels that. (The default wave
        // mode shifts it like the cube does, below, so your zigzag keeps its shape.)
        if (!buf.queue.empty() && anyWave && buf.waveV46) {
            auto first = buf.queue.front();
            buf.queue.erase(buf.queue.begin() + 1, buf.queue.end());
            if (down != first.down) {
                queueInput(first.ticksLeft + 1, down);
            }
            return true;
        }

        // A delay is in progress: shift this input by the same amount so your
        // rhythm (tap length, hold length, follow-up clicks) is preserved.
        if (!buf.queue.empty()) {
            // Check both press->release and release->press in wave and ship.
            if (rescueQueuedTurn(layer, p1, p2, dual, anyWave, anyShip, mini, early, down)) {
                return true;
            }
            int after = buf.queue.back().ticksLeft;
            // low latency: a new press isn't shifted, it goes right after what's already queued
            queueInput(buf.lowLatency && down ? after : std::max(buf.shift - early, after), down);
            return true;
        }

        bool anyFlyer = isFlying(p1) || (p2 && isFlying(p2));  // wave / ufo / swing
        int horizon = anyFlyer ? fullFlyerHorizon() : st(std::clamp(buf.groundHorizon, 48, 240));
        if (anyWave) {
            horizon = fullWaveHorizon(mini);
        }
        else {
            // v2.89: look a few frames further than the setting says. Wave keeps its own tuned
            // rules, everything else gets the pad.
            horizon += st(LOOKAHEAD_TAIL);
        }
        // v2.78: the stage's max delay, the same for every gamemode - wave and ship no
        // longer have their own smaller caps (ship used to be clamped to 16 ticks here).
        int maxDelay = st(buf.ticksAll);
        if (buf.lowLatency) {
            maxDelay = std::min(maxDelay, st(4));  // at most 1 frame (60 fps) of delay
        }
        if (maxDelay <= 0) {
            if (buf.explain) {
                say("pass {}: max delay is 0 for this mode", down ? "press" : "release");
            }
            buf.appliedInput = down;
            return false;
        }

        // Wave releases are predicted separately, so hold there. Robot jump height depends
        // on the hold, so use your usual robot hold (once known); everything else (cube,
        // ball, ufo, spider, swing) re-triggers while held, so model a tap.
        bool anyRobot = p1->m_isRobot || (p2 && p2->m_isRobot);
        // v2.80: letting go of a robot jump (or a grounded dash) too soon is judged like
        // the press: a save must land safely, not just live 12 ticks longer and then die
        // in the same jump / fall.
        bool robotRelease = !down && anyRobot && !anyWave;
        bool dashRelease = !down && !anyFlyer && (p1->m_isDashing || (p2 && p2->m_isDashing));
        int releaseAfter = -1;
        if (down && !anyWave && !anyShip) {
            releaseAfter = anyRobot ? robotHold.pick(st(20), 50) : holdEstimate();
        }

        // On the ground a press is a jump. v2.93: if that jump is a death, the press is moved into
        // an orb ahead instead (alignOrb decides); "also from the ground" forces it even when the
        // jump is fine.
        bool grounded = p1->m_isOnGround && (!p2 || p2->m_isOnGround);
        // v2.93: grounded presses get here too - alignOrb itself checks whether the ground jump
        // is a death first, so a press that jumps fine is never turned into an orb hit.
        // v2.94: ship presses go through orb alignment too (ship orb clicks used to be
        // excluded here, so an early ship orb click was never moved onto the orb).
        if (down && !anyWave && buf.orbAlign && buf.smart) {
            auto isCubeMode = [](PlayerObject* p) {
                return p && !p->m_isShip && !p->m_isDart && !p->m_isBird && !p->m_isBall && !p->m_isRobot && !p->m_isSpider &&
                    !p->m_isSwing;
            };
            bool cubeOnly = isCubeMode(p1) && (!p2 || isCubeMode(p2));
            // v2.94: ship gets it too - a ship orb click is only moved onto an orb when that
            // path clears the whole look-ahead, never just when it dies later than pressing now.
            bool fullOnlyAlign = cubeOnly || anyRobot || anyShip;  // v2.84: robot gets cube's rule
            int orbLanded = 0;
            int orbJudged = 0;  // v2.95: the look-ahead the orb path was actually judged with
            bool originalOrbUsed = false;
            GameObject* orbTarget = nullptr;
            int orbDeadline = 0;
            int k = alignOrb(layer, p1, p2, dual, horizon, releaseAfter, memoryDelay(sliceOf(p1)), &orbLanded,
                fullOnlyAlign, !grounded, grounded, originalOrbUsed, &orbJudged, anyShip, &orbTarget, &orbDeadline);
            if (originalOrbUsed) {
                buf.appliedInput = down;
                return false;
            }
            if (k > 0 && trainInstead(layer, k, down, "orb")) {
                decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
                buf.appliedInput = down;
                return false;
            }
            if (k > 0) {
                // v2.95: the orb path is judged against its own (longer) look-ahead, so the log
                // and the save bookkeeping use that instead of the setting-sized one.
                int orbNeed = orbJudged ? orbJudged : horizon;
                std::string marginNote = (buf.orbFragile ? std::string(" (fragile)") : std::string()) + motionEstimateNote();
                if (buf.orbWasTiming) {
                    say("ORB timing +{}t ({:g}f): your click {}t -> {}t{}{}", k, k * TICK, buf.orbNowRet, orbLanded,
                        orbLanded >= orbNeed ? std::string(motionForecast.limited ? " (estimated look-ahead)" : " (clears the look-ahead)")
                                             : fmt::format(" (your click dies at {}t, this one lives longer but still dies later)", buf.orbNowRet),
                        marginNote);
                }
                else if (buf.orbWasGround) {
                    // v2.95: distinguish "the jump dies and the orb saves it" from "the orb is
                    // under you, and the click fires it instead of jumping past it".
                    bool jumpDied = buf.orbNowRet < orbNeed;
                    if (jumpDied) {
                        say("ORB press +{}t ({:g}f): your ground jump dies at {}t, the click now lands in the orb -> {}t{}", k, k * TICK,
                            buf.orbNowRet, orbLanded, marginNote);
                    }
                    else {
                        say("ORB press +{}t ({:g}f): your jump left the orb unclicked, the click now fires it -> {}t{}", k, k * TICK,
                            orbLanded, marginNote);
                    }
                }
                else {
                    say("ORB press +{}t ({:g}f) -> {}t{}", k, k * TICK, orbLanded, marginNote);
                }
                if (orbLanded >= orbNeed) {
                    noteSave(layer, k);
                }
                decided(layer, p1, p2, dual, k, down, horizon, releaseAfter);
                buf.shift = k;
                buf.orbQueue = true;
                buf.orbPending.arm(orbTarget, orbDeadline - early);
                queueInput(k - early, down);
                return true;
            }
            if (orbRetime || buf.orbWasTiming || touchingOrb) {
                // v2.86: no tick inside the orb is a real save over the click you just made, so
                // the press reaches the game exactly as before (your timing, no safety veto).
                buf.appliedInput = down;
                if (buf.explain) {
                    say("orb timing: no tick inside the orb lives longer than your click ({}t)", buf.orbNowRet);
                }
                return false;
            }
        }

        buf.sawMover = false;
        buf.trackMovers = buf.avoidMovers || buf.predictMovers;
        SimEnd end;
        bool cubeStyleWave = anyWave && !buf.waveV46;
        // v2.84: robot presses are buffered whether "smart" alternate holds are on
        // or not, exactly like cube; the setting only changes robotScore's holds.
        bool robotPress = down && anyRobot && !anyWave;
        bool anySpider = p1->m_isSpider || (p2 && p2->m_isSpider);
        bool spiderPress = down && anySpider && !anyWave && !robotPress && buf.spiderSmart;
        bool ballPress = down && anyBall && !anyWave && !anyShip && !robotPress && !spiderPress && buf.ballSmart;  // v2.81
        bool ufoPress = down && anyUfo && !anyWave && !anyShip && buf.ufoSmart;  // v2.40
        // v2.51 swing: one flip, then nothing for the whole look-ahead, crashes into what your
        // next flip would have avoided. Scored like the UFO: could one more flip have saved it?
        bool swingPress = down && anySwing && !anyWave && !anyShip && !ufoPress && buf.swingSmart;
        ufoPress = ufoPress || swingPress;
        bool shipInput = anyShip && !anyWave;  // v2.25: press or release, both steer the ship
        buf.captureKiller = true;
        buf.baseTouchedDown = false;
        buf.baseTouchTick = -1;
        buf.killerSeen = false;
        buf.baseEscape = -1;
        int base = cubeStyleWave ? waveScore(layer, p1, p2, dual, 0, down, horizon, horizon, &end)
                 : robotPress    ? robotScore(layer, p1, p2, dual, 0, horizon, horizon, &end)
                 : spiderPress   ? spiderScore(layer, p1, p2, dual, 0, horizon, releaseAfter, horizon, &end)
                 : ballPress     ? ballScore(layer, p1, p2, dual, 0, horizon, releaseAfter, horizon, &end)
                 : ufoPress      ? ufoScore(layer, p1, p2, dual, 0, horizon, releaseAfter, horizon, &end)
                 : shipInput     ? shipScore(layer, p1, p2, dual, 0, down, horizon, horizon, &end)
                                 : simulateOrbs(layer, p1, p2, dual, 0, down, horizon, releaseAfter, horizon, &end);
        buf.captureKiller = false;
        buf.trackMovers = false;
        const int baseOrbs = buf.runOrbs;      // v2.90: orbs the ghost clicked for you in that run
        const int baseHarmless = buf.runHarmless;  // v2.91: hazards it ignored as "you're touching it"

        if (end == SimEnd::StopSearch && base == 0) {
            // Coverage/budget failure is not evidence that the player's literal
            // input dies. Never turn a zero-score unknown into a death-based save.
            if (buf.explain) say("pass {}: forecast stopped: {} (no usable timing score)", down ? "press" : "release", motionLastIssue);
            buf.appliedInput = down;
            return false;
        }

        // v2.30 diagnostics: a ghost that dies within a few ticks while you live means the
        // prediction doesn't match you there. Log what killed it and how both hitboxes compare.
        if (buf.killerSeen && (base <= st(3) || (buf.deathLog && base < horizon))) {
            auto real = p1->getObjectRect();
            auto const& g = buf.ghostDeathRect;
            if (buf.killerType >= 0) {
                auto const& k = buf.killerRect;
                say("ghost killed at t{} by obj {} (type {}{}{}) at dx {:.1f} dy {:.1f} size {:.1f}x{:.1f}", buf.killerTick, buf.killerId,
                    buf.killerType, buf.killerNoTouch ? ", no-touch" : "", buf.killerDisabled ? ", disabled" : "",
                    k.getMidX() - real.getMidX(), k.getMidY() - real.getMidY(), k.size.width, k.size.height);
            }
            else {
                say("ghost killed at t{} by no object (crushed / out of bounds / slope)", buf.killerTick);
            }
            say("  hitbox ghost {:.1f}x{:.1f} vs you {:.1f}x{:.1f}, ghost moved dx {:.1f} dy {:.1f}{}", g.size.width, g.size.height,
                real.size.width, real.size.height, g.getMidX() - real.getMidX(), g.getMidY() - real.getMidY(),
                buf.predictMovers ? " (moving objects predicted)" : "");
            // v2.54: which players exist and which one your clicks move
            auto desc = [](PlayerObject* p) {
                if (!p) {
                    return std::string("none");
                }
                char const* mode = p->m_isDart ? "wave" : p->m_isShip ? "ship" : p->m_isBird ? "ufo" : p->m_isBall ? "ball"
                    : p->m_isRobot ? "robot" : p->m_isSpider ? "spider" : p->m_isSwing ? "swing" : "cube";
                return fmt::format("{}{}{}", mode, p->m_controlsDisabled ? " controls-off" : "", p->isVisible() ? "" : " hidden");
            };
            say("  players: P1 {} | P2 {} | dual {} | predicted {}", desc(layer->m_player1), desc(layer->m_player2),
                layer->m_gameState.m_isDualMode, p1 == layer->m_player1 ? "P1" : "P2");
        }

        // v2.36: with CBF, where inside the tick the click landed (0 = on the tick)
        std::string tickTag = midTick > 0.f ? fmt::format(" @{:.2f}", midTick) : std::string();
        // The same judgement this mode's search uses, for a single delay.
        auto scoreAt = [&](int k, int target, SimEnd* e) {
            return cubeStyleWave ? waveScore(layer, p1, p2, dual, k, down, horizon, target, e)
                 : robotPress    ? robotScore(layer, p1, p2, dual, k, horizon, target, e)
                 : spiderPress   ? spiderScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e)
                 : ballPress     ? ballScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e)
                 : ufoPress      ? ufoScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e)
                 : shipInput     ? shipScore(layer, p1, p2, dual, k, down, horizon, target, e)
                                 : simulateOrbs(layer, p1, p2, dual, k, down, horizon, releaseAfter, target, e);
        };

        // v2.90: "safe now" has to hold up in a real run exactly like a save does (v2.28). A click
        // that only survives at the exact predicted spot is a click that dies for real - that is
        // why the mod kept calling clicks safe ("it thinks every click I do is safe") while you
        // kept dying to them. If half a tick either way kills the ghost, this is not "safe now":
        // fall through and search for a timing that does hold up. If no timing holds up better
        // than your click, the click still goes through untouched (below).
        bool fragilePass = false;
        if (base >= horizon) {
            // v2.94: ship is left exactly where it is when the tap already survives. Re-searching
            // "safe only at the exact spot" retimed straight-fly feathers that were fine and
            // pushed the ship off its line - that is the "it skips my clicks" ship complaint.
            if (buf.robustSaves && !prediction_policy::leaveSafeInput(anyShip, base >= horizon) &&
                !(anyWave && buf.waveV46) && clickMs() < buf.budgetMs) {
                float shiftX = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
                auto holdsUp = [&](int k) {
                    for (float off : { shiftX, -shiftX }) {
                        buf.ghostShiftX = off;
                        SimEnd e;
                        int ret = scoreAt(k, horizon, &e);
                        buf.ghostShiftX = 0.f;
                        if (ret < horizon) {
                            return false;
                        }
                    }
                    return true;
                };
                if (!holdsUp(0)) {
                    fragilePass = true;
                    if (buf.explain) {
                        say("safe now only at the exact spot (half a tick either way crashes before the {}t look-ahead) - searching", horizon);
                    }
                }
            }
        }
        if (base >= horizon && !fragilePass) {
            // v2.43 more time at death spots. This input is only safe if your next input comes
            // in time, and level memory has seen you die here repeatedly: try small delays
            // that push the crash further away (or remove it), so you get more time to react.
            // Only at those spots, so normal play isn't delayed.
            bool reactMode = cubeStyleWave || shipInput || ufoPress || spiderPress;
            if (buf.moreTime && buf.learn && reactMode && buf.baseEscape >= 0 && spotAround(sliceOf(p1)).deaths >= 2) {
                int crash0 = buf.baseCrash;
                int bestK = 0;
                int bestCrash = crash0;
                int hold = (cubeStyleWave || shipInput) ? -1 : releaseAfter;
                // v2.67: wave / ship input that's already safe (if you keep reacting) is held back
                // at most 1 frame here. Up to 4f (16t) made fast zigzags at death spots feel late:
                // every later click in the rhythm gets shifted by the same amount.
                int moreMax = (cubeStyleWave || shipInput) ? std::min(maxDelay, st(4)) : maxDelay;
                for (int k = 1; k <= moreMax; ++k) {
                    SimEnd e;
                    int ret = simulateOrbs(layer, p1, p2, dual, k, down, horizon, hold, horizon, &e);
                    if (e == SimEnd::StopSearch) {
                        break;
                    }
                    if (ret >= horizon) {
                        bestK = k;
                        bestCrash = -1;  // no crash at all
                        break;
                    }
                    int crashAt = k + ret;  // ticks from now
                    if (crashAt >= crash0 + st(8) && crashAt > bestCrash) {
                        bestK = k;
                        bestCrash = crashAt;
                    }
                }
                if (bestK > 0 && !buf.train) {
                    noteSave(layer, bestK);
                    say("MORE TIME {}{} +{}t: crash t{} -> {} (died here {}x){}", down ? "press" : "release", tickTag, bestK, crash0,
                        bestCrash < 0 ? std::string("none") : fmt::format("t{}", bestCrash), spotAround(sliceOf(p1)).deaths, motionEstimateNote());
                    decided(layer, p1, p2, dual, bestK, down, horizon, releaseAfter);
                    buf.shift = bestK;
                    queueInput(bestK - early, down);
                    return true;
                }
            }
            if (buf.explain) {
                if (motionForecast.limited) {
                    say("pass {}{}: motion estimate reaches {}t, not a verified safe horizon ({})", down ? "press" : "release",
                        tickTag, horizon, motionForecast.reason);
                }
                else if (buf.baseEscape >= 0) {
                    say("pass {}{}: safe only if you react by t{} (else crash at t{}){}", down ? "press" : "release", tickTag,
                        buf.baseEscape, buf.baseCrash, baseOrbs > 0 ? fmt::format(" - {} orb{} assumed clicked", baseOrbs, baseOrbs == 1 ? "" : "s") : "");
                }
                else {
                    say("pass {}{}: safe now (survives the {}t look-ahead{}{})", down ? "press" : "release", tickTag, horizon,
                        baseOrbs > 0 ? fmt::format(", the ghost clicked {} orb{} for you", baseOrbs, baseOrbs == 1 ? "" : "s") : "",
                        baseHarmless > 0 ? fmt::format(", ignoring {} hazard{} you are touching", baseHarmless, baseHarmless == 1 ? "" : "s") : "");
                }
            }
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }

        // A harmless platform does not prove that a later crash belongs to a
        // different input. Always search a known-dying ground press; the old
        // late-crash/rolling-gap shortcut could silently skip needed orb routes.
        bool groundPress = down && !anyFlyer && !anyRobot && !anySpider && !anyWave;

        // History can suggest a delay, never turn buffering off at a position.
        int slice = sliceOf(p1);

        int landed = 0;
        int saved = 0;
        bool fromMemory = false;
        bool lateSave = false;  // v2.88: best-effort save whose predicted crash is a later obstacle
        crashFixed = false;
        // v2.13 memory: the delay that worked here on earlier runs is tried first, so the
        // same gap gets the same save every time.
        // v2.69: a cube / ball jump save has to land safely. A save that only lived 12 ticks
        // longer than pressing now still crashed later in the same jump (Acheron's first jump:
        // +32t..+40t "saves" that died ~130 ticks later, every time); those clicks now go
        // through untouched instead of being moved by up to 10 frames for nothing.
        // v2.75: robot jumps and UFO / swing flaps too (no more half saves there either)
        // v2.81: ship and spider saves must fully clear too, not just live 12 ticks longer
        int needed = (groundPress || robotPress || ufoPress || robotRelease || dashRelease || spiderPress || shipInput || ballPress || cubeStyleWave)
            ? horizon : std::min(horizon, base + st(12));
        int learned = memoryDelay(slice);
        if (learned > 0 && learned <= maxDelay && !(anyWave && buf.waveV46)) {
            int target = needed;
            SimEnd e;
            int ret = scoreAt(learned, target, &e);
            if (ret >= target) {
                saved = learned;
                landed = ret;
                fromMemory = true;
            }
        }
        if (saved <= 0) {
            saved = cubeStyleWave ? searchWave(layer, p1, p2, dual, down, horizon, maxDelay, &landed)
                  : robotPress    ? (buf.robotSmart ? searchTwoPass(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                            return robotScore(layer, p1, p2, dual, k, horizon, target, e);
                        }, true)
                        : searchSmallest(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                            return robotScore(layer, p1, p2, dual, k, horizon, target, e);
                        }, -1.0, false, true))
                  : spiderPress   ? searchTwoPass(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                        return spiderScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e);
                    }, true)
                  : ballPress     ? searchTwoPass(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                        return ballScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e);
                    }, true)
                  : shipInput     ? searchSmallest(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                        return shipScore(layer, p1, p2, dual, k, down, horizon, target, e);
                    }, -1.0, false, true)
                  : ufoPress      ? searchTwoPass(horizon, maxDelay, base, &landed, [&](int k, int target, SimEnd* e) {
                        return ufoScore(layer, p1, p2, dual, k, horizon, releaseAfter, target, e);
                    }, true)
                                  : searchDelay(layer, p1, p2, dual, down, anyWave, horizon, maxDelay, releaseAfter, base, &landed,
                                        groundPress || robotRelease || dashRelease);
        }
        // v2.88: not everything has to survive the whole look-ahead to be worth clicking. When no
        // delay clears it, a click still helps if the crash it leaves is the NEXT obstacle rather
        // than this click's fault: it has to buy at least 3 frames over pressing now and the crash
        // has to be at least 'cube-late-crash' ticks away (90t = 0.375 s by default - same rule that
        // already excuses late crashes for passes). Before, the mod said "no save" and left the
        // input alone while there was a click that kept you alive, which is the worst outcome of
        // the two. 0 in that setting turns this off.
        // v2.94: wave gets this too. On spam-heavy levels (Tidal Wave) no timing clears the
        // whole look-ahead, and wave used to pass the click through untouched even when a
        // timing lived several frames longer - the "frame perfect clicks do not work" case.
        // Wave uses a shorter line than the cube's 90 ticks - a wave lives one look-ahead
        // at most, so 90 would make the rule dead code. It still has to buy 4 frames over pressing
        // now and live 2 frames past the late-crash line, and it never applies to v4.6 rules.
        int lateLine = anyWave ? std::min(st(buf.lateCrash), st(24)) : st(buf.lateCrash);
        if (saved <= 0 && !(anyWave && buf.waveV46) && buf.lateCrash > 0 && lateLine > 0 && dbgBestK > 0 && dbgBestRet > 0) {
            int crashAt = dbgBestK + dbgBestRet;
            if (dbgBestRet >= lateLine && crashAt >= base + st(anyWave ? 16 : 12)) {
                saved = dbgBestK;
                landed = dbgBestRet;
                lateSave = true;
                if (buf.explain) {
                    say("late save: nothing clears the {}t look-ahead, +{}t survives {}t and crashes at t{} ({}t later than pressing now, past "
                        "the {}t late-crash line)", horizon, saved, landed, crashAt, crashAt - base, lateLine);
                }
            }
        }
        if (saved <= 0) {
            say("no save: {}{} dies in {}t (max {}t, best +{}t -> {}t of {}){}{}", down ? "press" : "release", tickTag, base, maxDelay,
                dbgBestK, dbgBestRet, horizon, !crashFixed ? "" : base < st(30) ? " - too late: waiting only makes it crash sooner" : " - same crash at any timing (next obstacle)",
                motionEstimateNote());
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }

        // v2.28 robustness check. A save can work in the exact predicted conditions and still
        // fail for real, because a real run is always a hair off (a fraction of a tick, a bit
        // of float error). So the chosen delay must also survive with you starting slightly
        // ahead of and behind where you are (half a tick of movement each way). If it only
        // works at the exact spot, the next few delays are tried for one that survives all
        // three; if none does, the original save is kept, so this never makes things worse.
        bool robustNote = false;
        bool chosenRobust = false;  // v2.90: the chosen delay survives half a tick either way
        if (buf.robustSaves && !(anyWave && buf.waveV46)) {
            // v2.88: a best-effort save is only required to survive its own prediction (its crash
            // is a later obstacle by definition), a full save still has to clear the look-ahead.
            int target = lateSave ? landed : needed;
            // half a tick of x movement: normal speed (0.9) covers 311.58 units a second
            float shift = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
            auto robust = [&](int k) {
                for (float off : { shift, -shift }) {
                    buf.ghostShiftX = off;
                    SimEnd e;
                    int ret = scoreAt(k, target, &e);
                    buf.ghostShiftX = 0.f;
                    if (ret < target) {
                        return false;
                    }
                }
                return true;
            };
            chosenRobust = clickMs() < buf.budgetMs && robust(saved);
            if (!chosenRobust && clickMs() < buf.budgetMs) {
                for (int k = saved + 1; k <= std::min(maxDelay, saved + st(3)); ++k) {
                    SimEnd e;
                    int ret = scoreAt(k, target, &e);
                    if (ret >= target && robust(k)) {
                        saved = k;
                        landed = ret;
                        robustNote = true;
                        chosenRobust = true;
                        break;
                    }
                }
            }
        }
        // v2.95: the v2.90 "leave your fragile click alone" rule was the "nothing beats my
        // click" report. A click that only survives at the exact predicted spot - half a tick
        // either way it dies - was passed straight to the game whenever the save found for it
        // was not perfectly robust either, i.e. whenever both were fragile. Passing the click
        // the prediction already knows dies for real is the worse of the two, so the save is
        // used and marked fragile. Only when that save also survives at least as long as your
        // click does; a best-effort save (already bound to die to the next obstacle) is never
        // swapped in for a click that lives longer.
        bool fragileNote = false;
        if (fragilePass && !chosenRobust) {
            if (lateSave || landed < base) {
                if (buf.explain) {
                    say("pass {}{}: no delay holds up better than the click you made", down ? "press" : "release", tickTag);
                }
                decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
                buf.appliedInput = down;
                return false;
            }
            fragileNote = true;
            if (buf.explain) {
                say("fragile click: your click dies half a tick either way, using the +{}t save (not robust either) instead of passing it", saved);
            }
        }

        if (buf.avoidMovers) {
            // One extra run of the chosen delay with the moving-object watch on. (Watching
            // in every search run made cube searches hit the time budget.)
            buf.trackMovers = true;
            simulateOrbs(layer, p1, p2, dual, saved, down, horizon, releaseAfter, horizon, &end);
            buf.trackMovers = false;
        }
        if (buf.avoidMovers && buf.sawMover) {
            say("skip +{}t save: moving objects ahead", saved);
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }

        if (trainInstead(layer, saved, down, swingPress ? "swing" : "")) {
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }
        if (robotPress) {
            releaseAfter = robotUsedHold;  // the path view / drift check show the hold that works
        }
        noteSave(layer, saved);
        say("{} {}{} +{}t ({:g}f)  {}->{}  [max {}]{}{}", motionForecast.limited ? "BUFFERED" : "SAVED", down ? "press" : "release", tickTag,
            saved, saved * TICK, base, landed, maxDelay,
            lateSave ? fmt::format("  (best effort, crash t{})", landed)
            : fragileNote ? std::string("  (fragile)")
            : robustNote ? std::string("  (robust)")
            : fromMemory ? std::string("  (memory)")
            : cubeStyleWave && marginUsed ? std::string("  +margin")
            : robotPress ? fmt::format("  hold {}t", robotUsedHold) : std::string(), motionEstimateNote());
        decided(layer, p1, p2, dual, saved, down, horizon, releaseAfter);
        buf.shift = saved;
        queueInput(saved - early, down);
        return true;
    }

    void cycleStage(int dir = 1) {
        buf.stage = (buf.stage + dir + STAGE_COUNT) % STAGE_COUNT;
        // v2.59: the stage is one setting for every level and survives restarts
        Mod::get()->setSavedValue("stage", buf.stage);
        resetPending();
        // A delayed input that was waiting is dropped; the game gets what you're really
        // holding now (otherwise, with the buffer switched off, it never would).
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && !buf.autoReleased && buf.appliedInput != buf.realInput) {
            sendButton(layer, buf.realInput);
        }
        applyStage();
        readSettings();
        saveProfile();
        say("F6 -> {}", stageText());
        refreshPanel();
    }

    // Auto-release is opt-in, and much stricter than delaying a physical edge.
    // Never replace a hold just because releasing postpones the same death.
    void tryAutoRelease(PlayLayer* layer, PlayerObject* p1) {
        MotionForecastScope strictMotion;
        if (buf.temporaryBypass || buf.train || buf.manualRoute || buf.correctionQuiet > 0 || replayGuide.enabled ||
            (!buf.autoRelease && !buf.robotAutoRelease && !buf.dashAutoRelease) ||
            buf.autoReleased || layer->m_isPlatformer || (buf.practiceOnly && !layer->m_isPracticeMode)) return;
        if (!layer->m_isPracticeMode && !buf.autoNormalRuns) return;
        if (!buf.queue.empty() || !buf.realInput || !buf.appliedInput || !buf.isPlayer1 || !buf.ghost1) return;
        if (layer->m_level && layer->m_level->m_twoPlayerMode) return;
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        bool dash = p1->m_isDashing || (p2 && p2->m_isDashing);
        bool wave = !dash && (p1->m_isDart || (p2 && p2->m_isDart));
        bool robot = !dash && !wave && (p1->m_isRobot || (p2 && p2->m_isRobot));
        if (p1->m_isDead || !((dash && buf.dashAutoRelease) || (wave && buf.autoRelease) || (robot && buf.robotAutoRelease))) return;
        bool mini = (p1->m_isDart && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);
        int window = st(std::clamp(buf.autoWindow, 2, 24));
        int horizon = wave ? fullWaveHorizon(mini) : st(std::clamp(buf.groundHorizon, 48, 240)) + st(LOOKAHEAD_TAIL);
        if (dash && (p1->m_isDart || p1->m_isBird || p1->m_isSwing)) horizon = fullFlyerHorizon();

        clickStart = std::chrono::steady_clock::now();
        clickBudget();
        PortalSafetyGuard portalGuard; // an unsupported portal is uncertainty, not permission to release
        struct AutoProbeScope {
            bool skip = buf.skipPress, orb = buf.orbClick, track = buf.trackMovers;
            float shift = buf.ghostShiftX;
            ~AutoProbeScope() {
                buf.skipPress = skip; buf.orbClick = orb; buf.trackMovers = track; buf.ghostShiftX = shift;
            }
        } scope;
        buf.sawMover = false;
        buf.orbClick = false; // do not justify a live release with imaginary later orb clicks
        buf.trackMovers = buf.avoidMovers || buf.predictMovers;
        auto probe = [&](bool holding, int length) {
            SimEnd end;
            buf.skipPress = holding;
            int ticks = simulate(layer, p1, p2, dual, 0, holding, length, -1, length, &end);
            return route_safety_policy::Outcome { ticks, buf.ghostDied, buf.ghostHitPortal, end == SimEnd::StopSearch };
        };
        auto hold = probe(true, window);
        if (!hold.died || hold.portal || hold.aborted || hold.survived >= window) return;
        if (clickMs() > buf.budgetMs) return;
        auto release = probe(false, horizon);
        if (!route_safety_policy::canAutoRelease(hold, release, window, horizon)) return;
        // Confirm both the imminent danger and the FULL release route slightly
        // ahead/behind the player. Auto inputs never use the fragile/best-effort
        // fallbacks that are allowed for an edge the player supplied themselves.
        float shift = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
        for (float off : { shift, -shift }) {
            if (clickMs() > buf.budgetMs) return;
            buf.ghostShiftX = off;
            auto nearHold = probe(true, window);
            if (!nearHold.died || nearHold.portal || nearHold.aborted || nearHold.survived >= window) return;
            if (clickMs() > buf.budgetMs) return;
            auto nearRelease = probe(false, horizon);
            if (!route_safety_policy::canAutoRelease(nearHold, nearRelease, window, horizon)) return;
        }
        if (clickMs() > buf.budgetMs || (buf.avoidMovers && buf.sawMover)) return;
        buf.autoReleased = true;
        buf.autoDash = dash;
        sendButton(layer, false);
        say("AUTO release{}: imminent hold death {}t, full release forecast {}t (margin checked)",
            dash ? " (dash)" : (robot ? " (robot)" : ""), hold.survived, release.survived);
    }

    bool touchingTargetOrb(PlayerObject* player, GameObject* target) {
        return player && !player->m_controlsDisabled && player->m_touchingRings &&
            player->m_touchingRings->containsObject(target);
    }

    bool staysInTargetOrb(PlayerObject* player, GameObject* target, float stepFraction) {
        if (!touchingTargetOrb(player, target)) {
            return false;
        }
        auto rect = player->getObjectRect();
        float dt = buf.tickLength * std::clamp(stepFraction, 0.f, 1.f);
        float dx = (311.58f / 60.f) * (std::abs(player->m_playerSpeed) / 0.9f) * dt;
        if (player->m_isGoingLeft) dx = -dx;
        float dy = static_cast<float>(player->m_yVelocity * dt);
        if (player->m_isSideways) std::swap(dx, dy);
        rect.origin.x += dx;
        rect.origin.y += dy;
        return rect.intersectsRect(movingRectAfter(target, dt / 60.0));
    }

    void deliverPending(PlayLayer* layer, PlayerObject* player) {
        if (buf.temporaryBypass) {
            return;
        }
        if (buf.sinceInput <= 998) {
            ++buf.sinceInput;
        }
        if (buf.correctionQuiet > 0) --buf.correctionQuiet;
        if (buf.train) {
            // Switching to hints-only also cancels a delay/automatic release
            // already in flight. A guide with no pending real input can still
            // provide hints; do not suspend that cursor every training tick.
            if (!buf.queue.empty() || buf.autoReleased || buf.autoDash) resetPending();
            buf.autoReleased = buf.autoDash = false;
            buf.manualGroundBlocked = false;
            if (!player->m_isDead && buf.appliedInput != buf.realInput) sendButton(layer, buf.realInput);
            sweepGhostLayer();
            return;
        }
        if (buf.manualGroundBlocked) {
            if (buf.realInput) { sweepGhostLayer(); return; }
            buf.manualGroundBlocked = false;
        }
        if (hasGuidedQueue()) {
            if (!replayGuideContext(layer) || !replayGuide.cursor.running || !replayGuide.clock.ready ||
                !replay_guide_policy::ratesMatch(replayGuide.replay->tps, replayGuide.clock.tps)) {
                stopReplayGuide(layer, "Guided delivery context changed", !buf.temporaryBypass);
                return;
            }
            if (player->m_isDead) return;
            double now = replayFrame(layer);
            while (!buf.queue.empty() && buf.queue.front().guideFrame <= now + 1e-7) {
                auto event = buf.queue.front();
                buf.queue.pop_front();
                if (event.down != buf.appliedInput) sendButton(layer, event.down);
            }
            sweepGhostLayer();
            return;
        }
        bool twoPlayer = layer->m_level && layer->m_level->m_twoPlayerMode;
        bool dual = !twoPlayer && layer->m_gameState.m_isDualMode && layer->m_player2;
        if (!buf.shipBuffer && (player->m_isShip || (dual && layer->m_player2->m_isShip))) {
            resetPending();
            buf.autoReleased = false;
            if (buf.appliedInput != buf.realInput) {
                sendButton(layer, buf.realInput);
            }
            return;
        }
        // Left wave / robot while auto-released: the game goes back to what you're really holding.
        bool autoMode = player->m_isDart || player->m_isRobot || (dual && (layer->m_player2->m_isDart || layer->m_player2->m_isRobot));
        if (buf.autoReleased && !buf.autoDash && !autoMode) {
            buf.autoReleased = false;
        }

        if (buf.queue.empty()) {
            buf.orbQueue = false;
            buf.orbPending.clear();
            if (buf.appliedInput != buf.realInput && !buf.autoReleased) {
                sendButton(layer, buf.realInput);
            }
            tryAutoRelease(layer, player);
            sweepGhostLayer();
            return;
        }

        if (buf.queue.front().manualGround &&
            (player->m_isDead || !player->m_isOnGround || player->m_controlsDisabled || firstContactOrb(player) ||
                (dual && (!layer->m_player2->m_isOnGround || layer->m_player2->m_controlsDisabled || firstContactOrb(layer->m_player2))))) {
            resetPending();
            pending = {};
            drift.active = false;
            // Do not turn this canceled ground jump into a fresh press on a
            // different orb through the queue-empty physical-state synchronizer.
            buf.manualGroundBlocked = buf.realInput;
            say("manual route: canceled ground tap after live ground/orb contact changed; release and press again");
            sweepGhostLayer();
            return;
        }
        if (buf.orbPending.active() && buf.queue.front().down) {
            auto* target = buf.orbPending.target;
            auto* second = dual ? layer->m_player2 : nullptr;
            bool contact = touchingTargetOrb(player, target) || touchingTargetOrb(second, target);
            bool stays = staysInTargetOrb(player, target) || staysInTargetOrb(second, target);
            auto action = buf.orbPending.decide(contact, stays, buf.queue.front().ticksLeft);
            if (action == orb_buffer_policy::Delivery::FireNow) {
                int advance = std::max(0, buf.queue.front().ticksLeft);
                orb_buffer_policy::shiftSequence(buf.queue, -advance);
                buf.shift = std::max(0, buf.shift - advance);
            }
            else if (action == orb_buffer_policy::Delivery::WaitForContact) {
                orb_buffer_policy::shiftSequence(buf.queue, 1);
                ++buf.shift;
            }
        }
        // Check before decrementing: an input queued with N ticks fires right before
        // physics step N, which is exactly what simulate(delay = N) tested.
        while (!buf.queue.empty() && buf.queue.front().ticksLeft <= 0) {
            bool down = buf.queue.front().down;
            buf.queue.pop_front();
            if (down) buf.orbPending.clear();
            buf.releaseShift = down ? buf.shift : 0;
            if (down != buf.appliedInput) {
                sendButton(layer, down);
            }
        }
        for (auto& q : buf.queue) {
            --q.ticksLeft;
        }
        if (buf.orbPending.active()) buf.orbPending.tick();
        if (buf.queue.empty()) {
            buf.shift = 0;
            buf.orbQueue = false;
            buf.orbPending.clear();
        }
    }

    void beginAttemptRestore() {
        benchFinish();
        benchNeedStart = true;
        endAttempt();
        ++buf.attemptSerial;
        replayGuide.cursor.suspend("Restoring attempt");
        replayGuide.clock.reset();
        replayGuide.checkpointRestore = false;
        guidePrediction.reset();
        manualRoutePrediction.reset();
        attempt_state::reset(buf);
        forgetPress();
        tapHold = {};
        robotHold = {};
        pending = {}; // never score a previous attempt after a manual restart
        forgetMovingObjects();
        drift = {};
        buf.harmless.clear();
        buf.simUsed.clear();
        buf.gravityPortals.clear();
        buf.orbsUsed.clear();
        buf.simDisabled.clear();
        buf.snapshots.clear();
        if (buf.pathNode) {
            buf.pathNode->clear();
        }
    }

    void finishAttemptRestore(PlayLayer* layer) {
        // Do not inject a release/press here: GD has just restored its own input.
        attempt_state::syncInput(buf, layer->m_player1, layer->m_player2);
        resetReplayGuideAttempt(layer);
    }
}

// Imports deliberately belong to this level session, not a global playback mode.
// Leaving the level clears the binding and invalidates asynchronous picker results.
namespace {
    std::string replayText(std::string_view text, size_t limit = 72) {
        return replay_guide_policy::displayText(text, limit);
    }

    gdr2::ParseResult readGdr2File(std::filesystem::path const& path) {
        try {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec) || ec) return { {}, "Choose a regular .gdr2 file." };
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in) return { {}, "Could not open the selected .gdr2 file." };
            auto size = in.tellg();
            if (size < 0 || static_cast<uint64_t>(size) > gdr2::MAX_FILE_BYTES)
                return { {}, "File size is invalid or exceeds the 32 MiB import limit." };
            std::vector<uint8_t> bytes(static_cast<size_t>(size));
            in.seekg(0, std::ios::beg);
            if (!bytes.empty()) in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!in || in.peek() != std::char_traits<char>::eof()) return { {}, "The file could not be read completely or changed while importing." };
            return gdr2::parse(bytes);
        }
        catch (...) { return { {}, "Could not read/allocate this GDR2 file. The previous import was kept." }; }
    }

    bool guideRequestCurrent(uint64_t level, uint64_t request) {
        auto* layer = GameManager::get()->m_playLayer;
        return layer && layer->m_level && level == replayGuide.levelSerial && request == replayGuide.requestSerial;
    }

    void pickReplayGuide() {
        if (replayGuide.loading) return;
        uint64_t level = replayGuide.levelSerial;
        uint64_t request = ++replayGuide.requestSerial;
        replayGuide.loading = true;
        async::spawn(file::pick(file::PickMode::OpenFile, file::FilePickOptions {
            .filters = { file::FilePickOptions::Filter { .description = "GDR2 replay", .files = { "*.gdr2" } } }
        }), [level, request](Result<std::optional<asp::fs::Path>> selected) {
            if (!guideRequestCurrent(level, request)) return;
            if (selected.isErr() || !selected.unwrap()) {
                replayGuide.loading = false;
                openReplayGuideMenu();
                if (selected.isErr()) FLAlertLayer::create("GDR2 import", "The file picker could not open. Your existing guide was kept.", "OK")->show();
                return;
            }
            auto native = selected.unwrap()->toStdPath();
            if (native.isErr()) {
                replayGuide.loading = false;
                openReplayGuideMenu();
                FLAlertLayer::create("GDR2 import", "The selected path could not be converted to a native file path.", "OK")->show();
                return;
            }
            // All bounded I/O and parsing run off the game thread. The completion
            // uses session/request IDs, never a captured popup or PlayLayer pointer.
            async::runtime().spawnBlocking<void>([level, request, path = std::move(native).unwrap()] {
                auto parsed = readGdr2File(path);
                std::string sourceName = "Imported GDR2";
                try {
                    auto utf8 = path.filename().u8string();
                    sourceName.assign(reinterpret_cast<char const*>(utf8.data()), utf8.size());
                } catch (...) {} // a display-name conversion cannot turn a rejected file into a valid import
                queueInMainThread([level, request, sourceName = std::move(sourceName), parsed = std::move(parsed)]() mutable {
                    if (!guideRequestCurrent(level, request)) return;
                    replayGuide.loading = false;
                    auto* layer = GameManager::get()->m_playLayer;
                    std::string problem = parsed.error;
                    if (parsed) {
                        auto* l = layer->m_level;
                        problem = replay_guide_policy::incompatibility(*parsed.replay,
                            static_cast<uint32_t>(std::max(0, l->m_levelID.value())), l->m_levelName,
                            layer->m_isPlatformer, l->m_twoPlayerMode);
                        if (problem.empty()) {
                            replay_guide_policy::removeRedundantStates(*parsed.replay);
                            if (parsed.replay->inputs.empty()) problem = "This file contains no press/release changes.";
                        }
                    }
                    if (!problem.empty()) {
                        openReplayGuideMenu();
                        FLAlertLayer::create("GDR2 import rejected", replayText(problem, 240), "OK")->show();
                        return;
                    }
                    stopReplayGuide(layer, "New recording imported", false);
                    replayGuide.enabled = false;
                    replayGuide.replay = std::move(parsed.replay);
                    replayGuide.sourceName = std::move(sourceName);
                    replayGuide.offset = 0;
                    replayGuide.clockMode = replay_guide_policy::ClockMode::PhysicsTicks;
                    replayGuide.clock.reset();
                    replayGuide.cursor = {};
                    replayGuide.cursor.suspend("Imported, disabled. Arm the guide, then restart.");
                    say("GDR2 imported: {} state changes, {:g} TPS, GD {}, level {} (guide disabled)",
                        replayGuide.replay->inputs.size(), replayGuide.replay->tps, replayGuide.replay->gameVersion, replayGuide.replay->levelID);
                    openReplayGuideMenu();
                });
            });
        });
    }

    void armReplayGuide(uint64_t level, uint64_t request) {
        if (!guideRequestCurrent(level, request) || !replayGuide.replay) return;
        auto* layer = GameManager::get()->m_playLayer;
        if (!buf.enabled || (buf.practiceOnly && !layer->m_isPracticeMode)) {
            FLAlertLayer::create("Cannot arm guide", "Enable an F6 stage first and use a mode allowed by Practice mode only.", "OK")->show();
            return;
        }
        auto* l = layer->m_level;
        auto problem = replay_guide_policy::incompatibility(*replayGuide.replay,
            static_cast<uint32_t>(std::max(0, l->m_levelID.value())), l->m_levelName, layer->m_isPlatformer, l->m_twoPlayerMode);
        if (!problem.empty()) {
            FLAlertLayer::create("Cannot arm guide", replayText(problem, 240), "OK")->show();
            return;
        }
        resetPending();
        buf.autoReleased = buf.autoDash = false;
        if (layer->m_player1 && !layer->m_player1->m_isDead && buf.appliedInput != buf.realInput) sendButton(layer, buf.realInput);
        replayGuide.enabled = true;
        replayGuide.clock.reset();
        replayGuide.cursor.suspend("Armed. Restart from zero (or restore a matching native checkpoint).");
        say("GDR2 guide armed: restart to begin; physical inputs only");
    }
}

class ReplayGuideMenu : public geode::Popup {
    CCLabelBMFont* m_status = nullptr;

    void refreshStatus(float) {
        std::string text;
        if (replayGuide.loading) text = "Reading selected file...";
        else if (!replayGuide.replay) text = "No recording imported";
        else if (!replayGuide.enabled) text = "Imported; disabled (no input changes)";
        else if (!replayGuide.cursor.running) text = replayGuide.cursor.reason;
        else if (!replayGuide.clock.ready) text = "Guide active; verifying the native replay clock";
        else if (replayGuide.cursor.next < replayGuide.replay->inputs.size()) {
            auto const& input = replayGuide.replay->inputs[replayGuide.cursor.next];
            text = fmt::format("Next {}: frame {}  |  game {:.1f} TPS", input.down ? "press" : "release",
                static_cast<int64_t>(input.frame) + replayGuide.offset, replayGuide.clock.tps);
        }
        else text = "Delivering remaining physical inputs";
        m_status->setString(replayText(text, 140).c_str());
        m_status->limitLabelWidth(350.f, 0.6f, 0.3f);
    }

    CCMenuItemSpriteExtra* button(char const* title, SEL_MenuHandler handler, CCPoint at, float scale = 0.52f) {
        auto* sprite = ButtonSprite::create(title, "bigFont.fnt", "GJ_button_06.png", 0.8f);
        sprite->setScale(scale);
        auto* item = CCMenuItemSpriteExtra::create(sprite, this, handler);
        m_buttonMenu->addChildAtPosition(item, Anchor::Bottom, at);
        return item;
    }

    void reopen() {
        onClose(nullptr);
        openReplayGuideMenu();
    }
    void onImport(CCObject*) {
        onClose(nullptr);
        pickReplayGuide();
    }
    void onToggle(CCObject*) {
        if (replayGuide.enabled) {
            stopReplayGuide(GameManager::get()->m_playLayer, "Disabled", false);
            replayGuide.enabled = false;
            reopen();
            return;
        }
        if (!replayGuide.replay) {
            FLAlertLayer::create("GDR2 guide", "Import a recording for this level first.", "OK")->show();
            return;
        }
        uint64_t level = replayGuide.levelSerial, request = replayGuide.requestSerial;
        std::string warning;
        auto const& r = *replayGuide.replay;
        if (r.levelID == 0) warning += "<cy>No level ID/hash: verify this is the same level revision.</c>\n";
        if (r.gameVersion != 22091) warning += fmt::format("<cy>Recorded GD {} differs from 22091 (or is unspecified).</c>\n", r.gameVersion);
        if (!r.inputTag.empty()) warning += "Extensions are ignored; no position/velocity corrections are applied.\n";
        onClose(nullptr);
        createQuickPopup("Arm GDR2 timing guide?", warning +
            "Only <cg>your physical press/release edges</c> can be delayed to recorded frames, within the F6 window (low latency: 4 ticks). "
            "Future inputs are used <cy>only in the ghost forecast</c>. No missing click is played automatically.\n"
            "Restart to begin. TPS must match. Auto-release is disabled while armed. A recording is <cr>not a completion guarantee</c>.",
            "Cancel", "Arm", [level, request](FLAlertLayer*, bool arm) {
                if (!guideRequestCurrent(level, request)) return;
                if (arm) armReplayGuide(level, request);
                openReplayGuideMenu();
            });
    }
    void onClear(CCObject*) {
        stopReplayGuide(GameManager::get()->m_playLayer, "Cleared", false);
        replayGuide.enabled = replayGuide.loading = false;
        replayGuide.replay.reset();
        replayGuide.sourceName.clear();
        ++replayGuide.requestSerial;
        reopen();
    }
    void onOffset(CCObject* sender) {
        int change = sender->getTag();
        replayGuide.offset = change == 0 ? 0 : std::clamp(replayGuide.offset + change,
            -replay_guide_policy::MAX_OFFSET, replay_guide_policy::MAX_OFFSET);
        stopReplayGuide(GameManager::get()->m_playLayer, "Offset changed; restart to re-arm", false);
        reopen();
    }
    void onClock(CCObject*) {
        using Mode = replay_guide_policy::ClockMode;
        replayGuide.clockMode = replayGuide.clockMode == Mode::PhysicsTicks ? Mode::NativeCounter : Mode::PhysicsTicks;
        replayGuide.offset = 0;
        stopReplayGuide(GameManager::get()->m_playLayer, "Clock changed; restart to re-arm", false);
        reopen();
    }
    void onHelp(CCObject*) {
        FLAlertLayer::create("GDR2 guide help",
            "Import <cg>binary GDR v2</c>, P1-only, one clean classic attempt. Independent P2 and platformer streams are rejected. "
            "Files are session-only; leaving the level clears the binding and never changes the original file.\n"
            "<cy>Standard clock</c> = physics frames (GD counter / 2). Use Raw counter only for recorders that saved GD's half-tick counter. "
            "TPS must still match the recorded physics rate. Offset shifts target frames; +1 delivers one recorded frame later.\n"
            "Missed/opposite inputs, a different restored hold, a bad forecast or a TPS change pause guidance; no catch-up playback. "
            "Native checkpoints seek by their restored clock; start positions with no verified clock use ordinary buffering instead. "
            "Training mode is hints only. Late clicks cannot be rewound. Seeds, future triggers and bot corrections are not replayed.", "OK")->show();
    }

protected:
    bool init() {
        if (!Popup::init(390.f, 320.f, "GJ_square04.png")) return false;
        setTitle("GDR2 Timing Guide");
        std::string info = "Recorded click timings for this level\nImporting does not enable the guide\nOnly early physical inputs are retimed - no autoplay";
        if (replayGuide.replay) {
            auto const& r = *replayGuide.replay;
            info = fmt::format("{}\n{}\n{} changes | {:g} TPS | GD {} | ID {}\nBot: {} | extensions: {} (not applied)",
                replayText(replayGuide.sourceName, 52), replayText(r.levelName.empty() ? "Unnamed level" : r.levelName, 52),
                r.inputs.size(), r.tps, r.gameVersion, r.levelID,
                replayText(r.botName.empty() ? "unspecified" : r.botName, 35), replayText(r.inputTag.empty() ? "none" : r.inputTag, 16));
        }
        auto* label = CCLabelBMFont::create(info.c_str(), "chatFont.fnt");
        label->setAnchorPoint({ 0.5f, 1.f });
        label->limitLabelWidth(354.f, 0.65f, 0.3f);
        m_mainLayer->addChildAtPosition(label, Anchor::Top, { 0.f, -50.f });
        m_status = CCLabelBMFont::create("", "chatFont.fnt");
        m_status->setColor({ 150, 220, 255 });
        m_mainLayer->addChildAtPosition(m_status, Anchor::Bottom, { 0.f, 195.f });
        auto* offset = CCLabelBMFont::create(fmt::format("Frame offset: {:+d} (target = recorded + offset)", replayGuide.offset).c_str(), "chatFont.fnt");
        offset->setScale(0.6f);
        m_mainLayer->addChildAtPosition(offset, Anchor::Bottom, { 0.f, 169.f });
        int changes[] = { -10, -1, 0, 1, 10 };
        char const* titles[] = { "-10", "-1", "Reset", "+1", "+10" };
        for (int i = 0; i < 5; ++i) button(titles[i], menu_selector(ReplayGuideMenu::onOffset), { -132.f + i * 66.f, 143.f }, 0.45f)->setTag(changes[i]);
        button(replayGuide.clockMode == replay_guide_policy::ClockMode::PhysicsTicks ? "Clock: standard" : "Clock: raw counter",
            menu_selector(ReplayGuideMenu::onClock), { 0.f, 111.f }, 0.48f);
        button("Import .gdr2", menu_selector(ReplayGuideMenu::onImport), { -122.f, 74.f }, 0.48f);
        button(replayGuide.enabled ? "Disable" : "Arm guide", menu_selector(ReplayGuideMenu::onToggle), { 0.f, 74.f });
        button("Clear", menu_selector(ReplayGuideMenu::onClear), { 122.f, 74.f });
        button("Help / limits", menu_selector(ReplayGuideMenu::onHelp), { 0.f, 36.f }, 0.45f);
        refreshStatus(0.f);
        schedule(schedule_selector(ReplayGuideMenu::refreshStatus), 0.25f);
        return true;
    }
public:
    static void open() {
        auto* menu = new ReplayGuideMenu();
        if (menu->init()) { menu->autorelease(); menu->show(); }
        else delete menu;
    }
};

namespace {
    void openReplayGuideMenu() {
        if (auto* layer = GameManager::get()->m_playLayer; layer && layer->m_level) ReplayGuideMenu::open();
    }
}

// In-game menu: five F3 presses in a level. Stage, the main switches,
// status, and shortcuts to all settings / copy log / forget level.
class BufferMenu : public geode::Popup {
    struct Option {
        char const* key;    // mod setting, or nullptr for the runtime path view
        char const* label;
    };
    static constexpr Option OPTIONS[] = {
        { "low-latency", "Low latency" },
        { "robust-saves", "Robust saves" },
        { "orb-align", "Orb alignment" },
        { "orb-timing", "Orb timing" },
        { "manual-route", "Memory-route priority" },
        { "level-memory", "Level memory" },
        { "more-time-death-spots", "More time (death spots)" },
        { "ship-buffer", "Ship buffering" },
        { "ufo-smart", "Smart UFO" },
        { "ball-smart", "Smart ball" },
        { "swing-smart", "Smart swing" },
        { "cbf-sync", "CBF sync" },
        { "predict-moving-objects", "Predict moving objects" },
        { nullptr, "Path view (F10)" },
        { "training-mode", "Training (hints only)" },
        { "death-heatmap", "Death heatmap" },
        { "save-ding", "Ding on save" },
        { "performance-mode", "Performance mode" },
        { "explain-inputs", "Explain inputs (debug)" },
    };

    // v2.50: cute theme. v2.75: colour themes (setting "Menu theme")
    struct Theme {
        ccColor3B main, soft, accent, bg;
        char const* button;
    };

public:
    static Theme currentTheme() {
        auto name = Mod::get()->getSettingValue<std::string>("menu-theme");
        if (name == "Blue") {
            return { { 120, 180, 255 }, { 205, 228, 255 }, { 170, 210, 255 }, { 170, 205, 255 }, "GJ_button_06.png" };
        }
        if (name == "Green") {
            return { { 120, 230, 150 }, { 210, 255, 220 }, { 180, 240, 200 }, { 170, 235, 190 }, "GJ_button_01.png" };
        }
        if (name == "Dark") {
            return { { 200, 160, 255 }, { 225, 225, 235 }, { 170, 170, 190 }, { 90, 85, 110 }, "GJ_button_04.png" };
        }
        return { { 255, 150, 205 }, { 255, 205, 230 }, { 215, 190, 255 }, { 255, 195, 235 }, "GJ_button_02.png" };
    }

private:
    Theme m_t = currentTheme();

    CCLabelBMFont* m_stage = nullptr;
    CCLabelBMFont* m_status = nullptr;
    std::vector<CCLabelBMFont*> m_labels;

    static CCSprite* heart(float scale, ccColor3B color) {
        auto* sprite = CCSprite::create("heart.png"_spr);
        sprite->setScale(scale);
        sprite->setColor(color);
        return sprite;
    }

    static void pulse(CCNode* node, float scale) {
        node->runAction(CCRepeatForever::create(CCSequence::create(CCEaseSineInOut::create(CCScaleTo::create(0.45f, scale * 1.18f)),
            CCEaseSineInOut::create(CCScaleTo::create(0.45f, scale)), nullptr)));
    }

    // hearts and sparkles drifting up behind the switches; the tag holds the rise time (x10)
    void addFloaters() {
        for (int i = 0; i < 9; ++i) {
            bool sparkle = i % 3 == 2;
            auto* sprite = sparkle ? CCSprite::create("sparkle.png"_spr) : heart(0.3f + 0.05f * (i % 3), i % 2 ? m_t.main : m_t.accent);
            if (sparkle) {
                sprite->setScale(0.35f);
            }
            sprite->setOpacity(0);
            sprite->setPosition({ 20.f + 340.f * ((i * 37) % 100) / 100.f, 20.f });
            sprite->setTag(50 + 10 * (i % 4));
            sprite->runAction(CCSequence::create(CCDelayTime::create(0.7f * i),
                CCCallFuncN::create(this, callfuncN_selector(BufferMenu::loopFloater)), nullptr));
            m_mainLayer->addChild(sprite, -1);
        }
    }

    void loopFloater(CCNode* node) {
        float rise = node->getTag() / 10.f;
        node->runAction(CCRepeatForever::create(CCSequence::create(
            CCSpawn::create(CCMoveBy::create(rise, { 0.f, 270.f }),
                CCSequence::create(CCFadeTo::create(rise * 0.3f, 110), CCDelayTime::create(rise * 0.4f), CCFadeTo::create(rise * 0.3f, 0),
                    nullptr),
                nullptr),
            CCPlace::create(node->getPosition()), nullptr)));
    }

    void colorLabels() {
        for (size_t i = 0; i < m_labels.size(); ++i) {
            m_labels[i]->setColor(optionValue(OPTIONS[i]) ? m_t.soft : ccColor3B { 170, 160, 185 });
        }
    }

    static bool optionValue(Option const& o) {
        return o.key ? Mod::get()->getSettingValue<bool>(o.key) : buf.showPath;
    }

    void refresh() {
        m_stage->setString(stageText().c_str());
        m_stage->limitLabelWidth(200.f, 0.5f, 0.2f);
        float dt = buf.tickLength > 0.001f ? buf.tickLength : TICK;
        m_status->setString(fmt::format("physics {:.0f}/s  |  CBF {}  |  memory {} spots", 60.f / dt,
            Loader::get()->isModLoaded("syzzi.click_between_frames") ? "on" : "off", memorySpots()).c_str());
        colorLabels();
    }

    void onToggle(CCObject* sender) {
        auto const& o = OPTIONS[sender->getTag()];
        bool value = !optionValue(o);
        if (o.key) {
            Mod::get()->setSettingValue<bool>(o.key, value);
            readSettings();
            saveProfile();
            refreshHeatmap();
        }
        else {
            buf.showPath = value;
            if (buf.pathNode) {
                buf.pathNode->clear();
            }
        }
        say("{} {}", o.label, value ? "on" : "off");
        refresh();
    }

    void onStage(CCObject* sender) {
        cycleStage(sender->getTag());
        refresh();
    }

    void onAllSettings(CCObject*) {
        geode::openSettingsPopup(Mod::get());
    }

    void onCopyLog(CCObject*) {
        exportConsole();
    }

    // v2.75 presets: stage + the switches that matter most, in one click
    void onPreset(CCObject* sender) {
        auto* mod = Mod::get();
        int which = sender->getTag();
        int stage = which == 0 ? 2 : which == 1 ? 3 : 6;  // 2f / 4f / 16f
        mod->setSettingValue<bool>("robust-saves", true);
        mod->setSettingValue<bool>("wave-safety-margin", which != 2);
        mod->setSettingValue<bool>("more-time-death-spots", which != 0);
        mod->setSettingValue<bool>("low-latency", false);
        if (which == 2) {
            mod->setSettingValue<bool>("ship-buffer", true);
            mod->setSettingValue<bool>("performance-mode", false);
            mod->setSettingValue<bool>("training-mode", false);
            mod->setSettingValue<bool>("smart-prediction", true);
            mod->setSettingValue<bool>("orb-align", true);
            mod->setSettingValue<bool>("orb-timing", true);
            mod->setSettingValue<int64_t>("orb-align-ticks",
                std::max<int64_t>(orb_buffer_policy::DEFAULT_WINDOW, mod->getSettingValue<int64_t>("orb-align-ticks")));
            mod->setSettingValue<bool>("wave-v46", false);
            mod->setSettingValue<int64_t>("wave-spam-gap", 6);
            mod->setSettingValue<double>("sim-budget-ms", std::max(30.0, mod->getSettingValue<double>("sim-budget-ms")));
            mod->setSettingValue<bool>("auto-budget", false);
        }
        buf.stage = stage;
        mod->setSavedValue("stage", buf.stage);
        resetPending();
        applyStage();
        readSettings();
        refreshPanel();
        say("preset: {} -> {}", which == 0 ? "Safe" : which == 1 ? "Balanced" : "Aggressive", stageText());
        refresh();
    }

    void onGdr2(CCObject*) {
        openReplayGuideMenu();
    }

    void onRunCheck(CCObject*) {
        benchPending = true;
        say("run check: runs at the start of your next attempt from the beginning (restart the level)");
        FLAlertLayer::create("Run check",
            "Restart the level from the beginning: your longest recorded run is replayed on the hidden player and the "
            "result shows in the console (F9) and in Stats.",
            "OK")->show();
    }

    void onStats(CCObject*) {
        FLAlertLayer::create("Practice stats", statsText(), "OK")->show();
    }

    void onForget(CCObject*) {
        memory.clear();
        pending.active = false;
        memoryDirty = true;
        saveMemory();
        refreshHeatmap();
        say("memory for this level cleared");
        refresh();
    }

    CCMenuItemSpriteExtra* textButton(char const* text, SEL_MenuHandler handler, float scale = 0.6f) {
        auto* sprite = ButtonSprite::create(text, "bigFont.fnt", m_t.button, 0.8f);
        sprite->setScale(scale);
        return CCMenuItemSpriteExtra::create(sprite, this, handler);
    }

protected:
    bool init() {
        if (!Popup::init(380.f, 412.f, "GJ_square04.png")) {
            return false;
        }
        m_bgSprite->setColor(m_t.bg);
        this->setTitle("Click Before Frames");
        if (m_title) {
            m_title->setColor(m_t.soft);
        }
        addFloaters();

        // hearts around the title
        for (float side : { -1.f, 1.f }) {
            auto* h = heart(0.32f, m_t.main);
            h->setRotation(side * 15.f);
            m_mainLayer->addChildAtPosition(h, Anchor::Top, { side * 118.f, -20.f });
            pulse(h, 0.32f);
            auto* sp = CCSprite::create("sparkle.png"_spr);
            sp->setScale(0.25f);
            sp->setColor(m_t.soft);
            m_mainLayer->addChildAtPosition(sp, Anchor::Top, { side * 134.f, -10.f });
            sp->runAction(CCRepeatForever::create(CCRotateBy::create(3.f, side * 360.f)));
        }

        // your own icon, with a little heart
        auto* gm = GameManager::get();
        auto* icon = SimplePlayer::create(gm->getPlayerFrame());
        icon->updatePlayerFrame(gm->getPlayerFrame(), IconType::Cube);
        icon->setColor(gm->colorForIdx(gm->getPlayerColor()));
        icon->setSecondColor(gm->colorForIdx(gm->getPlayerColor2()));
        icon->setScale(0.7f);
        m_mainLayer->addChildAtPosition(icon, Anchor::TopLeft, { 34.f, -30.f });
        icon->runAction(CCRepeatForever::create(CCSequence::create(CCEaseSineInOut::create(CCMoveBy::create(0.8f, { 0.f, 3.f })),
            CCEaseSineInOut::create(CCMoveBy::create(0.8f, { 0.f, -3.f })), nullptr)));
        auto* iconHeart = heart(0.2f, m_t.main);
        m_mainLayer->addChildAtPosition(iconHeart, Anchor::TopLeft, { 52.f, -16.f });
        pulse(iconHeart, 0.2f);

        // stage row
        auto* prev = CCMenuItemSpriteExtra::create(CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png"), this,
            menu_selector(BufferMenu::onStage));
        prev->setTag(-1);
        prev->setScale(0.6f);
        prev->m_baseScale = 0.6f;
        m_buttonMenu->addChildAtPosition(prev, Anchor::Top, { -130.f, -52.f });
        auto* nextSprite = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        nextSprite->setFlipX(true);
        auto* next = CCMenuItemSpriteExtra::create(nextSprite, this, menu_selector(BufferMenu::onStage));
        next->setTag(1);
        next->setScale(0.6f);
        next->m_baseScale = 0.6f;
        m_buttonMenu->addChildAtPosition(next, Anchor::Top, { 130.f, -52.f });
        m_stage = CCLabelBMFont::create("", "bigFont.fnt");
        m_mainLayer->addChildAtPosition(m_stage, Anchor::Top, { 0.f, -52.f });

        // switches, two columns
        constexpr int ROWS = 10;
        for (int i = 0; i < static_cast<int>(std::size(OPTIONS)); ++i) {
            int col = i / ROWS;
            int row = i % ROWS;
            CCPoint at { col == 0 ? -165.f : 15.f, -86.f - row * 24.f };
            auto* toggler = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(BufferMenu::onToggle), 0.55f);
            toggler->setTag(i);
            toggler->toggle(optionValue(OPTIONS[i]));
            m_buttonMenu->addChildAtPosition(toggler, Anchor::Top, at);
            auto* label = CCLabelBMFont::create(OPTIONS[i].label, "bigFont.fnt");
            label->setAnchorPoint({ 0.f, 0.5f });
            label->limitLabelWidth(140.f, 0.38f, 0.2f);
            m_mainLayer->addChildAtPosition(label, Anchor::Top, at + CCPoint { 16.f, 0.f });
            m_labels.push_back(label);
        }

        // Dedicated in-mod picker/manager, in the unused right-column rows.
        m_buttonMenu->addChildAtPosition(textButton("GDR2 guide", menu_selector(BufferMenu::onGdr2), 0.5f), Anchor::Bottom,
            { 92.f, 110.f });

        // status + shortcuts
        m_status = CCLabelBMFont::create("", "chatFont.fnt");
        m_status->setScale(0.55f);
        m_status->setColor(m_t.accent);
        m_mainLayer->addChildAtPosition(m_status, Anchor::Bottom, { 0.f, 56.f });
        m_buttonMenu->addChildAtPosition(textButton("Settings", menu_selector(BufferMenu::onAllSettings), 0.55f), Anchor::Bottom,
            { -132.f, 26.f });
        m_buttonMenu->addChildAtPosition(textButton("Stats", menu_selector(BufferMenu::onStats), 0.55f), Anchor::Bottom, { -45.f, 26.f });
        m_buttonMenu->addChildAtPosition(textButton("Copy log", menu_selector(BufferMenu::onCopyLog), 0.55f), Anchor::Bottom,
            { 37.f, 26.f });
        m_buttonMenu->addChildAtPosition(textButton("Forget", menu_selector(BufferMenu::onForget), 0.55f), Anchor::Bottom,
            { 124.f, 26.f });

        // presets + run check
        char const* presets[] = { "Safe", "Balanced", "Aggressive" };
        for (int i = 0; i < 3; ++i) {
            auto* button = textButton(presets[i], menu_selector(BufferMenu::onPreset), 0.5f);
            button->setTag(i);
            m_buttonMenu->addChildAtPosition(button, Anchor::Bottom, { -132.f + 82.f * i, 82.f });
        }
        m_buttonMenu->addChildAtPosition(textButton("Run check", menu_selector(BufferMenu::onRunCheck), 0.5f), Anchor::Bottom,
            { 124.f, 82.f });

        refresh();
        return true;
    }

public:
    // v2.56: the menu opens at 78% size (the popup's own pop-in animation scales it back to
    // 100%, so it's re-run with the smaller target)
    void show() override {
        Popup::show();
        m_mainLayer->stopAllActions();
        m_mainLayer->setScale(0.1f);
        m_mainLayer->runAction(CCEaseElasticOut::create(CCScaleTo::create(0.5f, MENU_SCALE), 0.6f));
    }

    static constexpr float MENU_SCALE = 0.78f;

    static BufferMenu* create() {
        auto* ret = new BufferMenu();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    static void open() {
        if (auto* menu = create()) {
            menu->show();
        }
    }
};

// Level complete: keep the attempt stats / run-check bookkeeping, without the old
// "was on" end-screen watermark (and, since v2.85, without the "N saves" line either:
// a finished level shows nothing but the game's own screen).
class $modify(BufEndLevelLayer, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();
        benchFinish();  // a completed run is the best recording there is
        benchFlush();
        endAttempt();
    }
};

$on_mod(Loaded) {
    buf.console = Mod::get()->getSettingValue<bool>("debug-console");
    // v2.85: the path view never turns itself on when the game starts. It is a per-session
    // debug view now: F10 (or the menu switch) turns it on, and a fresh GD starts with it off.
    buf.showPath = false;
    recoverGlobals();
    // v2.78: the 16f / 32f / UNLIMITED stages moved CUSTOM (6 -> 8) and OFF (7 -> 10)
    if (!Mod::get()->getSavedValue<bool>("stage-v278", false)) {
        int64_t oldStage = Mod::get()->getSavedValue<int64_t>("stage", 3);
        Mod::get()->setSavedValue("stage", oldStage == 6 ? 8 : oldStage == 7 ? 10 : oldStage);
        Mod::get()->setSavedValue("stage-v278", true);
    }
    buf.stage = std::clamp(static_cast<int>(Mod::get()->getSavedValue<int64_t>("stage", 3)), 0, STAGE_COUNT - 1);
    // v2.62: per-level settings off (switched off once): every level uses the same switches, like v2.43.1
    if (!Mod::get()->getSavedValue<bool>("per-level-v262", false)) {
        Mod::get()->setSettingValue<bool>("per-level-settings", false);
        Mod::get()->setSavedValue("per-level-v262", true);
    }
    // v2.60: low latency is off for every level (switched off once for existing installs too;
    // it's one setting for all levels, not saved per level)
    if (!Mod::get()->getSavedValue<bool>("low-latency-v260", false)) {
        Mod::get()->setSettingValue<bool>("low-latency", false);
        Mod::get()->setSavedValue("low-latency-v260", true);
    }
    // v2.82: the orb alignment window doubles once (was 16t = 4f, often shorter than the
    // approach to a frame-perfect orb); larger custom values are kept as they are.
    if (!Mod::get()->getSavedValue<bool>("orb-window-v282", false)) {
        if (Mod::get()->getSettingValue<int64_t>("orb-align-ticks") < 32) {
            Mod::get()->setSettingValue<int64_t>("orb-align-ticks", 32);
        }
        Mod::get()->setSavedValue("orb-window-v282", true);
    }
    readSettings();
    applyStage();
    if (buf.console) {
        AllocConsole();
        FILE* out = nullptr;
        freopen_s(&out, "CONOUT$", "w", stdout);
        SetConsoleTitleA("Click Before Frames - Live Console");
    }
    if (Loader::get()->isModLoaded("syzzi.click_between_frames")) {
        say("Click Between Frames detected: mid-tick sync {}", buf.cbfSync ? "on" : "off");
    }
    if (Loader::get()->isModLoaded("square3ang.cbfextrapolate")) {
        say("CBF Extrapolate detected: visual only, predictions unaffected");
    }
    say("{} loaded (GD 2.2091 / Geode 6). F3 x5 opens the menu, F6 cycles the stage, F10 shows the path", Mod::get()->getVersion().toVString());
}

class $modify(BufPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::init", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::setupHasCompleted", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::resetLevel", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::resetLevelFromStart", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::loadFromCheckpoint", HOOK_PRIORITY);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (buf.simulating && isGhost(player)) {
            buf.ghostDied = true;
            // v2.30 diagnostics: remember the first thing that kills the press-now ghost
            if (buf.captureKiller && !buf.killerSeen) {
                buf.killerSeen = true;
                buf.killerTick = buf.simTick;
                buf.ghostDeathRect = player->getObjectRect();
                if (object) {
                    buf.killerId = object->m_objectID;
                    buf.killerType = static_cast<int>(object->m_objectType);
                    buf.killerNoTouch = object->m_isNoTouch;
                    buf.killerDisabled = object->m_isDisabled;
                    buf.killerRect = object->getObjectRect();
                }
                else {
                    buf.killerId = 0;
                    buf.killerType = -1;
                }
            }
            return;
        }
        // v2.34: let the game (and noclip / other mods) decide first, and only reset if you
        // really died. With noclip this is called every tick you're inside a spike; resetting
        // before it marked the button released each tick, the next tick pressed it again to
        // match you, and a held button turned into 100-200 clicks a second.
        bool wasDead = player && player->m_isDead;
        PlayLayer::destroyPlayer(player, object);
        if (!player || wasDead || !player->m_isDead) {
            return;
        }
        resetPending();
        buf.appliedInput = false;
        buf.autoReleased = false;
        buf.rapid = 0;
        forgetPress();
        memoryDeath();
        benchFinish();
        refreshHeatmap();
        endAttempt();
        finishDrift(" (died)");
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        // Initialization can itself reset / restore players. Do not use the last
        // level's ghosts or intercept setup inputs while that is in progress.
        dropGhosts();
        attempt_state::RestoreScope restore(buf, beginAttemptRestore, [this] { finishAttemptRestore(this); });
        if (!PlayLayer::init(level, dontCreateObjects)) {
            return false;
        }
        readSettings();
        applyStage();
        exportLines.clear();
        logClock = 0;
        loadMemory(level);
        if (statsKey != memoryKey) {
            statsKey = memoryKey;
            sessionStats = {};
        }
        attemptStats = {};
        benchNeedStart = true;
        benchRecording = false;
        benchBest = {};
        benchBestDirty = false;
        benchBestTicks = benchSavedTicks();
        loadProfile();
        if (buf.saveDing) {
            FMODAudioEngine::sharedEngine()->preloadEffect("counter003.ogg");  // v2.58: no hitch on the first ding
        }
        buf.ghost1 = makeGhost(this);
        buf.ghost2 = makeGhost(this);
        buf.ghostMissingLogged = false;
        buf.ghostLayerBase = buf.ghostLayer->getChildrenCount();

        // In-game console (F9): hidden unless the player opens it.
        constexpr float W = PANEL_W;
        constexpr float H = PANEL_H;
        auto win = CCDirector::get()->getWinSize();
        buf.panel = CCNode::create();
        buf.panel->setPosition({ 8.f, win.height - H - 8.f });
        buf.panel->setZOrder(1000);

        // Background: the game's own blue background art, cropped to the panel and
        // darkened from top to bottom so the text stays readable.
        auto* stencil = CCLayerColor::create({ 255, 255, 255, 255 }, W, H);
        auto* clip = CCClippingNode::create(stencil);
        if (auto* art = CCSprite::create("game_bg_01_001.png")) {
            auto size = art->getContentSize();
            art->setScale(std::max(W / size.width, H / size.height));
            art->setPosition({ W / 2.f, H / 2.f });
            art->setColor({ 40, 120, 255 });
            art->setOpacity(150);
            clip->addChild(art);
        }
        auto* shade = CCLayerGradient::create({ 0, 0, 0, 50 }, { 0, 0, 0, 140 }, { 0.f, -1.f });
        shade->setContentSize({ W, H });
        clip->addChild(shade);
        auto* header = CCLayerColor::create({ 0, 0, 0, 80 }, W, 28.f);
        header->setPosition({ 0.f, H - 28.f });
        clip->addChild(header);
        auto* rule = CCLayerColor::create({ 255, 255, 255, 45 }, W - 16.f, 1.f);
        rule->setPosition({ 8.f, H - 46.f });
        clip->addChild(rule);
        buf.panel->addChild(clip);

        if (auto* frame = CCScale9Sprite::create("GJ_square07.png")) {
            frame->setContentSize({ W, H });
            frame->setPosition({ W / 2.f, H / 2.f });
            frame->setOpacity(190);
            buf.panel->addChild(frame);
        }

        auto* title = CCLabelBMFont::create("Click Before Frames", "goldFont.fnt");
        title->setScale(0.55f);
        title->setAnchorPoint({ 0.f, 0.5f });
        title->setPosition({ 10.f, H - 14.f });
        buf.panel->addChild(title);

        auto* version = CCLabelBMFont::create(Mod::get()->getVersion().toVString().c_str(), "chatFont.fnt");
        version->setScale(0.45f);
        version->setOpacity(150);
        version->setAnchorPoint({ 1.f, 0.5f });
        version->setPosition({ W - 10.f, H - 14.f });
        buf.panel->addChild(version);

        buf.panelTitle = CCLabelBMFont::create("", "bigFont.fnt");
        buf.panelTitle->setScale(0.4f);
        buf.panelTitle->setAnchorPoint({ 0.f, 0.5f });
        buf.panelTitle->setPosition({ 10.f, H - 37.f });
        buf.panel->addChild(buf.panelTitle);

        buf.panelLines.clear();
        for (size_t i = 0; i < PANEL_LINES; ++i) {
            auto* line = CCLabelBMFont::create("", "chatFont.fnt");
            line->setScale(0.55f);
            line->setAnchorPoint({ 0.f, 0.5f });
            line->setPosition({ 10.f, H - 57.f - i * 13.f });
            buf.panel->addChild(line);
            buf.panelLines.push_back(line);
        }

        auto* hint = CCLabelBMFont::create("F6 stage  F3 x5 menu  F8 copy log  F9 console  F10 path  F11 forget", "chatFont.fnt");
        hint->setScale(0.45f);
        hint->setColor({ 160, 190, 255 });
        hint->setAnchorPoint({ 0.5f, 0.5f });
        hint->setPosition({ W / 2.f, 9.f });
        buf.panel->addChild(hint);

        this->addChild(buf.panel);
        refreshPanel();

        buf.usedThisAttempt = false;

        buf.hintLabel = CCLabelBMFont::create("", "bigFont.fnt");
        buf.hintLabel->setColor({ 255, 170, 215 });
        buf.hintLabel->setOpacity(0);
        buf.hintLabel->setPosition({ win.width / 2.f, win.height - 40.f });
        buf.hintLabel->setZOrder(1000);
        this->addChild(buf.hintLabel);

        buf.heatNode = nullptr;
        if (m_progressBar) {
            buf.heatNode = CCDrawNode::create();
            m_progressBar->addChild(buf.heatNode, 5);
            refreshHeatmap();
        }

        // Path view lives in the object layer, so it scrolls with the level.
        buf.pathNode = CCDrawNode::create();
        // v2.48: above the level's shader effects when it has that layer; inside the shader
        // layer, dark or glow shaders could hide the path completely.
        (m_aboveShaderObjectLayer ? m_aboveShaderObjectLayer : m_objectLayer)->addChild(buf.pathNode, 9999);

        return true; // the restore scope synchronizes the final real input state
    }

    // setupHasCompleted can run after init when the level is loaded in stages.
    void setupHasCompleted() {
        attempt_state::RestoreScope restore(buf, beginAttemptRestore, [this] { finishAttemptRestore(this); });
        PlayLayer::setupHasCompleted();
    }

    void onQuit() {
        benchFinish();
        benchFlush();
        benchRecording = false;
        saveMemory();
        // v2.58: changes made in the settings popup during the level are kept for this level;
        // before, leaving the level silently put the old values back.
        saveProfile();
        restoreGlobals();
        buf.hintLabel = nullptr;
        buf.heatNode = nullptr;
        memoryKey.clear();
        dropGhosts();
        PlayLayer::onQuit();
    }

    void resetLevel() {
        attempt_state::RestoreScope restore(buf, beginAttemptRestore, [this] { finishAttemptRestore(this); });
        PlayLayer::resetLevel();
    }

    void resetLevelFromStart() {
        attempt_state::RestoreScope restore(buf, beginAttemptRestore, [this] { finishAttemptRestore(this); });
        PlayLayer::resetLevelFromStart();
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        attempt_state::RestoreScope restore(buf, beginAttemptRestore, [this] { finishAttemptRestore(this); });
        replayGuide.checkpointRestore = checkpoint != nullptr;
        PlayLayer::loadFromCheckpoint(checkpoint);
    }

    void playEndAnimationToPos(CCPoint position) {
        if (buf.simulating) {
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }
};

class $modify(BufEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        bool ok = LevelEditorLayer::init(level, noUI);
        dropGhosts();
        return ok;
    }
};

class $modify(BufHardStreak, HardStreak) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("HardStreak::addPoint", HOOK_PRIORITY);
    }

    void addPoint(CCPoint point) {
        if (buf.simulating) {
            return;
        }
        HardStreak::addPoint(point);
    }
};

class $modify(BufEffectGameObject, EffectGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("EffectGameObject::triggerObject", HOOK_PRIORITY);
    }

    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (buf.simulating) {
            bool interaction = hasType(INTERACT_TYPES | STOP_TYPES | SIZE_TYPES, this) || speedPortalValue(m_objectID) > 0.f;
            if (!interaction && !visualMotionTrigger(this)) unmodeledMotionEffect("native effect callback during ghost run");
            return;
        }
        invalidateMovingPrediction();
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};

// Spawn and Stop/Pause/Resume override EffectGameObject::triggerObject, so a
// base-class hook alone neither invalidates their real changes nor suppresses
// a speculative virtual call. Keep these paths separate from the scalar graph.
class $modify(BufSpawnTrigger, SpawnTriggerGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("SpawnTriggerGameObject::triggerObject", HOOK_PRIORITY);
    }
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (buf.simulating) { unmodeledMotionEffect("native spawn callback during ghost run"); return; }
        invalidateMovingPrediction();
        SpawnTriggerGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};

class $modify(BufTriggerControl, TriggerControlGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("TriggerControlGameObject::triggerObject", HOOK_PRIORITY);
    }
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (buf.simulating) { unmodeledMotionEffect("native trigger-control callback during ghost run"); return; }
        invalidateMovingPrediction();
        TriggerControlGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};

class $modify(BufGameObject, GameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GameObject::playShineEffect", HOOK_PRIORITY);
    }

    void playShineEffect() {
        if (buf.simulating) {
            return;
        }
        GameObject::playShineEffect();
    }
};

// v2.85: orbs, pads and dash orbs spawn a ring when they are used. The hidden predictions use
// them constantly (at a few hundred clicks a second that is hundreds of rings piling up on the
// same orb, and a dash orb that looks like one huge ring), so a ring the ghost activates no
// longer draws anything: only rings you actually hit show their effect.
class $modify(BufRingObject, RingObject) {
    void spawnCircle() {
        if (buf.simulating) {
            return;
        }
        RingObject::spawnCircle();
    }
};

// v2.85: same for the circle waves (dash orbs, portals, pad effects). They are purely visual,
// so the prediction keeps them but hides them; the wave still finishes and removes itself.
class $modify(BufCircleWave, CCCircleWave) {
    bool init(float startRadius, float endRadius, float duration, bool fadeIn, bool easeOut) {
        if (!CCCircleWave::init(startRadius, endRadius, duration, fadeIn, easeOut)) {
            return false;
        }
        if (buf.simulating) {
            this->setVisible(false);
        }
        return true;
    }
};

class $modify(BufPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayerObject::playSpiderDashEffect", HOOK_PRIORITY);
        // v2.18: run before Click Between Frames, so this sees each physics tick once, with
        // its full dt, and CBF's mid-tick clicks arrive while inRealUpdate is set.
        (void)self.setHookPriority("PlayerObject::update", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::incrementJumps", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::ringJump", HOOK_PRIORITY);
    }

    // Runs 240x/sec per player. Ghost steps (during a simulation) skip straight to
    // the original; F6 is no longer polled here (see BufKeyboard below).
    void update(float dt) {
        if (buf.simulating || buf.restoreDepth > 0) {
            PlayerObject::update(dt);
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        bool isP1 = layer && this == layer->m_player1;
        struct WorldStepScope {
            bool previous = worldAlreadyAdvanced;
            explicit WorldStepScope(bool realPlayer) { worldAlreadyAdvanced = previous || realPlayer; }
            ~WorldStepScope() { worldAlreadyAdvanced = previous; }
        } worldStep(layer && (isP1 || this == layer->m_player2));
        // GD has already applied move actions before either real player's update.
        // Deferred delivery/live prediction and CBF inputs here must reuse that
        // first world pose, not advance an easing curve twice for one game step.
        auto const attempt = buf.attemptSerial;
        if (isP1) {
            // Sample before predictions / CBF callbacks, including the first tick
            // after startpos, checkpoint or 0%. Never use the last run's step size.
            attempt_state::observeStep(buf, dt);
            setTemporaryBypass(layer, bypassKeyDown());
            if (!gameHasFocus()) {
                buf.menuShortcut.reset();
            }
            ++tickCount;
            ++logClock;
            if (buf.avoidMovers || buf.predictMovers) updateWatched();
            if (buf.enabled && !buf.temporaryBypass) {
                buf.usedThisAttempt = true;
            }
            if (buf.panelDirty) {
                buf.panelDirty = false;
                refreshPanel();
            }
            if (benchNeedStart) {
                benchNeedStart = false;
                if (benchPending) {
                    benchPending = false;
                    benchCheck(layer, this);
                }
                benchStart(layer, this);
            }
            driftStep(this);
            memoryTick();
            observeReplayGuide(layer);
            if (buf.enabled && !buf.temporaryBypass) {
                deliverPending(layer, this);
                livePath(layer, this);
            }
        }

        if (isP1) {
            // v2.37: getPosition() is updated every physics step; PlayerObject::m_position lags
            // behind, which kept CBF sync, the drift check, path view and memory slices off.
            buf.tickStartX = getPosition().x;
            buf.inRealUpdate = true;
        }
        PlayerObject::update(dt);
        if (isP1) {
            buf.inRealUpdate = false;
            // A restart inside update must not turn a startpos teleport into tickDx.
            if (attempt == buf.attemptSerial) {
                benchStep(this);
                float dx = getPosition().x - buf.tickStartX;
                if (std::abs(dx) > 0.01f) {
                    buf.tickDx = dx;
                }
            }
        }
    }

    void incrementJumps() {
        if (buf.simulating) {
            return;
        }
        PlayerObject::incrementJumps();
    }

    // v2.24: the ghost runs the real player's code, which also spawns visual effects
    // (circles, bump waves, trail fade-outs, spider run sprites, rotation actions). None
    // of it matters for physics, and some of it was added to the real level, so ghosts
    // skip all of it.
    bool ghostEffect() {
        return buf.simulating && isGhost(this);
    }

    void spawnCircle() {
        if (!ghostEffect()) PlayerObject::spawnCircle();
    }

    void spawnDualCircle() {
        if (!ghostEffect()) PlayerObject::spawnDualCircle();
    }

    void spawnPortalCircle(ccColor3B color, float startRadius) {
        if (!ghostEffect()) PlayerObject::spawnPortalCircle(color, startRadius);
    }

    void spawnScaleCircle() {
        if (!ghostEffect()) PlayerObject::spawnScaleCircle();
    }

    void playBumpEffect(int objectType, GameObject* object) {
        if (!ghostEffect()) PlayerObject::playBumpEffect(objectType, object);
    }

    void playSpawnEffect() {
        if (!ghostEffect()) PlayerObject::playSpawnEffect();
    }

    void createFadeOutDartStreak() {
        if (!ghostEffect()) PlayerObject::createFadeOutDartStreak();
    }

    void fadeOutStreak2(float duration) {
        if (!ghostEffect()) PlayerObject::fadeOutStreak2(duration);
    }

    void playDynamicSpiderRun() {
        if (!ghostEffect()) PlayerObject::playDynamicSpiderRun();
    }

    void animatePlatformerJump(float scale) {
        if (!ghostEffect()) PlayerObject::animatePlatformerJump(scale);
    }

    void runBallRotation(float speed) {
        if (!ghostEffect()) PlayerObject::runBallRotation(speed);
    }

    void runBallRotation2() {
        if (!ghostEffect()) PlayerObject::runBallRotation2();
    }

    void runNormalRotation(bool notNormalMode, float speed) {
        if (!ghostEffect()) PlayerObject::runNormalRotation(notNormalMode, speed);
    }

    void toggleGhostEffect(GhostType type) {
        if (!ghostEffect()) PlayerObject::toggleGhostEffect(type);
    }

    void activateStreak() {
        if (!ghostEffect()) PlayerObject::activateStreak();
    }

    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (buf.simulating) {
            return;
        }
        PlayerObject::playSpiderDashEffect(from, to);
    }

    void ringJump(RingObject* ring, bool skipCheck) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(this)) {
                return;
            }
            if (buf.orbsUsed.contains(ring)) {
                return;
            }
            snapshotObject(ring);
            // The game can refuse ringJump. Require a real impulse/gravity change
            // OR GD recording the ring's use (custom/toggle orbs need no impulse).
            double vy = m_yVelocity;
            bool upsideDown = m_isUpsideDown;
            bool dashing = m_isDashing;
            bool recordedBefore = m_usedRings.contains(ring->m_uniqueID);
            bool usedStepBefore = m_usedRingThisStep;
            PlayerObject::ringJump(ring, skipCheck);
            if (orb_buffer_policy::activated(m_yVelocity != vy || m_isUpsideDown != upsideDown || m_isDashing != dashing,
                    recordedBefore, m_usedRings.contains(ring->m_uniqueID), usedStepBefore, m_usedRingThisStep)) {
                buf.orbsUsed.insert(ring);
                if (buf.orbUsedTick < 0) {
                    buf.orbUsedTick = buf.simTick;
                    buf.usedOrb = ring;
                }
            }
            return;
        }
        PlayerObject::ringJump(ring, skipCheck);
    }

    // Dash orbs don't go through ringJump.
    void startDashing(DashRingObject* ring) {
        if (buf.simulating && isGhost(this)) {
            // Tick-zero contacts can activate a dash before playerTouchedRing
            // runs. Snapshot it here too, before GD claims/mutates the real orb.
            snapshotObject(ring);
        }
        PlayerObject::startDashing(ring);
        if (buf.simulating && isGhost(this) && m_isDashing && m_dashRing == ring) {
            buf.orbsUsed.insert(ring);
            if (buf.orbUsedTick < 0) {
                buf.orbUsedTick = buf.simTick;
                buf.usedOrb = ring;
            }
        }
    }
};

// Shortcuts use the game's keyboard events, so they only fire while GD has focus.
class $modify(BufKeyboard, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(enumKeyCodes key, bool isKeyDown, bool isKeyRepeat, double timestamp) {
        auto* layer = GameManager::get()->m_playLayer;
        bool openMenu = buf.menuShortcut.onEvent(key == KEY_F3, isKeyDown, isKeyRepeat, layer != nullptr);
        if (layer && key == KEY_Tab) {
            setTemporaryBypass(layer, isKeyDown);
            // Keep GD's own Tab handling, but never let a rebound mod shortcut
            // change the stage or announce anything on this silent override key.
            return CCKeyboardDispatcher::dispatchKeyboardMSG(key, isKeyDown, isKeyRepeat, timestamp);
        }
        // Reserve F3 so the first four presses cannot collide with other shortcuts.
        if (layer && key == KEY_F3) {
            if (openMenu) {
                if (!layer->m_isPaused) {
                    layer->pauseGame(true);
                }
                BufferMenu::open();
            }
            return true;
        }
        if (isKeyDown && !isKeyRepeat && layer) {
            int k = static_cast<int>(key);
            auto is = [&](int i) { return buf.keys[i] != 0 && k == buf.keys[i]; };
            if (is(0)) {
                cycleStage();
            }
            else if (is(2)) {
                buf.panelOpen = !buf.panelOpen;
                refreshPanel();
            }
            else if (is(1)) {
                exportConsole();
            }
            else if (is(4)) {
                memory.clear();
                pending.active = false;
                memoryDirty = true;
                saveMemory();
                say("memory for this level cleared");
            }
            else if (is(3)) {
                buf.showPath = !buf.showPath;
                if (buf.pathNode) {
                    buf.pathNode->clear();
                }
                say("path view {}", buf.showPath ? "on" : "off");
            }
        }
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, isKeyDown, isKeyRepeat, timestamp);
    }
};

class $modify(BufBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerTouchedRing", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::flipGravity", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::gameEventTriggered", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerWillSwitchMode", HOOK_PRIORITY);
    }

    // During a simulation the ghost may use each object once; the real activation
    // state is snapshotted and restored afterwards so the real player is unaffected.
    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (buf.simulating) {
            if (!isGhost(player) || !object) {
                return false;
            }
            // Both ghosts may independently pass the same gravity portal in dual.
            // Keep the object snapshot shared, but the activation guard per ghost.
            bool waveGravity = player->m_isDart && hasType(GRAVITY_PORTAL_TYPES, object);
            if (waveGravity) {
                if (!buf.gravityPortals.activate(object, player == buf.ghost2)) {
                    return false;
                }
                snapshotObject(object);
                return true;
            }
            if (!buf.smart) {
                return false;
            }
            // v2.16: an orb can be checked on every tick you're inside it. Before, the first
            // check already "spent" it, so the ghost could only click an orb on the very
            // first tick it touched it. Now an orb is only spent once the ghost used it.
            if (typeinfo_cast<RingObject*>(object)) {
                if (buf.orbsUsed.contains(object)) {
                    return false;
                }
                snapshotObject(object);
                return true;
            }
            if (buf.simUsed.contains(object)) {
                return false;
            }
            snapshotObject(object);
            return true;
        }
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }

    void collisionCheckObjects(PlayerObject* player, std::vector<GameObject*>* objects, int objectCount, float dt) {
        if (!buf.simulating) {
            // Discover motion during real collision queries as well as searches.
            // Otherwise the first orb-only input never got a movement history.
            if (buf.restoreDepth == 0 && (buf.avoidMovers || buf.predictMovers) && objects &&
                static_cast<GJBaseGameLayer*>(this) == static_cast<GJBaseGameLayer*>(GameManager::get()->m_playLayer)) {
                int count = std::min(std::max(0, objectCount), static_cast<int>(objects->size()));
                for (int i = 0; i < count; ++i) {
                    if (motionRelevant((*objects)[i])) watchObject((*objects)[i], false);
                }
            }
            GJBaseGameLayer::collisionCheckObjects(player, objects, objectCount, dt);
            return;
        }
        static std::vector<GameObject*> relevant;
        relevant.clear();
        int sourceCount = objects ? std::min(std::max(0, objectCount), static_cast<int>(objects->size())) : 0;
        if (buf.predictMovers && !movers.empty()) {
            // GD's section lists describe the real scene, not the temporarily
            // predicted one. Include movers entering from a different section.
            checkMovingCoverage(player, dt);
        }
        else nearbyMovers.clear();
        int extra = static_cast<int>(nearbyMovers.size());
        if (static_cast<int>(relevant.capacity()) < sourceCount + extra) relevant.reserve(sourceCount + extra);

        // Hot loop: only nearby moved objects supplement the original section
        // list; a per-collision-check set prevents processing one mover twice.
        uint64_t keep = buf.smart ? (COLLIDING_TYPES | INTERACT_TYPES) : COLLIDING_TYPES;
        if (player->m_isDart) keep |= GRAVITY_PORTAL_TYPES;
        bool haveRect = false;
        CCRect ghostRect;
        for (int i = 0; i < sourceCount + extra; ++i) {
            auto* object = i < sourceCount ? (*objects)[i] : movers[nearbyMovers[i - sourceCount]].object;
            if (!object) continue;
            if (object->m_isGroupDisabled || object->m_isGroupDisabledTemp || object->m_isNoTouch) continue;
            auto moved = moverIndices.find(object);
            if (moved != moverIndices.end()) {
                if (!checkedMovers.insert(object).second) continue;
                if (buf.avoidMovers && moverChangesPosition(movers[moved->second])) buf.sawMover = true;
            }
            // Mirror portals only change the camera. Keep predicting in world coordinates,
            // without forwarding them to the real layer or terminating the ghost path.
            if (object->m_objectType == GameObjectType::InverseMirrorPortal ||
                object->m_objectType == GameObjectType::NormalMirrorPortal) {
                continue;
            }
            auto type = static_cast<unsigned>(object->m_objectType);
            uint64_t bit = type < 64 ? (1ull << type) : 0;
            if (keep & bit) {
                // v2.31: a hazard you're touching right now while alive is one the game doesn't
                // let kill you (a spike made to follow the player, noclip...). Seen in GRIEF:
                // a spike always sitting exactly on the player killed every wave prediction on
                // its first tick.
                // Decided on the first ticks and kept by object, so a spike that follows you
                // stays ignored even when "predict moving objects" moves it along.
                if (!buf.simDisabled.empty() && buf.simDisabled.contains(object)) {
                    continue;
                }
                if (buf.haveRealRect && (bit & HAZARD_TYPES)) {
                    if (!buf.harmless.empty() && buf.harmless.contains(object)) {
                        continue;
                    }
                    if (buf.simTick <= 1) {
                        // "Touching now" means the REAL starting hitbox, not
                        // an eased hazard that moves into us on a future tick.
                        auto r = moved != moverIndices.end() ? movers[moved->second].originalRect : object->getObjectRect();
                        if (r.intersectsRect(buf.coreRect1) || r.intersectsRect(buf.coreRect2)) {
                            buf.harmless.insert(object);
                            continue;
                        }
                    }
                }
                relevant.push_back(object);
                if (buf.trackMovers && (COLLIDING_TYPES & bit)) {
                    watchObject(object);
                }
                continue;
            }
            if (!buf.smart) {
                continue;
            }
            bool stop = (STOP_TYPES & bit) != 0;
            bool size = (SIZE_TYPES & bit) != 0;
            float speed = (stop || size) ? 0.f : speedPortalValue(object->m_objectID);
            if (!stop && !size && speed <= 0.f) {
                continue;
            }
            if (!haveRect) {
                ghostRect = player->getObjectRect();
                haveRect = true;
            }
            if (ghostRect.intersectsRect(object->getObjectRect())) {
                if (stop) {
                    buf.ghostHitPortal = true;
                }
                else if (size) {
                    bool mini = object->m_objectType == GameObjectType::MiniSizePortal;
                    if ((player->m_vehicleSize < 1.f) != mini) {
                        player->togglePlayerScale(mini, true);
                    }
                }
                else {
                    player->m_playerSpeed = speed;
                }
            }
        }
        GJBaseGameLayer::collisionCheckObjects(player, &relevant, static_cast<int>(relevant.size()), dt);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (buf.restoreDepth > 0) {
            // GD / startpos mods restore their own buttons. Do not buffer those
            // events, learn tap lengths from them, or replay them on the next tick.
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }
        if (!buf.simulating && button == 1 && !buf.injecting) {
            auto* p1 = this->m_player1;
            if (down || (p1 && (p1->m_isDart || p1->m_isRobot))) {
                finishDrift("");
            }
            recordRealInput(down, p1);
        }
        if (!buf.simulating && button == 1 && !buf.injecting) {
            // v2.21 performance log: what this click cost, measured around the whole decision.
            buf.simRuns = 0;
            buf.simTicks = 0;
            auto start = std::chrono::steady_clock::now();
            bool held = intercept(this, down, isPlayer1);
            sweepGhostLayer();
            if (buf.perfLog && buf.simRuns > 0) {
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                say("perf: {:.2f} ms, {} runs, {} ghost ticks ({:.1f} us/tick)", ms, buf.simRuns, buf.simTicks,
                    ms * 1000.0 / static_cast<double>(std::max(1L, buf.simTicks)));
            }
            if (held) {
                return;
            }
        }
        if (!buf.simulating && button == 1) {
            benchInput(down);  // v2.75: what the game really gets (your clicks and delayed ones)
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(player)) {
                return;
            }
            snapshotObject(ring);
            buf.touchedOrb = true;
            if (buf.firstOrbTick < 0) {
                buf.firstOrbTick = buf.simTick;
                buf.firstOrb = ring;
            }
            if (buf.firstOrb == ring) {
                buf.lastFirstOrbTick = buf.simTick;
            }
        }
        GJBaseGameLayer::playerTouchedRing(player, ring);

        // v2.2 calculation mode: assume you click every orb you touch, on time. Without
        // this the ghost (which only has the one click being tested) misses the next orb in a
        // chain, falls, and the mod thinks a perfectly good click is a death.
        if (buf.simulating && buf.orbClick && !player->m_controlsDisabled) {
            bool first = player == buf.ghost1;
            bool& held = first ? buf.held1 : buf.held2;
            bool& autoClick = first ? buf.auto1 : buf.auto2;
            int& autoAt = first ? buf.autoAt1 : buf.autoAt2;
            if (buf.orbClickDelay > 0) {
                if (!held && autoAt == -1) {
                    autoAt = buf.simTick + buf.orbClickDelay;  // v2.26: click later inside the orb
                }
            }
            else if (!held && !autoClick) {
                autoClick = player_input_state::applyGhostJump(*player, true, PlayerButton::Jump);
            }
        }
    }

    // Gravity portals / blue pads / blue orbs: flip only the ghost, no layer effects.
    void flipGravity(PlayerObject* player, bool flip, bool noEffects) {
        if (buf.simulating) {
            if (isGhost(player) && (buf.smart || player->m_isDart)) {
                bool before = player->m_isUpsideDown;
                player->flipGravity(flip, true);
                if (player->m_isDart && before != player->m_isUpsideDown) {
                    buf.waveGravityChanged = true;
                }
            }
            return;
        }
        GJBaseGameLayer::flipGravity(player, flip, noEffects);
    }

    // Never let ghost activity fire event triggers in the real level.
    void gameEventTriggered(GJGameEvent event, int material, int playerID) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::gameEventTriggered(event, material, playerID);
    }

    // v2.74: nothing the hidden ghost touches during a prediction may change the real level.
    // Toggle orbs, orbs / pads / collectibles with groups, item and counter triggers could
    // otherwise toggle or spawn groups and change item counters for real (once per
    // prediction run, many times a click), which broke triggers in some levels.
    void toggleGroupTriggered(int group, bool activate, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (buf.simulating) {
            // Player/orb-generated group effects are not in the autonomous queue
            // history. Do not reuse a cached world through that unknown branch or
            // call getGroup(), which can allocate in the real layer.
            if (group > 0 && static_cast<size_t>(group) < this->m_groups.size()) {
                if (auto* objects = this->m_groups[group]; objects && objects->count() > 0) {
                    unmodeledMotionEffect("player-generated group effect / spawn");
                    if (!activate) for (auto* object : CCArrayExt<GameObject*>(objects)) buf.simDisabled.insert(object);
                }
            }
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::toggleGroupTriggered(group, activate, remapKeys, triggerID, controlID);
    }

    void spawnGroup(int group, bool ordered, double delay, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated spawn");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::spawnGroup(group, ordered, delay, remapKeys, triggerID, controlID);
    }

    void toggleGroup(int id, bool activate) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated group toggle");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::toggleGroup(id, activate);
    }

    void pickupItem(EffectGameObject* object) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated item activation");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::pickupItem(object);
    }

    void updateCounters(int itemId, int value) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated counter activation");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::updateCounters(itemId, value);
    }

    void activateItemEditTrigger(ItemTriggerGameObject* object) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated item edit");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::activateItemEditTrigger(object);
    }

    void activateItemCompareTrigger(ItemTriggerGameObject* object, std::vector<int> const& remapKeys) {
        if (buf.simulating) {
            unmodeledMotionEffect("player-generated item compare");
            return;
        }
        invalidateMovingPrediction();
        GJBaseGameLayer::activateItemCompareTrigger(object, remapKeys);
    }

    // Safety net in case a mode portal slips through: end prediction, change nothing.
    void playerWillSwitchMode(PlayerObject* player, GameObject* object) {
        if (buf.simulating) {
            buf.ghostHitPortal = true;
            return;
        }
        GJBaseGameLayer::playerWillSwitchMode(player, object);
    }
};
