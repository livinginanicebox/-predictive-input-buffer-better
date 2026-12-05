// Click Before Frames v3.9 (Geometry Dash 2.2091 / Geode v6.1: all 19 easing styles at any move time,
// orb alignment, full ghost state, drift check, F3 x4 menu, hold Tab bypass, in-game console on F9)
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
#include "wave_rescue_policy.hpp"
#include "menu_shortcut.hpp"
#include "bypass_policy.hpp"
#include "survival_policy.hpp"
#include "mover_policy.hpp"
#include <Geode/Geode.hpp>
#include <Geode/modify/CCCircleWave.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJEffectManager.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <map>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RingObject.hpp>
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <climits>
#include <cmath>
#include <complex>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace {
    constexpr int HOOK_PRIORITY = -1000000;
    // v2.96: Tab, as a Windows virtual-key code (GD's enumKeyCodes use the same numbers, so
    // this works both for the keyboard event and for GetAsyncKeyState).
    constexpr int BYPASS_VK = 0x09;
    constexpr float TICK = 0.25f;
    constexpr size_t PANEL_LINES = 8;
    constexpr int SPIDER_LAND = 20;  // v2.15: ticks on a surface after a spider input = safe (v2.81: 12 -> 20, spikes just past the landing were unseen)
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
    // v2.97.1: a survival pick has to live at least this much longer than what you are doing
    // (12 ticks = 3 frames at 60 fps), so a scan never presses or lets go over noise.
    constexpr int SURVIVAL_MARGIN = 12;

    // v2.95 (Geode v6 / GD 2.2091): Mod::getSaveDir() returns an asp::fs::Path now. The level
    // memory, run check and console export below stay on std::filesystem, so the save dir is
    // converted once via native() (UTF-16 on Windows), keeping user names outside the ANSI
    // codepage working.
    std::filesystem::path saveDirPath() {
        return std::filesystem::path(Mod::get()->getSaveDir().native());
    }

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

    // Objects that can move or rotate and affect a prediction (colliding solids/hazards/slopes
    // plus interactive orbs, pads, gravity portals and size portals).
    constexpr uint64_t MOVER_TYPES = COLLIDING_TYPES | INTERACT_TYPES | GRAVITY_PORTAL_TYPES | SIZE_TYPES;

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

        bool enabled = true;
        // v2.96: holding Tab turns the buffer off for as long as it is held; `stageEnabled`
        // keeps what the F6 stage itself says, so letting go gives that stage straight back.
        bool stageEnabled = true;
        bypass_policy::State bypass;
        menu_shortcut::Counter menuTaps;  // v2.96: 4 quick F3 taps open the menu
        int stage = 0;
        int ticksAll = 2;
        int ticksWave = 2;

        std::deque<QueuedInput> queue;
        int shift = 0;  // delay applied to inputs while the queue is active

        float tickLength = TICK;
        int sinceInput = 999;
        int rapid = 0;

        bool smart = true;
        bool console = false;
        double budgetMs = 6.0;
        bool practiceOnly = true;    // v2.1: only buffer in practice mode
        int groundHorizon = 130;     // v2.1: how far ahead cube/ball/spider predictions look
        int releaseShift = 0;        // v2.1: delay of the last delivered press, reused for its release
        int waveHorizon = 65;        // v2.2: how far ahead wave predictions look (mini = 15 less)
        int flyerHorizon = 80;       // v2.81: ship / UFO / swing look-ahead (was fixed at 48t = 12f)
        bool assumeOrbs = true;      // v2.2: the ghost clicks every orb it touches ("calculation mode")
        bool held1 = false, held2 = false;   // button state the ghosts are meant to be in
        // v2.96.2: a death leaves nothing held. These carry the "start the new body clean" work
        // over to the first physics step of the next body (in practice mode a checkpoint respawn
        // never calls PlayLayer::init, so the old state used to survive it).
        bool attemptReset = false;        // the next live step has to start the body with nothing held
        // v2.97 survival scan: hold / release / tap, whichever lives longest
        bool survivalPick = true;
        int survivalHorizon = 2400;   // ticks each policy may run (2400 = 10 s)
        int survivalStride = 240;     // ticks between scans
        int survivalWindow = 240;     // only step in when what you're doing dies within this
        bool survivalPress = false;   // v2.97.2: off (default) = the scan may only let go, never press
        int survivalTap = 12;         // ticks per half of the tap rhythm
        survival_policy::Action autoAction = survival_policy::Action::None;
        // v2.97.3: the scan let go of a button you were holding. The game stays released until you
        // touch the button again - nothing may re-press it in the meantime (that was a click you
        // never made). Unlike `autoReleased` this is not tied to wave / robot auto-release.
        bool pickReleased = false;
        int autoActionTicks = 0;
        int sinceScan = 0;
        int simTapEvery = 0;          // tap rhythm handed to simulate() for the current run
        bool simPureSurvival = false; // simulate() runs to the death / the cap, never "landed = safe"
        bool auto1 = false, auto2 = false;   // an orb auto-click is currently held on this ghost
        bool orbTiming = true;       // v2.26: orb clicks at specific timings inside the orb
        int orbClickDelay = 0;       // v2.26: ghost orb auto-clicks wait this many ticks into the orb
        int autoAt1 = -1, autoAt2 = -1;      // v2.26: tick a delayed orb auto-click fires (-1 none, -2 done)
        bool orbWasTiming = false;   // v2.26: the last orb save re-timed a press that was already in the orb
        bool orbWasGround = false;   // v2.93: the last orb save moved a ground press (a jump) into an orb
        int orbNowRet = 0;           // v2.87: ticks the click you actually made survived (for the log)

        bool tryBothOrbs = true;     // v2.4: if a run touches an orb and dies, retry with the other orb choice
        bool orbClick = true;        // v2.4: orb choice of the current run
        bool touchedOrb = false;     // v2.4: the current run touched an orb
        bool skipPress = false;      // v2.4: run without pressing anything (auto-release hold check)
        bool avoidMovers = true;     // v2.4: don't buffer when the ghost's path has moving objects
        bool sawMover = false;       // v2.4: a run touched a moving object the prediction did NOT place
        int predictedNow = 0;        // v3.7: moving objects the last prediction placed (menu/export)
        int moverHits = 0;           // v3.7: moving objects this run touched that were not predicted
        int moverHitsPredicted = 0;  // v3.7: moving objects this run touched that WERE predicted
        bool trackMovers = false;    // v2.5.1: watch objects only in this run (not in every search run)
        bool autoRelease = false;    // v2.4: wave auto-release (practice mode only)
        int autoWindow = 6;          // v2.4: hold must die within this many ticks to auto-release
        bool autoReleased = false;   // v2.4: we released for you; your real release is swallowed
        int orbsHeld = 0;            // v3.6: clicks this level that were held onto an orb (menu/log)
        bool autoReleaseToldNormal = false;  // v3.0: said why auto-release is silent in a normal run
        bool autoReleaseToldWeak = false;    // v3.0: said why letting go was not worth doing for you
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
        bool predictMovers = true;   // v2.27 / v3.9: move objects along their active easing curves and motion during predictions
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
        int orbWindow = 16;          // v2.6: how far ahead (ticks) an orb may be for that
        int simTick = 0;             // v2.6: tick of the current run
        GameObject* firstOrb = nullptr; // first orb encountered by this ghost run
        GameObject* usedOrb = nullptr;  // first orb actually activated by this ghost run
        int firstOrbTick = -1;       // v2.6: first tick the current run touched an orb
        int orbUsedTick = -1;        // v2.6: first tick the current run actually used an orb
        int runOrbs = 0;             // v2.90: orbs the ghost clicked for you in the last run (diagnostic)
        int lastOrbTick = -1;        // v2.82: last tick the current run was still inside an orb
        GameObject* orbKeepOrb = nullptr;  // v3.1: the orb YOUR press fired - it is never skipped
        int orbKeepLast = -1;        // v3.1: last tick that press run was still inside an orb
        bool driftCheck = false;     // v2.4: log how far the real player strays from the prediction
        std::vector<CCPoint>* recordPath = nullptr;  // v2.4: ghost1 positions of the current run
        bool showPath = false;       // v2.11: draw the predicted path (F10)
        CCDrawNode* pathNode = nullptr;  // v2.11: owned by the level's object layer
        int pathHoldUntil = 0;       // v2.65: live path waits while a click's path is on screen

        std::unordered_set<GameObject*> simUsed;
        wave_rescue_policy::GravityPortalTracker<GameObject> gravityPortals;
        std::vector<ObjSnapshot> snapshots;
        bool collisionCheckedStep = false;
        CCPoint simStartP1 {};
    } buf;

    std::string stageText();
    void setBypass(bool held);
    bool bypassKeyDown();
    void pollBypass();
    void releaseBypassForMenu();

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

    // v2.4 moving-object guard: last known position of each object the ghost collided with.
    struct Watched {
        double x;
        double y;
        int movedTick;
        double vx = 0.0;   // v2.27: movement per physics step while it's moving
        double vy = 0.0;
        double pvx = 0.0;  // v2.68: the step before (curved paths: how the direction turns)
        double pvy = 0.0;
        double ppvx = 0.0; // 2 steps before (jerk / exponential / bounce / back easing)
        double ppvy = 0.0;
        double rot = 0.0;  // v2.68: rotation, and how much it turns per step
        double vrot = 0.0;
        double pvrot = 0.0;
        int movedSteps = 0;
        bool hasPivot = false;
        double pivotX = 0.0;
        double pivotY = 0.0;
        double pivotStepDeg = 0.0;
        double prevPivotStepDeg = 0.0;
        int pivotTick = -120;
    };
    constexpr int MOVER_TICKS = 120;
    constexpr size_t WATCH_LIMIT = 4096;
    std::unordered_map<GameObject*, Watched> watched;

    struct ActiveMoveCommand {
        prediction_policy::EasedMoveCmd cmd;
        int uniqueID = 0;
        int controlID = 0;
        int createdTick = 0;
        int touchedTick = 0;
    };

    struct ActiveRotateCommand {
        prediction_policy::EasedRotateCmd cmd;
        GameObject* centerObj = nullptr;
        int uniqueID = 0;
        int controlID = 0;
        int createdTick = 0;
        int touchedTick = 0;
    };

    std::vector<ActiveMoveCommand> activeMoveCmds;
    std::vector<ActiveRotateCommand> activeRotateCmds;
    std::vector<prediction_policy::EasedMoveCmd> liveMoveCmds;
    std::vector<prediction_policy::EasedRotateCmd> liveRotateCmds;
    int lastWatchedTick = -1;
    int lastNativeSyncTick = -1;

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
        if (starts("SAVED") || starts("MORE TIME")) return { 120, 255, 140 };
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
        buf.queue.clear();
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
        // v2.97 survival scan
        buf.survivalPick = mod->getSettingValue<bool>("survival-pick");
        buf.survivalHorizon = static_cast<int>(mod->getSettingValue<int64_t>("survival-horizon"));
        buf.survivalStride = static_cast<int>(mod->getSettingValue<int64_t>("survival-stride"));
        buf.survivalWindow = static_cast<int>(mod->getSettingValue<int64_t>("survival-window"));
        buf.survivalPress = mod->getSettingValue<bool>("survival-press");
        buf.survivalTap = static_cast<int>(mod->getSettingValue<int64_t>("survival-tap"));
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
        // v2.96: the stage decides whether the buffer is on at all; a held bypass key only
        // takes it away for as long as it is held, so the stage is back the moment it's up.
        buf.stageEnabled = s.enabled;
        buf.enabled = bypass_policy::bufferActive(buf.stageEnabled, buf.bypass.held);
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
        text += fmt::format("orbs: align {} (ground {}, {}t) timing {} assume {} both {} | held onto an orb this level {} | memory {} ({} spots)\n",
            buf.orbAlign, buf.orbAlignGround, buf.orbWindow, buf.orbTiming, buf.assumeOrbs, buf.tryBothOrbs, buf.orbsHeld, buf.learn,
            memorySpots());
        text += fmt::format("wave: v4.6 {} margin {} horizon {} spam gap {} | robot smart {} | spider smart {} | ship {} (same max delay as every mode)\n",
            buf.waveV46, buf.waveMargin, buf.waveHorizon, buf.spamGap, buf.robotSmart, buf.spiderSmart, buf.shipBuffer);
        text += fmt::format("auto-release: wave {} robot {} dash {} normal runs {} window {} | movers: avoid {} predict {}\n",
            buf.autoRelease, buf.robotAutoRelease, buf.dashAutoRelease, buf.autoNormalRuns, buf.autoWindow, buf.avoidMovers,
            buf.predictMovers);
        text += fmt::format("movers: watched {} | predicted this step {} | touched unpredicted {} predicted {}\n", watched.size(),
            buf.predictedNow, buf.moverHits, buf.moverHitsPredicted);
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
        std::filesystem::create_directories(saveDirPath(), ec);
        std::ofstream(saveDirPath() / "console-export.txt", std::ios::trunc) << text;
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
        buf.rapid = 0;
        buf.autoReleased = false;
        buf.recordPath = nullptr;
        watched.clear();
        activeMoveCmds.clear();
        activeRotateCmds.clear();
        liveMoveCmds.clear();
        liveRotateCmds.clear();
        lastWatchedTick = -1;
        lastNativeSyncTick = -1;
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

    // v2.96: the menu always opens paused, and a bypass held while you sit in the pause
    // menu would be a state you can't see, so it is released as the menu opens.
    void releaseBypassForMenu() {
        if (buf.bypass.held) {
            setBypass(false);
        }
    }

    // v2.96 hold-Tab bypass: hand the game exactly what you are holding right now and drop
    // anything the buffer was still waiting to deliver. Predictions stay off until the key
    // is released, then the same stage and settings are simply back. Nothing is drawn or
    // logged about it - the buffer just steps out of the way while the key is down.
    void setBypass(bool held) {
        if (buf.bypass.held == held) {
            return;
        }
        buf.bypass.held = held;
        resetPending();
        buf.autoReleased = false;
        buf.autoDash = false;
        buf.rapid = 0;
        buf.sinceInput = 999;
        applyStage();
        // a path the buffer drew must not stay on screen while it is bypassed
        if (buf.pathNode) {
            buf.pathNode->clear();
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && buf.appliedInput != buf.realInput) {
            sendButton(layer, buf.realInput);
        }
        refreshPanel();
    }

    // Windows key state for the bypass key. GD's key codes are Windows virtual-key codes,
    // so the same number works here. Only polled while a bypass is active.
    bool bypassKeyDown() {
        return (GetAsyncKeyState(BYPASS_VK) & 0x8000) != 0;
    }

    // Called once per physics step. The keyboard event path already reacts to the press and
    // the release; this catches a key-up that never arrived (alt-tab while holding Tab),
    // which would otherwise leave the buffer bypassed for good. It never starts a bypass.
    void pollBypass() {
        if (!buf.bypass.held) {
            return;
        }
        if (!bypassKeyDown()) {
            setBypass(false);
        }
    }

    void pressGhost(PlayerObject* ghost, bool down) {
        (ghost == buf.ghost1 ? buf.held1 : buf.held2) = down;
        if (down) {
            ghost->pushButton(PlayerButton::Jump);
        }
        else {
            ghost->releaseButton(PlayerButton::Jump);
        }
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
        ghost->m_holdingButtons = real->m_holdingButtons;
        ghost->m_jumpBuffered = real->m_jumpBuffered;
        ghost->m_wasJumpBuffered = real->m_wasJumpBuffered;
        ghost->m_stateJumpBuffered = real->m_stateJumpBuffered;
        ghost->m_stateRingJump = real->m_stateRingJump;
        ghost->m_stateRingJump2 = real->m_stateRingJump2;
        ghost->m_wasRobotJump = real->m_wasRobotJump;
        ghost->m_touchedRing = real->m_touchedRing;
        ghost->m_touchedPad = real->m_touchedPad;
        ghost->m_touchedGravityPortal = real->m_touchedGravityPortal;
        if (!buf.fullState) {
            return;
        }

        // v2.8: everything else the physics step reads, so every mode matches the real
        // player: cube / ball / ufo / wave / robot / spider / swing, mini, upside down,
        // reverse (going left), sideways, dual. copyAttributes() doesn't carry most of
        // it, the slope state above all (wave and cube riding slopes drifted without it).
        ghost->m_reverseSync = real->m_reverseSync;
        ghost->m_reverseRelated = real->m_reverseRelated;
        ghost->m_maybeReverseSpeed = real->m_maybeReverseSpeed;
        ghost->m_maybeReverseAcceleration = real->m_maybeReverseAcceleration;
        ghost->m_speedMultiplier = real->m_speedMultiplier;
        ghost->m_fixRobotJump = real->m_fixRobotJump;
        ghost->m_enable22Changes = real->m_enable22Changes;
        ghost->m_enableImpulseFix = real->m_enableImpulseFix;
        ghost->m_totalTime = real->m_totalTime;

        ghost->m_lastPosition = real->m_lastPosition;  // v2.18: spider / move triggers read it (CBF sets it per tick)

        // vertical motion
        ghost->m_yVelocityBeforeSlope = real->m_yVelocityBeforeSlope;
        ghost->m_yVelocityRelated = real->m_yVelocityRelated;
        ghost->m_yVelocityRelated3 = real->m_yVelocityRelated3;
        ghost->m_groundYVelocity = real->m_groundYVelocity;
        ghost->m_accelerationOrSpeed = real->m_accelerationOrSpeed;
        ghost->m_isAccelerating = real->m_isAccelerating;
        ghost->m_maybeIsFalling = real->m_maybeIsFalling;
        ghost->m_isOnGround2 = real->m_isOnGround2;
        ghost->m_isOnGround3 = real->m_isOnGround3;
        ghost->m_isOnGround4 = real->m_isOnGround4;
        ghost->m_stateOnGround = real->m_stateOnGround;
        ghost->m_lastLandTime = real->m_lastLandTime;
        ghost->m_lastJumpTime = real->m_lastJumpTime;
        ghost->m_lastFlipTime = real->m_lastFlipTime;
        ghost->m_lastSpiderFlipTime = real->m_lastSpiderFlipTime;
        ghost->m_lastGroundedPos = real->m_lastGroundedPos;
        ghost->m_blackOrbRelated = real->m_blackOrbRelated;
        ghost->m_padRingRelated = real->m_padRingRelated;
        ghost->m_ringJumpRelated = real->m_ringJumpRelated;

        // slopes
        ghost->m_isOnSlope = real->m_isOnSlope;
        ghost->m_wasOnSlope = real->m_wasOnSlope;
        ghost->m_slopeVelocity = real->m_slopeVelocity;
        ghost->m_maybeUpsideDownSlope = real->m_maybeUpsideDownSlope;
        ghost->m_currentSlope = real->m_currentSlope;
        ghost->m_currentSlope2 = real->m_currentSlope2;
        ghost->m_currentPotentialSlope = real->m_currentPotentialSlope;
        ghost->m_isCollidingWithSlope = real->m_isCollidingWithSlope;
        ghost->m_collidingWithSlopeId = real->m_collidingWithSlopeId;
        ghost->m_slopeFlipGravityRelated = real->m_slopeFlipGravityRelated;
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
        ghost->m_stateBoostX = real->m_stateBoostX;
        ghost->m_stateBoostY = real->m_stateBoostY;
        ghost->m_unusedFloatA80 = real->m_unusedFloatA80;
        ghost->m_stateHitHead = real->m_stateHitHead;
        ghost->m_stateNoAutoJump = real->m_stateNoAutoJump;
        ghost->m_stateScale = real->m_stateScale;
        ghost->m_maybeStateForce2 = real->m_maybeStateForce2;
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

    // v2.4 moving-object guard: objects the ghost collided with are watched every tick,
    // and any that moved recently make the decision "don't buffer" (the ghost sees the
    // level frozen at the click, so it tests them in the wrong place).
    // v3.7: the objects the current prediction has actually moved to where they will be on this
    // step. A collision with one of those was tested against the right position, so it is not a
    // reason to throw the prediction away - which is what made "predict moving objects" useless
    // on levels with hundreds of them: every touched mover vetoed the save anyway.
    std::unordered_set<GameObject*> placedMovers;

    void watchObject(GameObject* object) {
        auto [it, added] = watched.try_emplace(object, Watched { object->m_positionX, object->m_positionY, -MOVER_TICKS });
        if (added) {
            it->second.rot = object->getRotation();
        }
        if (!added && tickCount - it->second.movedTick < st(MOVER_TICKS)) {
            if (mover_policy::veto(true, placedMovers.contains(object))) {
                buf.sawMover = true;
                ++buf.moverHits;
            }
            else {
                ++buf.moverHitsPredicted;
            }
        }
    }

    // v2.41: objects that moved on the last step, so predictions don't have to search the
    // whole watch list for them.
    std::vector<GameObject*> movingNow;
    std::vector<GameObject*> movingRecent;  // v3.7: moved within the last two steps

    void touchObjectGroups(GameObject* object) {
        if (!object || !object->m_groups || object->m_groupCount <= 0) {
            return;
        }
        int count = std::min<int>(object->m_groupCount, 10);
        for (int i = 0; i < count; ++i) {
            int gid = (*object->m_groups)[i];
            if (gid <= 0) {
                continue;
            }
            for (auto& mc : activeMoveCmds) {
                if (mc.cmd.groupID == gid) {
                    mc.touchedTick = tickCount;
                }
            }
            for (auto& rc : activeRotateCmds) {
                if (rc.cmd.targetGroupID == gid) {
                    rc.touchedTick = tickCount;
                }
            }
        }
    }

    void watchGroupObjects(GJBaseGameLayer* layer, int groupID, double endDx, double endDy) {
        if (!layer || groupID <= 0 || groupID >= 10000 || (!buf.avoidMovers && !buf.predictMovers)) {
            return;
        }
        auto* p1 = layer->m_player1;
        if (!p1) {
            return;
        }
        auto* group = layer->getGroup(groupID);
        if (!group) {
            return;
        }
        CCPoint pos = p1->getPosition();
        double px = pos.x;
        double py = pos.y;
        unsigned count = group->count();
        for (unsigned i = 0; i < count; ++i) {
            auto* obj = static_cast<GameObject*>(group->objectAtIndex(i));
            if (!obj || !hasType(MOVER_TYPES, obj)) {
                continue;
            }
            double ox = obj->m_positionX;
            double oy = obj->m_positionY;
            if (!prediction_policy::moverInReach(ox, oy, ox + endDx, oy + endDy, px, py)) {
                continue;
            }
            if (watched.size() < WATCH_LIMIT) {
                auto [it, added] = watched.try_emplace(obj, Watched { ox, oy, -MOVER_TICKS });
                if (added) {
                    it->second.rot = obj->getRotation();
                }
            }
        }
    }

    void onMoveCommandCreated(
        CCPoint pt, int groupID, float duration, int easingType, float easingRate,
        bool lockPlayerX, bool lockPlayerY, bool lockCameraX, bool lockCameraY,
        float moveModX, float moveModY, int uniqueID, int controlID
    ) {
        if (lockCameraX || lockCameraY || groupID <= 0 || groupID >= 10000) {
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
            return;
        }
        if (duration <= 0.f) {
            if (auto* group = layer->getGroup(groupID)) {
                unsigned count = group->count();
                for (unsigned i = 0; i < count; ++i) {
                    auto* obj = static_cast<GameObject*>(group->objectAtIndex(i));
                    if (auto it = watched.find(obj); it != watched.end()) {
                        it->second.x = obj->m_positionX;
                        it->second.y = obj->m_positionY;
                    }
                }
            }
            return;
        }
        if (pt.x == 0.f && pt.y == 0.f && !lockPlayerX && !lockPlayerY) {
            return;
        }
        if (activeMoveCmds.size() >= 256) {
            activeMoveCmds.erase(activeMoveCmds.begin());
        }
        ActiveMoveCommand mc {};
        mc.cmd.groupID = groupID;
        mc.cmd.dx = pt.x;
        mc.cmd.dy = pt.y;
        mc.cmd.duration = duration;
        mc.cmd.elapsed = 0.0;
        mc.cmd.easingType = easingType;
        mc.cmd.easingRate = easingRate > 0.f ? easingRate : 2.f;
        mc.cmd.lockPlayerX = lockPlayerX;
        mc.cmd.lockPlayerY = lockPlayerY;
        mc.cmd.moveModX = moveModX != 0.f ? moveModX : 1.f;
        mc.cmd.moveModY = moveModY != 0.f ? moveModY : 1.f;
        mc.uniqueID = uniqueID;
        mc.controlID = controlID;
        mc.createdTick = tickCount;
        mc.touchedTick = tickCount;
        activeMoveCmds.push_back(mc);
        watchGroupObjects(layer, groupID, pt.x, pt.y);
    }

    void onRotateCommandCreated(
        float offset, float duration, int targetID, int centerID,
        int easingType, float easingRate, bool lockRotation,
        bool player1, bool player2, int uniqueID, int controlID
    ) {
        if (player1 || player2 || targetID <= 0 || targetID >= 10000 || duration <= 0.f || std::abs(offset) <= 1e-4f) {
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
            return;
        }
        if (activeRotateCmds.size() >= 128) {
            activeRotateCmds.erase(activeRotateCmds.begin());
        }
        GameObject* centerObj = centerID > 0 ? layer->tryGetMainObject(centerID) : nullptr;
        if (!centerObj && centerID > 0) {
            centerObj = layer->getSingleGroupObject(centerID);
        }
        if (!centerObj && targetID > 0) {
            centerObj = layer->getSingleGroupObject(targetID);
        }
        ActiveRotateCommand rc {};
        rc.cmd.targetGroupID = targetID;
        rc.cmd.centerGroupID = centerID;
        rc.cmd.offsetDeg = offset;
        rc.cmd.duration = duration;
        rc.cmd.elapsed = 0.0;
        rc.cmd.easingType = easingType;
        rc.cmd.easingRate = easingRate > 0.f ? easingRate : 2.f;
        rc.cmd.lockObjectRotation = lockRotation;
        rc.centerObj = centerObj;
        if (centerObj) {
            rc.cmd.centerX = centerObj->m_positionX;
            rc.cmd.centerY = centerObj->m_positionY;
            rc.cmd.hasCenterPoint = true;
        }
        rc.uniqueID = uniqueID;
        rc.controlID = controlID;
        rc.createdTick = tickCount;
        rc.touchedTick = tickCount;
        activeRotateCmds.push_back(rc);
        watchGroupObjects(layer, targetID, 0.0, 0.0);
    }

    void noteMovedObjects(GJBaseGameLayer* layer, CCArray* objects, double dx, double dy) {
        if (!layer || !objects || (!buf.avoidMovers && !buf.predictMovers)) {
            return;
        }
        auto* playLayer = GameManager::get()->m_playLayer;
        if (layer != playLayer || !playLayer->m_player1) {
            return;
        }
        CCPoint pos = playLayer->m_player1->getPosition();
        double px = pos.x;
        double py = pos.y;
        double endDx = dx * 60.0;
        double endDy = dy * 60.0;
        unsigned count = objects->count();
        for (unsigned i = 0; i < count; ++i) {
            auto* obj = static_cast<GameObject*>(objects->objectAtIndex(i));
            if (!obj || !hasType(MOVER_TYPES, obj)) {
                continue;
            }
            double ox = obj->m_positionX;
            double oy = obj->m_positionY;
            if (!prediction_policy::moverInReach(ox - dx, oy - dy, ox + endDx, oy + endDy, px, py)) {
                continue;
            }
            touchObjectGroups(obj);
            if (watched.size() < WATCH_LIMIT) {
                auto [it, added] = watched.try_emplace(obj, Watched { ox - dx, oy - dy, -MOVER_TICKS });
                if (added) {
                    it->second.rot = obj->getRotation();
                }
            }
        }
    }

    void notePreRotateObjects(GJBaseGameLayer* layer, CCArray* objects, float rotation, CCPoint position, CCPoint offset, bool finished) {
        if (!layer || !objects || (!buf.avoidMovers && !buf.predictMovers)) {
            return;
        }
        auto* playLayer = GameManager::get()->m_playLayer;
        if (layer != playLayer || !playLayer->m_player1) {
            return;
        }
        CCPoint pos = playLayer->m_player1->getPosition();
        double px = pos.x;
        double py = pos.y;
        double cx = position.x + offset.x;
        double cy = position.y + offset.y;
        unsigned count = objects->count();
        for (unsigned i = 0; i < count; ++i) {
            auto* obj = static_cast<GameObject*>(objects->objectAtIndex(i));
            if (!obj || !hasType(MOVER_TYPES, obj)) {
                continue;
            }
            double ox = obj->m_positionX;
            double oy = obj->m_positionY;
            double rad = std::hypot(ox - cx, oy - cy);
            if (!prediction_policy::moverInReach(ox - rad, oy - rad, ox + rad, oy + rad, px, py)) {
                continue;
            }
            touchObjectGroups(obj);
            if (obj->m_groups && obj->m_groupCount > 0) {
                int gcount = std::min<int>(obj->m_groupCount, 10);
                for (int gi = 0; gi < gcount; ++gi) {
                    int gid = (*obj->m_groups)[gi];
                    for (auto& rc : activeRotateCmds) {
                        if (rc.cmd.targetGroupID == gid) {
                            rc.cmd.centerX = cx;
                            rc.cmd.centerY = cy;
                            rc.cmd.hasCenterPoint = true;
                            if (finished) {
                                rc.cmd.elapsed = rc.cmd.duration;
                            }
                        }
                    }
                }
            }
            if (watched.size() < WATCH_LIMIT) {
                auto [it, added] = watched.try_emplace(obj, Watched { ox, oy, -MOVER_TICKS });
                if (added) {
                    it->second.rot = obj->getRotation();
                }
                auto& w = it->second;
                if (w.pivotTick != tickCount) {
                    w.prevPivotStepDeg = (tickCount - w.pivotTick <= 1) ? w.pivotStepDeg : 0.0;
                    w.pivotStepDeg = rotation;
                    w.pivotTick = tickCount;
                }
                else {
                    w.pivotStepDeg += rotation;
                }
                w.pivotX = cx;
                w.pivotY = cy;
                w.hasPivot = !finished;
            }
        }
    }

    void notePreRotateSingle(GJBaseGameLayer* layer, GameObject* obj) {
        if (!layer || !obj || (!buf.avoidMovers && !buf.predictMovers) || !hasType(MOVER_TYPES, obj)) {
            return;
        }
        auto* playLayer = GameManager::get()->m_playLayer;
        if (layer != playLayer || !playLayer->m_player1) {
            return;
        }
        CCPoint pos = playLayer->m_player1->getPosition();
        if (!prediction_policy::moverInReach(obj->m_positionX, obj->m_positionY, obj->m_positionX, obj->m_positionY, pos.x, pos.y)) {
            return;
        }
        touchObjectGroups(obj);
        if (watched.size() < WATCH_LIMIT) {
            auto [it, added] = watched.try_emplace(obj, Watched { obj->m_positionX, obj->m_positionY, -MOVER_TICKS });
            if (added) {
                it->second.rot = obj->getRotation();
            }
        }
    }

    void updateWatched() {
        lastWatchedTick = tickCount;
        if (watched.size() > WATCH_LIMIT) {
            watched.clear();
        }
        movingNow.clear();
        movingRecent.clear();
        // v2.41: objects far from you (passed long ago, or far ahead) are dropped instead of
        // being checked every step; fast movers outside the static 800u window are kept if
        // their velocity trajectory reaches the player's corridor.
        double px = 0.0;
        double py = 0.0;
        bool prune = false;
        if (auto* layer = GameManager::get()->m_playLayer; layer && layer->m_player1) {
            CCPoint pos = layer->m_player1->getPosition();
            px = pos.x;
            py = pos.y;
            prune = true;
        }
        for (auto it = watched.begin(); it != watched.end();) {
            auto* object = it->first;
            auto& w = it->second;
            double ox = object->m_positionX;
            double oy = object->m_positionY;
            double stepDx = ox - w.x;
            double stepDy = oy - w.y;
            if (prune && std::abs(ox - px) > 800.0 &&
                !prediction_policy::moverInReach(ox, oy, ox + stepDx * 60.0, oy + stepDy * 60.0, px, py)) {
                it = watched.erase(it);
                continue;
            }
            double rot = object->getRotation();
            if (ox != w.x || oy != w.y || rot != w.rot) {
                // called once per physics step, so the change is the movement per step
                bool consecutive = tickCount - w.movedTick == 1;
                w.ppvx = consecutive ? w.pvx : 0.0;
                w.ppvy = consecutive ? w.pvy : 0.0;
                w.pvx = consecutive ? w.vx : 0.0;
                w.pvy = consecutive ? w.vy : 0.0;
                w.vx = stepDx;
                w.vy = stepDy;
                double dr = rot - w.rot;
                w.pvrot = consecutive ? w.vrot : 0.0;
                w.vrot = std::remainder(dr, 360.0);
                w.x = ox;
                w.y = oy;
                w.rot = rot;
                w.movedSteps = consecutive ? (w.movedSteps + 1) : 1;
                w.movedTick = tickCount;
                if (tickCount - w.pivotTick > 1) {
                    w.hasPivot = false;
                    w.pivotStepDeg = 0.0;
                    w.prevPivotStepDeg = 0.0;
                }
                movingNow.push_back(object);
            }
            else if (tickCount - w.movedTick > 2) {
                // v3.7: two steps, not one - a mover that updates every other step keeps its last
                // velocity for one step so it can still be placed (age 2 is the prediction window).
                w.vx = w.vy = w.pvx = w.pvy = w.ppvx = w.ppvy = w.vrot = w.pvrot = 0.0;
                w.movedSteps = 0;
                w.hasPivot = false;
                w.pivotStepDeg = 0.0;
                w.prevPivotStepDeg = 0.0;
            }
            if (tickCount - w.movedTick <= 2 && (w.vx != 0.0 || w.vy != 0.0 || w.vrot != 0.0 || w.hasPivot)) {
                movingRecent.push_back(object);
            }
            ++it;
        }
    }

    void onPostMoveActionsStep(GJBaseGameLayer* layer, float dt) {
        if (!layer || dt <= 0.f) {
            return;
        }
        for (auto it = activeMoveCmds.begin(); it != activeMoveCmds.end();) {
            it->cmd.elapsed += dt;
            double dp = prediction_policy::easedDelta(
                it->cmd.elapsed - dt, it->cmd.duration, dt, 1, it->cmd.easingType, it->cmd.easingRate
            );
            double expectedMove = std::hypot(it->cmd.dx, it->cmd.dy) * std::abs(dp);
            bool stopped = expectedMove > 0.1 && (tickCount - it->touchedTick > 2) && (tickCount - it->createdTick > 2);
            if (it->cmd.elapsed >= it->cmd.duration || stopped) {
                it = activeMoveCmds.erase(it);
            }
            else {
                ++it;
            }
        }
        for (auto it = activeRotateCmds.begin(); it != activeRotateCmds.end();) {
            if (it->centerObj) {
                it->cmd.centerX = it->centerObj->m_positionX;
                it->cmd.centerY = it->centerObj->m_positionY;
                it->cmd.hasCenterPoint = true;
            }
            it->cmd.elapsed += dt;
            double dp = prediction_policy::easedDelta(
                it->cmd.elapsed - dt, it->cmd.duration, dt, 1, it->cmd.easingType, it->cmd.easingRate
            );
            double expectedDeg = std::abs(it->cmd.offsetDeg * dp);
            bool stopped = expectedDeg > 0.1 && (tickCount - it->touchedTick > 2) && (tickCount - it->createdTick > 2);
            if (it->cmd.elapsed >= it->cmd.duration || stopped) {
                it = activeRotateCmds.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    void syncNativeCommands(PlayLayer* layer) {
        liveMoveCmds.clear();
        liveRotateCmds.clear();
        if (!layer || !layer->m_effectManager) {
            return;
        }
        for (auto const& action : layer->m_effectManager->m_unkVector560) {
            if (action.m_finished || action.m_finishRelated || action.m_disabled || action.m_duration <= 0.0) {
                continue;
            }
            double elapsed = action.m_deltaTimeInFloat > 0.f
                ? static_cast<double>(action.m_deltaTimeInFloat)
                : action.m_deltaTime;
            if (elapsed >= action.m_duration) {
                continue;
            }
            int gid = action.m_targetGroupID;
            if (gid <= 0 || gid >= 10000) {
                continue;
            }
            if (action.m_commandType == 0) {
                if (action.m_lockToCameraX || action.m_lockToCameraY) {
                    continue;
                }
                double dx = action.m_moveOffset.x;
                double dy = action.m_moveOffset.y;
                if (dx == 0.0 && dy == 0.0 && !action.m_lockToPlayerX && !action.m_lockToPlayerY) {
                    continue;
                }
                prediction_policy::EasedMoveCmd cmd {};
                cmd.groupID = gid;
                cmd.dx = dx;
                cmd.dy = dy;
                cmd.duration = action.m_duration;
                cmd.elapsed = std::max(0.0, elapsed);
                cmd.easingType = static_cast<int>(action.m_easingType);
                cmd.easingRate = action.m_easingRate > 0.0 ? action.m_easingRate : 2.0;
                cmd.lockPlayerX = action.m_lockToPlayerX;
                cmd.lockPlayerY = action.m_lockToPlayerY;
                cmd.moveModX = action.m_moveModX != 0.0 ? action.m_moveModX : 1.0;
                cmd.moveModY = action.m_moveModY != 0.0 ? action.m_moveModY : 1.0;
                cmd.hasAppliedOffset = true;
                cmd.appliedDx = action.m_currentXOffset;
                cmd.appliedDy = action.m_currentYOffset;
                cmd.skipFirstStep = action.m_alreadyUpdated;
                liveMoveCmds.push_back(cmd);
                watchGroupObjects(layer, gid, dx - action.m_currentXOffset, dy - action.m_currentYOffset);
            }
            else if (action.m_commandType == 1) {
                if (action.m_targetPlayer != 0 || std::abs(action.m_rotationOffset) <= 1e-4) {
                    continue;
                }
                int centerID = action.m_centerGroupID;
                GameObject* centerObj = centerID > 0 ? layer->tryGetMainObject(centerID) : nullptr;
                if (!centerObj && centerID > 0) {
                    centerObj = layer->getSingleGroupObject(centerID);
                }
                if (!centerObj && gid > 0) {
                    centerObj = layer->getSingleGroupObject(gid);
                }
                prediction_policy::EasedRotateCmd cmd {};
                cmd.targetGroupID = gid;
                cmd.centerGroupID = centerID;
                cmd.offsetDeg = action.m_rotationOffset;
                cmd.duration = action.m_duration;
                cmd.elapsed = std::max(0.0, elapsed);
                cmd.easingType = static_cast<int>(action.m_easingType);
                cmd.easingRate = action.m_easingRate > 0.0 ? action.m_easingRate : 2.0;
                cmd.lockObjectRotation = action.m_lockObjectRotation;
                if (centerObj) {
                    cmd.centerX = centerObj->m_positionX;
                    cmd.centerY = centerObj->m_positionY;
                    cmd.hasCenterPoint = true;
                }
                cmd.hasAppliedDeg = true;
                cmd.appliedDeg = action.m_currentRotateOrTransformValue;
                cmd.skipFirstStep = action.m_alreadyUpdated;
                liveRotateCmds.push_back(cmd);
                watchGroupObjects(layer, gid, 0.0, 0.0);
            }
        }
    }

    // v2.27 moving-object prediction. Objects near your path that are moving right now are
    // moved along their current motion during a prediction (where they'll be k steps
    // later), and put back exactly afterwards.
    // v2.68: curved paths (rotate triggers move objects around a center, Orbit's saws).
    // v3.9: exact evaluation of all 19 GD easing styles (0..18) at any move time via
    // GJEffectManager's live GroupCommandObject2 table + command hooks, plus fast cross-section movers.
    struct Mover {
        GameObject* object;
        prediction_policy::MoverState state;
        double curX = 0.0;
        double curY = 0.0;
        double prevX = 0.0;
        double prevY = 0.0;
    };
    std::vector<Mover> movers;

    void addMoverForObject(GameObject* object, Watched const& w) {
        if (placedMovers.contains(object)) {
            return;
        }
        prediction_policy::MoverSample sample {};
        sample.x = object->m_positionX;
        sample.y = object->m_positionY;
        sample.vx = w.vx;
        sample.vy = w.vy;
        sample.pvx = w.pvx;
        sample.pvy = w.pvy;
        sample.ppvx = w.ppvx;
        sample.ppvy = w.ppvy;
        sample.rotX = object->getRotationX();
        sample.rotY = object->getRotationY();
        sample.vrot = w.vrot;
        sample.pvrot = w.pvrot;
        sample.movedSteps = std::max(1, w.movedSteps);
        sample.hasPivot = w.hasPivot;
        sample.pivotX = w.pivotX;
        sample.pivotY = w.pivotY;
        sample.pivotStepDeg = w.pivotStepDeg;
        sample.prevPivotStepDeg = w.prevPivotStepDeg;

        auto state = prediction_policy::buildMoverState(sample);

        if (object->m_groups && object->m_groupCount > 0) {
            int gcount = std::min<int>(object->m_groupCount, 10);
            for (int gi = 0; gi < gcount; ++gi) {
                int gid = (*object->m_groups)[gi];
                if (gid <= 0) {
                    continue;
                }
                bool foundLiveMove = false;
                for (auto const& mc : liveMoveCmds) {
                    if (mc.groupID == gid && mc.elapsed < mc.duration &&
                        state.moveCmdCount < static_cast<int>(state.moveCmds.size())) {
                        state.moveCmds[state.moveCmdCount++] = mc;
                        foundLiveMove = true;
                    }
                }
                if (!foundLiveMove) {
                    for (auto const& mc : activeMoveCmds) {
                        if (mc.cmd.groupID == gid && mc.cmd.elapsed < mc.cmd.duration &&
                            state.moveCmdCount < static_cast<int>(state.moveCmds.size())) {
                            state.moveCmds[state.moveCmdCount++] = mc.cmd;
                        }
                    }
                }
                if (!state.hasRotateCmd) {
                    for (auto const& rc : liveRotateCmds) {
                        if (rc.targetGroupID == gid && rc.elapsed < rc.duration) {
                            state.hasRotateCmd = true;
                            state.rotateCmd = rc;
                            if (!state.rotateCmd.hasCenterPoint && w.hasPivot) {
                                state.rotateCmd.centerX = w.pivotX;
                                state.rotateCmd.centerY = w.pivotY;
                                state.rotateCmd.hasCenterPoint = true;
                            }
                            if (state.rotateCmd.centerGroupID > 0) {
                                bool foundCenterLive = false;
                                for (auto const& cmc : liveMoveCmds) {
                                    if (cmc.groupID == state.rotateCmd.centerGroupID &&
                                        cmc.elapsed < cmc.duration &&
                                        state.centerMoveCmdCount < static_cast<int>(state.centerMoveCmds.size())) {
                                        state.centerMoveCmds[state.centerMoveCmdCount++] = cmc;
                                        foundCenterLive = true;
                                    }
                                }
                                if (!foundCenterLive) {
                                    for (auto const& cmc : activeMoveCmds) {
                                        if (cmc.cmd.groupID == state.rotateCmd.centerGroupID &&
                                            cmc.cmd.elapsed < cmc.cmd.duration &&
                                            state.centerMoveCmdCount < static_cast<int>(state.centerMoveCmds.size())) {
                                            state.centerMoveCmds[state.centerMoveCmdCount++] = cmc.cmd;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
                if (!state.hasRotateCmd) {
                    for (auto const& rc : activeRotateCmds) {
                        if (rc.cmd.targetGroupID == gid && rc.cmd.elapsed < rc.cmd.duration) {
                            state.hasRotateCmd = true;
                            state.rotateCmd = rc.cmd;
                            if (!state.rotateCmd.hasCenterPoint && w.hasPivot) {
                                state.rotateCmd.centerX = w.pivotX;
                                state.rotateCmd.centerY = w.pivotY;
                                state.rotateCmd.hasCenterPoint = true;
                            }
                            if (state.rotateCmd.centerGroupID > 0) {
                                for (auto const& cmc : activeMoveCmds) {
                                    if (cmc.cmd.groupID == state.rotateCmd.centerGroupID &&
                                        cmc.cmd.elapsed < cmc.cmd.duration &&
                                        state.centerMoveCmdCount < static_cast<int>(state.centerMoveCmds.size())) {
                                        state.centerMoveCmds[state.centerMoveCmdCount++] = cmc.cmd;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }

        // v3.7: if there is no explicit easing command and the object reversed between the last
        // two steps, leave it unplaced so a collision with it can still veto the prediction.
        if (state.moveCmdCount == 0 && !state.hasRotateCmd &&
            mover_policy::oscillating(w.vx, w.vy, w.pvx, w.pvy)) {
            return;
        }

        if (state.moveCmdCount > 0 || state.hasRotateCmd || w.vx != 0.0 || w.vy != 0.0 || w.vrot != 0.0 || w.hasPivot) {
            movers.push_back(Mover { object, state, sample.x, sample.y, sample.x, sample.y });
            placedMovers.insert(object);
        }
    }

    void collectMovers() {
        movers.clear();
        placedMovers.clear();
        if (!buf.predictMovers) {
            return;
        }
        if (auto* layer = GameManager::get()->m_playLayer) {
            if (lastNativeSyncTick != tickCount) {
                lastNativeSyncTick = tickCount;
                syncNativeCommands(layer);
            }
        }
        for (auto* object : movingRecent) {
            auto it = watched.find(object);
            if (it == watched.end()) {
                continue;
            }
            if (tickCount - it->second.movedTick <= 2) {
                addMoverForObject(object, it->second);
            }
        }
        // Include objects whose move / rotate command is active right now even on the tick the
        // command was created or while passing through a Back / Bounce / Elastic turnaround apex.
        if (!liveMoveCmds.empty() || !liveRotateCmds.empty() || !activeMoveCmds.empty() || !activeRotateCmds.empty()) {
            for (auto const& [object, w] : watched) {
                if (!object || !object->m_groups || object->m_groupCount <= 0 || placedMovers.contains(object)) {
                    continue;
                }
                int gcount = std::min<int>(object->m_groupCount, 10);
                bool hasActive = false;
                for (int gi = 0; gi < gcount && !hasActive; ++gi) {
                    int gid = (*object->m_groups)[gi];
                    for (auto const& mc : liveMoveCmds) {
                        if (mc.groupID == gid && mc.elapsed < mc.duration) {
                            hasActive = true;
                            break;
                        }
                    }
                    for (auto const& rc : liveRotateCmds) {
                        if (rc.targetGroupID == gid && rc.elapsed < rc.duration) {
                            hasActive = true;
                            break;
                        }
                    }
                    for (auto const& mc : activeMoveCmds) {
                        if (mc.cmd.groupID == gid && mc.cmd.elapsed < mc.cmd.duration) {
                            hasActive = true;
                            break;
                        }
                    }
                    for (auto const& rc : activeRotateCmds) {
                        if (rc.cmd.targetGroupID == gid && rc.cmd.elapsed < rc.cmd.duration) {
                            hasActive = true;
                            break;
                        }
                    }
                }
                if (hasActive) {
                    addMoverForObject(object, w);
                }
            }
        }
        buf.predictedNow = static_cast<int>(movers.size());  // v3.7: shown in the F8 export
    }

    void placeMovers(int steps) {
        // PlayerObject::update receives dt in 60-Hz frame units (TICK = 0.25 at 240 Hz), whereas
        // GJEffectManager move/rotate command durations are in seconds (0.25 / 60.0 = 1/240 s).
        double stepDt = static_cast<double>(buf.tickLength > 0.f ? buf.tickLength : TICK) / 60.0;
        double playerDx = 0.0;
        double playerDy = 0.0;
        if (steps > 0 && buf.ghost1) {
            CCPoint gp = buf.ghost1->getPosition();
            playerDx = gp.x - buf.simStartP1.x;
            playerDy = gp.y - buf.simStartP1.y;
        }
        for (auto& m : movers) {
            placedMovers.insert(m.object);  // v3.7: this collision test sees the predicted spot
            auto pose = prediction_policy::stepMoverState(m.state, steps, stepDt, playerDx, playerDy);
            if (steps <= 1) {
                m.prevX = m.state.x;
                m.prevY = m.state.y;
            }
            else {
                m.prevX = m.curX;
                m.prevY = m.curY;
            }
            m.curX = pose.x;
            m.curY = pose.y;
            if (pose.rotX != m.state.rotX || pose.rotY != m.state.rotY || steps == 0) {
                m.object->setRotationX(static_cast<float>(pose.rotX));
                m.object->setRotationY(static_cast<float>(pose.rotY));
            }
            m.object->setPosition({ static_cast<float>(pose.x), static_cast<float>(pose.y) });
            m.object->m_positionX = pose.x;
            m.object->m_positionY = pose.y;
            m.object->setObjectRectDirty(true);
            m.object->m_isOrientedBoxDirty = true;
        }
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

    // v2.13 level memory. Each level is cut into half-block slices along x. Every buffer
    // decision is remembered at the slice where it was made, and ~0.4 s later it is
    // scored: still alive = it worked, died = it didn't. Over your runs this learns, per
    // spot, which delays work there, where saves keep failing (the ghost doesn't match
    // the level there: triggers, moving objects) and where you keep dying. Stored per
    // level in the mod's save folder, so it carries over between sessions.
    constexpr float SLICE = 15.f;          // half a block
    constexpr int OUTCOME_TICKS = 90;      // alive this long after a decision = it worked

    struct Spot {
        uint32_t ok = 0;        // saves here that you survived
        uint32_t bad = 0;       // saves here followed by a death
        uint32_t deaths = 0;    // deaths after any decision here
        uint32_t delaySum = 0;  // sum of the delays of the saves that worked
    };

    std::unordered_map<int, Spot> memory;
    std::string memoryKey;
    bool memoryDirty = false;
    int memoryUpdates = 0;

    struct PendingOutcome {
        bool active = false;
        int slice = 0;
        int tick = 0;
        int delay = 0;
        bool skipped = false;  // v2.64: a save was held back here because of memory
    } pending;

    int sliceOf(PlayerObject* p) {
        return static_cast<int>(std::floor(p->getPosition().x / SLICE));
    }

    // A spot plus its two neighbours: the same gap is never hit at exactly the same x.
    Spot spotAround(int slice) {
        Spot sum;
        for (int s = slice - 1; s <= slice + 1; ++s) {
            auto it = memory.find(s);
            if (it == memory.end()) {
                continue;
            }
            sum.ok += it->second.ok;
            sum.bad += it->second.bad;
            sum.deaths += it->second.deaths;
            sum.delaySum += it->second.delaySum;
        }
        return sum;
    }

    std::filesystem::path memoryFile() {
        // v2.37: slices keyed by the real position. v2.75: _v3, a fresh start after the
        // prediction fixes of v2.61-v2.74 (old files learned from the buggy versions)
        return saveDirPath() / "memory" / (memoryKey + "_v3.txt");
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
        pending = { true, sliceOf(p1), tickCount, delay, false };
    }

    void memoryTick() {
        if (pending.active && tickCount - pending.tick >= st(OUTCOME_TICKS)) {
            creditPending();
        }
    }

    bool memorySaysSkip(int slice);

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
        // v2.64: memory held a save back and you died anyway, so leaving the input alone
        // isn't working either: take back one failed save, so after a death or two the mod
        // tries saving here again instead of skipping this spot forever (first jump of
        // Slaughterhouse, after older versions' bad saves there).
        if (pending.skipped) {
            int worst = pending.slice;
            for (int s = pending.slice - 1; s <= pending.slice + 1; ++s) {
                auto it = memory.find(s);
                if (it != memory.end() && it->second.bad > memory[worst].bad) {
                    worst = s;
                }
            }
            if (memory[worst].bad > 0) {
                --memory[worst].bad;
            }
            if (!memorySaysSkip(pending.slice)) {
                say("memory: died with the input left alone, saves will be tried here again");
            }
        }
        memoryChanged();
    }

    // Saves made here keep ending in deaths: the ghost is wrong at this spot, leave it alone.
    bool memorySaysSkip(int slice) {
        if (!buf.learn) {
            return false;
        }
        auto spot = spotAround(slice);
        return spot.bad >= 2 && spot.bad > spot.ok;
    }

    // The delay that has worked here before (average of the saves you survived), or 0.
    int memoryDelay(int slice) {
        if (!buf.learn) {
            return 0;
        }
        auto spot = spotAround(slice);
        if (spot.ok < 2) {
            return 0;
        }
        return st(static_cast<int>(std::lround(static_cast<double>(spot.delaySum) / spot.ok)));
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
        buf.collisionCheckedStep = false;
        layer->checkCollisions(ghost, dt, false);
        if (!buf.collisionCheckedStep && buf.predictMovers && !movers.empty()) {
            std::vector<GameObject*> empty;
            layer->collisionCheckObjects(ghost, &empty, 0, dt);
        }
    }

    bool isFlying(PlayerObject* player) {
        return player->m_isDart || player->m_isBird || player->m_isSwing || player->m_isShip;
    }

    // Orb auto-clicks last one ghost update, then let go (unless the test itself is holding).
    void releaseAutoClicks() {
        if (buf.auto1) {
            if (!buf.held1 && buf.ghost1) {
                buf.ghost1->releaseButton(PlayerButton::Jump);
            }
            buf.auto1 = false;
        }
        if (buf.auto2) {
            if (!buf.held2 && buf.ghost2) {
                buf.ghost2->releaseButton(PlayerButton::Jump);
            }
            buf.auto2 = false;
        }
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
        buf.runYRange = 0.f;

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
        buf.simStartP1 = buf.ghost1->getPosition();
        if (second) {
            copyState(buf.ghost2, p2);
        }
        buf.held1 = buf.held2 = buf.appliedInput;
        buf.auto1 = buf.auto2 = false;
        buf.autoAt1 = buf.autoAt2 = -1;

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
        if (buf.waveV46 && waveRun && delay > 0 && !buf.skipPress) {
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

        bool flying = isFlying(p1) || (dual && p2 && isFlying(p2));
        bool spiderRun = buf.spiderSmart && (p1->m_isSpider || (second && p2->m_isSpider));
        // v2.40: a UFO that lands on something has finished its flap, like a cube jump
        bool ufoRun = buf.ufoSmart && (p1->m_isBird || (second && p2->m_isBird));
        // v2.45 ball: a flip in a tight corridor can land after only a few ticks, and a ball
        // often lands right next to a spike on the new surface, so short flips count as
        // landings and the landing has to last longer before the flip is called safe.
        bool ballRun = buf.ballSmart && (p1->m_isBall || (second && p2->m_isBall));
        int total = delay + horizon;
        int survived = 0;
        int airTicks = 0;
        int groundTicks = 0;
        int landedAt = -1;  // v2.92: tick the landing rule was satisfied (see below)
        int tick = 0;
        bool died = false;
        bool safe = false;

        collectMovers();
        for (; tick < total; ++tick) {
            if (!movers.empty()) {
                placeMovers(tick + 1);  // where they'll be after this step
            }
            buf.simTick = tick;
            // v2.26: orb auto-clicks that wait a few ticks into the orb fire here, if the
            // ghost is still inside an orb by then.
            if (buf.autoAt1 >= 0 && tick >= buf.autoAt1) {
                if (!buf.held1 && buf.ghost1->m_touchingRings->count() > 0) {
                    buf.ghost1->pushButton(PlayerButton::Jump);
                    buf.auto1 = true;
                }
                buf.autoAt1 = -2;
            }
            if (second && buf.autoAt2 >= 0 && tick >= buf.autoAt2) {
                if (!buf.held2 && buf.ghost2->m_touchingRings->count() > 0) {
                    buf.ghost2->pushButton(PlayerButton::Jump);
                    buf.auto2 = true;
                }
                buf.autoAt2 = -2;
            }
            if (tick == delay && !buf.skipPress) {
                pressGhost(buf.ghost1, down);
                if (second) {
                    pressGhost(buf.ghost2, down);
                }
            }
            // v2.97 survival scan: the tap policy holds for `simTapEvery` ticks, lets go for the
            // same and repeats, instead of one press.
            if (buf.simTapEvery > 0 && tick >= delay) {
                bool want = survival_policy::wantsDown(survival_policy::Action::Tap, tick - delay, std::max(2, buf.simTapEvery));
                if (want != buf.held1) {
                    pressGhost(buf.ghost1, want);
                    if (second) {
                        pressGhost(buf.ghost2, want);
                    }
                }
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
            advanceGhost(buf.ghost1, stepDt);
            if (second) {
                advanceGhost(buf.ghost2, stepDt);
            }
            releaseAutoClicks();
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
            if (buf.ghostDied) {
                died = true;
                break;
            }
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
                // a survival run stops at a portal it can't simulate instead of calling it safe
                safe = !buf.simPureSurvival && wave_rescue_policy::portalIsSafe(buf.rejectPortalSafety, tick, delay);
                break;
            }

            if (tick < delay) {
                continue;
            }
            ++survived;
            if (survived >= stopAt) {
                break;
            }
            if (flying && !ufoRun) {
                continue;
            }

            bool grounded = buf.ghost1->m_isOnGround && (!second || buf.ghost2->m_isOnGround);
            if (grounded && airTicks > 0 && buf.captureKiller) {
                buf.baseTouchedDown = true;
                if (buf.baseTouchTick < 0) {
                    buf.baseTouchTick = survived;
                }
            }
            if (!grounded) {
                ++airTicks;
                groundTicks = 0;
                continue;
            }
            // v2.15 spider: a flip is a teleport with no air time, so the cube's "was in the
            // air, then landed" never happened and every spider run went the full 130 ticks
            // into obstacles that need your next click. Now: standing on a surface for
            // SPIDER_LAND ticks after the input = the flip is done and safe.
            if (spiderRun) {
                ++groundTicks;
                if (!buf.simPureSurvival && groundTicks >= st(SPIDER_LAND)) {
                    safe = true;
                    break;
                }
                continue;
            }
            if (airTicks < st(ballRun ? 2 : 6)) {
                continue;
            }
            if (groundTicks > st(ballRun ? 16 : 2)) {  // v2.81: ball 8 -> 16t of roll before a flip counts as safe
                // v2.92: landing does not instantly mean safe. The run used to break here, so a
                // click that landed on / right next to a hazard counted as a save as soon as the
                // ghost had a few grounded ticks - "it thinks every click I do is safe". Keep
                // stepping a few frames past the landing so a death just after it still counts.
                if (landedAt < 0) {
                    landedAt = tick;
                }
                if (!buf.simPureSurvival && tick - landedAt >= st(LOOKAHEAD_TAIL)) {
                    safe = true;
                    break;
                }
            }
            ++groundTicks;
        }

        if (!movers.empty()) {
            placeMovers(0);  // back exactly where they were
            movers.clear();
            placedMovers.clear();  // v3.7: outside the simulation nothing is "predicted"
        }
        ++buf.simRuns;
        buf.simTicks += tick + 1;

        // Died or hit an unsimulated portal before the delayed input even fired:
        // longer delays can't do better, stop searching.
        if ((died || buf.ghostHitPortal) && tick < delay) {
            *end = SimEnd::StopSearch;
        }
        buf.runOrbs = static_cast<int>(buf.orbsUsed.size());
        buf.runHarmless = static_cast<int>(buf.harmless.size());
        restoreObjects();
        buf.ghost1->stopAllActions();
        if (buf.ghost2) {
            buf.ghost2->stopAllActions();
        }
        buf.simulating = false;
        return safe ? horizon : survived;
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

    // v2.6 orb alignment: a press made a little before reaching an orb would be wasted
    // (or jump off the ground instead). Find the delay that lands the press inside the
    // orb, like the cube buffer does for jumps. Returns that delay, or 0.
    // Prefer a fully safe timing. For an early airborne press, fall back to an
    // activation of that same orb even if the predicted path later crashes.
    int alignOrb(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int horizon, int releaseAfter, int learned, int* landed,
        bool fullOnly, bool preferOrb, bool groundPress, bool& originalOrbUsed, bool shipAlign = false) {
        originalOrbUsed = false;
        buf.orbWasGround = false;
        int window = st(std::clamp(buf.orbWindow, 1, MAX_TICKS));
        int found = 0;
        SimEnd end;
        buf.orbClick = false;  // the press being tested is the orb click
        buf.orbWasTiming = false;
        buf.orbWasGround = false;

        // 1. Cheap probe: without pressing, does the ghost reach an orb soon?
        // v2.94: a press that already touches one orb may be aimed at the NEXT one (frame
        // perfect ship orb chains, "jumps through gaps" orbs) - if the first orb's own timings
        // cannot be used, the probe is re-run letting go first so the next orb is found.
        buf.skipPress = true;
        simulate(layer, p1, p2, dual, 0, true, window + 2, -1, window + 2, &end);
        // v2.94: if nothing is inside the alignment window, look further ahead (up to the
        // stage's max delay). An orb in open air has nothing above or below it, so pressing
        // now is "safe", the press was applied right away and the orb was never clicked -
        // you just fell through it. With a longer probe it can be held until you're inside.
        int stageCap = st(buf.ticksAll);
        if (buf.lowLatency) {
            stageCap = std::min(stageCap, st(4));
        }
        // v2.94: ship is never held back by a far-away orb - that would change its line for
        // ticks where you were just flying. Ship orbs are handled inside the window only.
        int probeEnd = shipAlign ? window : std::min(stageCap, st(120));  // 30 frames ahead is plenty
        if (buf.firstOrbTick < 0 && !groundPress && fullOnly && !shipAlign && probeEnd > window && clickMs() < buf.budgetMs * 0.5) {
            simulate(layer, p1, p2, dual, 0, true, probeEnd + 2, -1, probeEnd + 2, &end);
        }
        buf.skipPress = false;
        int touch = buf.firstOrbTick;
        int lastTouch = buf.lastOrbTick;
        GameObject* targetOrb = buf.firstOrb;
        // v2.82: candidate presses span the whole pass through the orb (the no-press
        // probe saw exactly how long you're inside it), not just the first 6 ticks
        // (1.5f). A frame-perfect orb usually has to be clicked deep inside it.
        int scanEnd = std::min(window, lastTouch >= touch ? lastTouch + 1 : touch + st(6));
        // v2.83: the old +6t scans always finish again. v2.82 put the budget cut at
        // the top of the whole-orb loop, so at high FPS it could stop before even
        // the old range ran. Past these limits the scan is opportunistic, and a
        // deep candidate is otherwise opportunistic; airborne orb intent may use
        // a non-safe activation as a fallback.
        int legacyAlignEnd = std::min(scanEnd, touch + st(6));
        std::string trace;  // v2.42: what was tried, for the explain log
        // v2.90: half a tick of x movement each way (normal speed 0.9 = 311.58 units a second).
        // Used both to decide whether the click you made is really safe - not just at the exact
        // predicted spot - and to pick a re-timed tick that is.
        float orbShift = std::max(0.3f, 0.5f * (311.58f / 240.f) * (std::abs(p1->m_playerSpeed) / 0.9f));
        // v2.92: `sameOrb` is only required when picking a re-timed tick. For "is the click you
        // made safe", the shifted ghost is 0.6px away and may legitimately touch the orb a tick
        // earlier or later - what matters is that it survives, not which orb it used. Requiring the
        // same orb there made almost every click "fragile" and sent it down the re-time path.
        // v3.3: an orb click is a TAP. Every orb run used to be scored with your usual hold
        // (holdEstimate(), ~12 ticks), so a click that is fine read as a death - the ghost keeps
        // the button down for 3 more frames and flies into the next thing - and it was moved.
        // A moved orb click is a late orb click: "99% of the time the orb clicks too late".
        const int orbTapRelease = releaseAfter > 0 ? std::max(1, st(2)) : -1;
        auto orbScore = [&](int k) {
            SimEnd e;
            int ret = simulate(layer, p1, p2, dual, k, true, horizon, releaseAfter, horizon, &e);
            if (orbTapRelease > 0 && releaseAfter > orbTapRelease) {
                SimEnd te;
                int tapRet = simulate(layer, p1, p2, dual, k, true, horizon, orbTapRelease, horizon, &te);
                ret = std::max(ret, tapRet);
            }
            return ret;
        };
        auto holdsUp = [&](int k, int need, bool sameOrb = true) {
            for (float off : { orbShift, -orbShift }) {
                buf.ghostShiftX = off;
                int ret = orbScore(k);
                bool ok = ret >= need && (!sameOrb || prediction_policy::sameOrb(targetOrb, buf.usedOrb));
                buf.ghostShiftX = 0.f;
                if (!ok) {
                    return false;
                }
            }
            return true;
        };

        // v2.98: an orb counts as "clicked by this press" only when it fires at the press, within
        // a couple of ticks. A ghost that is still holding when it reaches a ring later activates
        // it then, and calling that "your click" is what hid every early orb press: pressing now
        // looked safe (the held ghost clicked the ring it fell into), so nothing was ever moved
        // onto the orb, and the real tap - which ends far earlier - never fired it at all.
        auto usesNearPress = [&](int k) {
            return prediction_policy::sameOrb(targetOrb, buf.usedOrb) &&
                prediction_policy::orbFiresAtPress(buf.orbUsedTick, k, st(4));
        };

        if (touch >= 0 && touch <= window) {
            // 2. Pressing now already uses an orb (e.g. held into it).
            int now = simulate(layer, p1, p2, dual, 0, true, horizon, releaseAfter, horizon, &end);
            buf.orbNowRet = now;
            bool tapSaved = false;
            if (orbTapRelease > 0 && releaseAfter > orbTapRelease) {
                SimEnd te;
                int tapNow = simulate(layer, p1, p2, dual, 0, true, horizon, orbTapRelease, horizon, &te);
                if (tapNow > now) {
                    now = tapNow;
                    tapSaved = true;
                    buf.orbNowRet = now;
                    if (buf.explain) {
                        trace += fmt::format(" (tap {}t)", tapNow);
                    }
                }
            }
            // v2.99: does this press fire the orb itself? If not, "press now" is not the bar to beat.
            // A tap that ends before the ring just leaves you falling, so the run that matters for
            // comparison is doing nothing at all - otherwise a phantom orb activation later in the
            // press-now run made every real orb timing look worse than pressing now.
            bool clickFiresOrb = usesNearPress(0);
            if (!clickFiresOrb && now > 0) {
                int idle = simulate(layer, p1, p2, dual, 0, false, horizon, -1, horizon, &end);
                if (idle < now) {
                    now = idle;
                    buf.orbNowRet = now;
                    if (buf.explain) {
                        trace += fmt::format(" (idle {}t)", idle);
                    }
                }
            }
            bool pressAlreadyWorks = clickFiresOrb && now >= horizon;
            // v2.94: a ship press that already survives is NEVER moved. Holding a feather back to
            // catch an orb would change the ship's line for those ticks - ship orb clicks are
            // aligned only when the press as made is not safe (then the orb is what saves it).
            // v3.6 tried to reach for orbs from a safe ship press that missed them; it took
            // presses away from the normal ship rules and did not help, so v3.8 is back to the
            // v3.5.1 rule: a ship press that already survives is left exactly where it is.
            if (prediction_policy::leaveSafeInput(shipAlign, now >= horizon) && !(buf.orbUsedTick >= 0 && buf.orbUsedTick <= st(2))) {
                buf.orbClick = buf.assumeOrbs;
                return 0;
            }
            // v2.87: "this press uses an orb" means it activates one right now - not that the
            // held player happens to pass through an orb many ticks later (that press is not an
            // orb click, and re-timing it was a waste of the budget). A press that activates an
            // orb and already survives the look-ahead counts too: a working click is left alone.
            bool nowUses = usesNearPress(0);
            // If the player's actual timing already activates an orb, never change
            // that decision just because a prediction dislikes the resulting path.
            // v2.86: with "Orb timing" on, a press inside the orb whose path does NOT
            // survive the look-ahead is re-timed tick by tick inside the same orb below
            // (before, this returned here, so orb timing never ran for a real orb click).
            // A click that is already fully safe is always left exactly where it is.
            bool retimingOrb = false;
            if (nowUses) {
                bool nowSafe = now >= horizon;
                // v2.90: an orb click that only works at the exact predicted spot is one that dies
                // for real - a fraction of a tick either way and the press lands outside the orb.
                // That is why almost every orb click read "safe" and never got saved: re-time it
                // like an unsafe click when it doesn't hold up.
                // v2.94: ship orb clicks keep their timing too (same rule as ship presses): a
                // straight-fly feather into an orb that works is not retimed for a fraction of a
                // tick, which only moved the ship off its line.
                if (nowSafe && buf.robustSaves && !shipAlign && clickMs() < buf.budgetMs && !holdsUp(0, horizon, false)) {
                    nowSafe = false;
                    if (buf.explain) {
                        trace += " (safe only at the exact spot)";
                    }
                }
                if (!buf.orbTiming || nowSafe) {
                    if (buf.explain && nowSafe) {
                        say("orb: your click survives as a tap ({}t{}) - left exactly where you made it", now,
                            tapSaved ? ", 3 more frames of hold would have killed it" : "");
                    }
                    originalOrbUsed = true;
                    buf.orbClick = buf.assumeOrbs;
                    return 0;
                }
                retimingOrb = true;
                buf.orbWasTiming = true;
            }
            if (groundPress) {
                // v2.93: on the ground a press is a JUMP, so an orb you mean to click never fires
                // and you jump into whatever is in front of you (a wall of spikes). If that jump
                // is a death, keep the press back until the ghost is inside the orb: then the
                // click flips / boosts you and you fall or fly where you wanted to go.
                // v2.94: an orb the press is already on (within a frame) is clicked as well, even
                // when the jump is fine - an orb in open air used to be skipped entirely because
                // nothing above or below it made the jump look like a death.
                bool nearOrb = prediction_policy::groundOrbIntent(touch, st(prediction_policy::GROUND_ORB_REACH));
                if (now >= horizon && !nearOrb) {
                    // your ground jump is fine and there's no orb on you: leave it.
                    if (buf.explain) {
                        trace += " (ground jump is safe)";
                    }
                    buf.orbClick = buf.assumeOrbs;
                    return 0;
                }
                if (buf.explain && now >= horizon) {
                    trace += " (orb on you)";
                }
                // v2.94: the jump dies (v2.93) or the orb is on you - try the orb ticks. If no
                // tick inside the orb beats pressing now, the click goes through untouched.
                buf.orbWasGround = !nowUses && now < horizon;
            }
            // Learned timings are valid only for the specific first orb ahead.
            // v3.2: and never a learned delay that would land outside the orb you are clicking.
            if (targetOrb && learned > 0 && learned <= window && (!retimingOrb || learned <= touch + st(8))) {
                int ret = simulate(layer, p1, p2, dual, learned, true, horizon, releaseAfter, horizon, &end);
                if (usesNearPress(learned) && ret >= horizon) {
                    *landed = ret;
                    buf.orbClick = buf.assumeOrbs;
                    return learned;
                }
            }
            {
                // 3. Every delay while you're inside the orb whose press really uses it and
                //    doesn't crash sooner than missing it would. v2.16: the one that lives
                //    longest wins (earliest on a tie), instead of simply the first that hits
                //    the orb: where in the orb you click changes where the orb sends you.
                int bestRet = -1;
                bool bestSafe = false;  // v3.2: a run that clears the look-ahead beats any longer death
                int fallbackK = 0, fallbackRet = -1;
                int runStart = -1, safeStart = -1, safeEnd = -1;
                // v2.87: re-timing never uses the very last tick you are still touching the orb
                // on - a prediction that is a fraction of a tick off would put the press outside
                // the orb and the click would do nothing at all.
                int endK = retimingOrb ? std::min(scanEnd, std::max(touch + 1, lastTouch)) : scanEnd;
                // v3.2: a press that ALREADY fires the orb is a click you made on the orb - it gets
                // nudged by at most 2 frames, never re-planned. A long "still touching" window (or
                // the middle of a safe run) used to move such a press 10+ frames out, which delivered
                // it long after the orb: "ORB timing +43t (10.75f)" on every click and the orb never
                // fired. Nothing outside touch+2f is still your click.
                if (retimingOrb) {
                    endK = std::min(endK, touch + st(8));
                }
                for (int k = std::max(1, touch - 1); k <= endK; ++k) {
                    if (k > legacyAlignEnd && clickMs() > buf.budgetMs) {
                        break;
                    }
                    // v3.3: hold and tap are both tried; an orb timing that only works as a tap
                    // is the timing you actually make.
                    int ret = simulate(layer, p1, p2, dual, k, true, horizon, releaseAfter, horizon, &end);
                    if (orbTapRelease > 0 && releaseAfter > orbTapRelease) {
                        SimEnd te;
                        int tapRet = simulate(layer, p1, p2, dual, k, true, horizon, orbTapRelease, horizon, &te);
                        ret = std::max(ret, tapRet);
                    }
                    bool uses = usesNearPress(k);
                    if (buf.explain) {
                        trace += fmt::format(" +{}:{}{}", k, ret, uses ? "o" : "-");
                    }
                    if (end == SimEnd::StopSearch) {
                        break;
                    }
                    // Even if no path is predicted safe, preserve the requested first orb.
                    if (prediction_policy::betterOrbFallback(preferOrb, uses, ret, fallbackRet)) {
                        fallbackK = k;
                        fallbackRet = ret;
                    }
                    // v2.82: track the longest fully-safe tick run, centre picked below
                    if (uses && ret >= horizon) {
                        if (runStart < 0) {
                            runStart = k;
                        }
                        if (k - runStart >= safeEnd - safeStart) {
                            safeStart = runStart;
                            safeEnd = k;
                        }
                    }
                    else {
                        runStart = -1;
                    }
                    // v2.87: re-timing a click that already used the orb has to be a REAL save.
                    // Dying three ticks later is not one - claiming that is exactly what made
                    // "ORB timing" show up right before a death ("sometimes it works, mostly it
                    // doesn't"). Moving an early press onto the orb only has to not die sooner
                    // than missing it would.
                    // v2.88: "not a real save" does not have to mean "no click at all". A retime
                    // that only dies to the NEXT obstacle is still worth taking (the same
                    // late-crash rule the main search uses) instead of leaving the click exactly
                    // where it kills you.
                    // v2.92: when the click you made is a death, any tick inside the orb that lives
                    // longer is an improvement - refusing them all meant the mod said "your click
                    // beats the timing" and let a wrong click through untouched.
                    bool lateOK = retimingOrb && buf.lateCrash > 0 && ret >= st(buf.lateCrash) && ret >= now + st(12);
                    // v2.99: a press that does not fire the orb is compared against doing nothing, not
                    // against a press-now run that happens to have clicked a ring on the way down. Such
                    // a tick is taken when it clears the whole look-ahead, or when it clearly buys time
                    // and the crash it leaves is the next obstacle (the same late-crash line best-effort
                    // saves already use) - that is the "2 frames of buffer would get me past" case.
                    bool lateFromIdle = !retimingOrb && !clickFiresOrb && buf.lateCrash > 0 && ret >= st(buf.lateCrash) &&
                        ret >= now + st(12);
                    bool good = retimingOrb ? (ret >= horizon || (now < horizon && ret > now) || lateOK)
                                            : pressAlreadyWorks ? ret >= std::min(now, horizon)
                                                                : (ret >= horizon || lateFromIdle || ret >= now + st(4));
                    // the whole-look-ahead rule is for clicks that already work: when the press misses
                    // the orb it is exactly the click that needs moving, so it does not apply
                    if (!uses || !good || (!retimingOrb && pressAlreadyWorks && (fullOnly || k > legacyAlignEnd) && ret < horizon)) {
                        continue;
                    }
                    // v2.94: an airborne press that already works without the orb is only moved
                    // onto it for a timing that clears the WHOLE look-ahead. Before, moving it
                    // only had to not die sooner than missing it, so orbs were "clicked" into a
                    // later death - the "clicks aren't even good" complaint. Cubes keep the
                    // old fully-safe rule (fullOnly already covers them), ship included.
                    if (!retimingOrb && !groundPress && now >= horizon && !fullOnly && ret < horizon) {
                        continue;
                    }
                    // v3.2: `ret` counts ticks from NOW, and a delayed run has delay+horizon ticks to
                    // live in - so a run that never clears anything could report 295t and out-rank a
                    // genuinely safe run at 252t. That is how a click on an orb got pushed 10 frames
                    // out ("ORB timing +43t (10.75f)") and the orb never fired. A clearing run always
                    // wins; among those the earliest, and only then the longest death.
                    bool isSafe = ret >= horizon;
                    if ((isSafe && !bestSafe) || (isSafe == bestSafe && ret > bestRet)) {
                        bestSafe = isSafe;
                        bestRet = ret;
                        found = k;
                        *landed = ret;
                    }
                }
                if (safeStart >= 0) {
                    // v3.2: a click that already fires the orb takes the EARLIEST tick that clears -
                    // the middle of the safe window is not your click, it is 10 frames later.
                    found = retimingOrb ? safeStart : (safeStart + safeEnd) / 2;
                    *landed = horizon;
                }
                if (retimingOrb && found > 0) {
                    // v2.87/v2.88: a re-timed orb click should work in a real run too, not only at
                    // the exact predicted spot. With "Robust saves" on, the tick is first tested
                    // with the ghost half a tick ahead of and behind you: the middle of a fully-safe
                    // window is tried, then the rest of that window, then the next few delays. When
                    // none of them is robust the best pick is still used (and the log says
                    // "fragile") - refusing to click at all was the worse outcome.
                    int need = *landed;
                    if (buf.robustSaves && clickMs() < buf.budgetMs && !holdsUp(found, need)) {
                        int pick = 0;
                        if (safeStart >= 0) {
                            for (int k = safeStart; k <= std::min(safeEnd, endK); ++k) {
                                if (clickMs() > buf.budgetMs) {
                                    break;
                                }
                                if (k != found && holdsUp(k, horizon)) {
                                    pick = k;
                                    *landed = horizon;
                                    break;
                                }
                            }
                        }
                        for (int k = found + 1; pick == 0 && k <= std::min(endK, found + st(3)); ++k) {
                            if (clickMs() > buf.budgetMs) {
                                break;
                            }
                            if (holdsUp(k, need)) {
                                pick = k;
                            }
                        }
                        if (pick > 0) {
                            found = pick;
                        }
                        else if (buf.explain) {
                            trace += " fragile";
                        }
                    }
                }
                else if (!retimingOrb && found == 0 && fallbackK > 0) {
                    // v2.86: an airborne press that misses the orb may still fall back to an
                    // activation of it even when no path is safe. That fallback is never used to
                    // move a click that already used the orb.
                    // v2.94: an orb with nothing above or below it used to be skipped entirely:
                    // pressing now is "safe" (nothing to crash into), no tick inside the orb is
                    // fully safe either, so the press was applied where it was and never hit the
                    // orb. An airborne / ship press in front of an orb is that orb's click, so it
                    // is still held onto it when the orb path lives long enough for the crash to
                    // clearly be the NEXT obstacle (the same late-crash line best-effort saves use).
                    // v2.99: when the press misses the orb, the fallback only has to beat doing
                    // nothing - but by at least a frame, so a tick that changes nothing isn't taken.
                    int margin = clickFiresOrb ? 0 : st(4);
                    if (now < horizon || fallbackRet >= st(buf.lateCrash) || fallbackRet >= now + margin) {
                        found = fallbackK;
                        *landed = fallbackRet;
                    }
                }
            }
            // "+k:ret o" means the press uses the intended orb and lives ret ticks.
            if (buf.explain) {
                say("orb: touch at t{}, press now {} -> {}t |{} => {}", touch, nowUses ? "uses it" : "misses it", now,
                    trace.empty() ? " (nothing to try)" : trace, found > 0 ? fmt::format("+{}t", found) : std::string("no pick"));
            }
        }
        else if (touch > window && touch <= probeEnd && !groundPress && fullOnly && !shipAlign) {
            // v2.94: the orb is further ahead than the alignment window. Hold the press until a
            // tick inside it that clears the whole look-ahead - this is what used to do nothing
            // at all (press applied to the game, orb missed, fall). Only cube-style airborne
            // presses take this path, and only with a path that is fully safe.
            int endK = std::min({ lastTouch >= touch ? lastTouch + 1 : touch + st(6), touch + st(6), probeEnd });
            int runStart = -1, safeStart = -1, safeEnd = -1;
            for (int k = std::max(1, touch - 1); k <= endK; ++k) {
                if (clickMs() > buf.budgetMs) {
                    break;
                }
                int ret = simulate(layer, p1, p2, dual, k, true, horizon, releaseAfter, horizon, &end);
                bool uses = usesNearPress(k);
                if (buf.explain) {
                    trace += fmt::format(" +{}:{}{}", k, ret, uses ? "o" : "-");
                }
                if (end == SimEnd::StopSearch) {
                    break;
                }
                if (uses && ret >= horizon) {
                    if (runStart < 0) {
                        runStart = k;
                    }
                    if (k - runStart >= safeEnd - safeStart) {
                        safeStart = runStart;
                        safeEnd = k;
                    }
                }
                else {
                    runStart = -1;
                }
            }
            if (safeStart >= 0) {
                found = (safeStart + safeEnd) / 2;
                *landed = horizon;
                buf.orbWasTiming = false;
            }
            if (buf.explain) {
                say("orb ahead at t{} (outside the {}t window): hold the press |{} => {}", touch, window,
                    trace.empty() ? " (nothing to try)" : trace, found > 0 ? fmt::format("+{}t", found) : std::string("no pick"));
            }
        }
        buf.orbClick = buf.assumeOrbs;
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
        return saveDirPath() / "bench" / (memoryKey + ".txt");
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
        buf.held1 = false;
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
        std::filesystem::create_directories(saveDirPath(), ec);
        std::ofstream(saveDirPath() / "run-check-results.txt", std::ios::app)
            << Mod::get()->getVersion().toVString() << ' ' << memoryKey << ": " << lastBench << '\n';
    }

    // v2.65 live path (F10): between clicks the path keeps updating (v2.70: 20 times a second):
    // blue = where you go if you do nothing, yellow = where a click right now takes you.
    // After a click, that click's path (red / green) stays up briefly first.
    void livePath(PlayLayer* layer, PlayerObject* p1) {
        if (!buf.showPath || buf.perfMode || !buf.pathNode || !buf.ghost1 || buf.simulating || p1->m_isDead || layer->m_isPlatformer) {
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
        say("TRAIN {} {}: {}t ({:g}f) early", what, down ? "press" : "release", ticks, ticks * TICK);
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

    // v2.51 per-level settings: your switches (v2.59: not the stage, not low latency) are remembered for each level and
    // come back when you open it again. Outside a level (and in levels you haven't changed
    // anything in) the normal settings apply.
    constexpr char const* PROFILE_KEYS[] = { "robust-saves", "orb-align", "orb-timing", "level-memory",
        "more-time-death-spots", "ship-buffer", "ufo-smart", "ball-smart", "swing-smart", "cbf-sync", "predict-moving-objects",
        "training-mode" };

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
        say("SAVED queued {} +{}t ({:g}f): turn {}t after first, {}t clear", down ? "press" : "release", extra,
            extra * TICK, foundInterval, std::max(0, foundRet - foundInterval));
        buf.shift += extra;
        queueInput(firstIn + foundInterval, down);
        return true;
    }

    // v3.1: never skip the orb you clicked. A press that fires an orb is only ever delivered on
    // a tick that still fires that same orb; if the delay the search wants would leave the orb
    // behind, the press goes through exactly as you made it (0 = deliver now).
    int keepOrbDelay(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int k, int horizon, int releaseAfter) {
        if (k <= 0 || !buf.orbKeepOrb) {
            return k;
        }
        if (buf.orbKeepLast >= 0 && k > buf.orbKeepLast) {
            k = std::max(1, buf.orbKeepLast);
        }
        SimEnd e;
        simulate(layer, p1, p2, dual, k, true, horizon, releaseAfter, horizon, &e);
        if (buf.orbUsedTick < 0 || buf.usedOrb != buf.orbKeepOrb) {
            if (buf.explain) {
                say("orb kept: holding your press +{}t would miss the orb you clicked - your click goes through now", k);
            }
            return 0;
        }
        if (buf.explain) {
            say("orb kept: your press +{}t still fires the orb you clicked", k);
        }
        return k;
    }

    bool intercept(GJBaseGameLayer* self, bool down, bool isPlayer1) {
        clickStart = std::chrono::steady_clock::now();
        clickBudget();
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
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

        buf.isPlayer1 = isPlayer1;
        // v2.97: your own click always wins over the survival scan
        buf.autoAction = survival_policy::Action::None;
        buf.pickReleased = false;
        buf.sinceScan = std::max(12, buf.survivalStride);
        buf.realInput = down;
        buf.orbKeepOrb = nullptr;
        buf.orbKeepLast = -1;
        buf.shipStraight = false;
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
        if ((buf.avoidMovers || buf.predictMovers) && !watched.empty() && lastWatchedTick != tickCount) {
            updateWatched();
        }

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

        bool anyShip = p1 && (p1->m_isShip || (p2 && p2->m_isShip));
        if (!p1 || p1->m_isDead || (anyShip && !buf.shipBuffer)) {
            resetPending();
            buf.appliedInput = down;
            return false;
        }

        if (down && buf.queue.empty()) {
            buf.releaseShift = 0;
        }

        // A real press while touching an orb belongs to the player, even if the
        // prediction thinks the resulting trajectory is unsafe. Do not retime it
        // to a different orb. Pending input sequences must stay ordered, however.
        bool touchingOrb = (p1->m_touchingRings && p1->m_touchingRings->count() > 0) ||
            (p2 && p2->m_touchingRings && p2->m_touchingRings->count() > 0);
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
        if (prediction_policy::passOrbPress(down, touchingOrb, buf.queue.empty(), orbRetime)) {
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
        if ((waveSpamRules || (anyUfo && buf.ufoSmart) || (anyBall && buf.ballSmart) || (anySwing && buf.swingSmart)) &&
            !buf.shipStraight && buf.rapid >= streakLimit &&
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

        // Releases only matter for wave and robot.
        if (!p1Wave) {
            bool robot = p1->m_isRobot;
            bool wave2 = false;
            if (p2 && !robot) {
                wave2 = p2->m_isDart;
                if (!wave2) {
                    robot = p2->m_isRobot;
                }
            }
            // v2.16: letting go ends a dash, so dash releases are predicted like robot ones.
            bool dashing = p1->m_isDashing || (p2 && p2->m_isDashing);
            if (!wave2 && !down && !robot && !dashing && !anyShip) {
                if (buf.releaseShift > 0) {
                    // the press was delayed, so its release is delayed by the same amount:
                    // the hold length the ghost was tested with is the one the game gets
                    buf.shift = buf.releaseShift;
                    buf.releaseShift = 0;
                    queueInput(buf.shift, false);
                    return true;
                }
                buf.appliedInput = false;
                return false;
            }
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
            bool originalOrbUsed = false;
            // v3.8: level memory is never allowed to switch orb alignment off. A remembered
            // "skip" here means a made-up delay kept dying at this spot, so the generic search
            // skips it - but an orb press is your click on an orb, not a made-up delay, and
            // memory learning to skip here (from the versions where clicks were re-timed by a
            // macro) is exactly how orb timing and alignment silently stopped working at spots
            // you had died at. Memory still skips the generic search below.
            bool memSkip = memorySaysSkip(sliceOf(p1)) && grounded;
            int k = alignOrb(layer, p1, p2, dual, horizon, releaseAfter, memoryDelay(sliceOf(p1)), &orbLanded, fullOnlyAlign, !grounded, grounded,
                originalOrbUsed, anyShip);
            if (memSkip && buf.explain) {
                say("orb: memory says skip this spot, the orb press is aligned anyway (memory only skips made-up delays)");
            }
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
                ++buf.orbsHeld;  // v3.6: visible count of clicks held onto an orb
                if (buf.orbWasTiming) {
                    say("ORB timing +{}t ({:g}f): your click {}t -> {}t{}", k, k * TICK, buf.orbNowRet, orbLanded,
                        orbLanded >= horizon ? std::string(" (clears the look-ahead)")
                                             : fmt::format(" (your click dies at {}t, this one lives longer but still dies later)", buf.orbNowRet));
                }
                else if (buf.orbWasGround) {
                    say("ORB press +{}t ({:g}f): your ground jump died at {}t, the click now lands in the orb -> {}t", k, k * TICK,
                        buf.orbNowRet, orbLanded);
                }
                else {
                    say("ORB press +{}t ({:g}f) -> {}t", k, k * TICK, orbLanded);
                }
                if (orbLanded >= horizon) {
                    noteSave(layer, k);
                }
                decided(layer, p1, p2, dual, k, down, horizon, releaseAfter);
                buf.shift = k;
                queueInput(k - early, down);
                return true;
            }
            if (orbRetime || buf.orbWasTiming) {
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
        buf.moverHits = 0;
        buf.moverHitsPredicted = 0;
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
        // v3.1: what your press does with orbs, read before the search overwrites it. If your
        // click fires an orb, a delayed delivery must still fire THAT orb - holding the press
        // until you have drifted out of the orb is what "it skips orbs I click" looks like.
        buf.orbKeepOrb = nullptr;
        if (buf.orbUsedTick >= 0 && buf.orbUsedTick <= st(2)) {
            buf.orbKeepOrb = buf.usedOrb;        // your press fires an orb right now
        }
        else if (buf.firstOrbTick >= 0 && buf.firstOrbTick <= st(8)) {
            buf.orbKeepOrb = buf.firstOrb;       // it reaches the orb a couple of frames later
        }
        buf.orbKeepLast = buf.lastOrbTick;
        const int baseOrbs = buf.runOrbs;      // v2.90: orbs the ghost clicked for you in that run
        const int baseHarmless = buf.runHarmless;  // v2.91: hazards it ignored as "you're touching it"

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
                    say("MORE TIME {}{} +{}t: crash t{} -> {} (died here {}x)", down ? "press" : "release", tickTag, bestK, crash0,
                        bestCrash < 0 ? std::string("none") : fmt::format("t{}", bestCrash), spotAround(sliceOf(p1)).deaths);
                    decided(layer, p1, p2, dual, bestK, down, horizon, releaseAfter);
                    buf.shift = bestK;
                    queueInput(bestK - early, down);
                    return true;
                }
            }
            if (buf.explain) {
                if (buf.baseEscape >= 0) {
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

        // v2.27: a cube / ball press that only crashes after a normal jump would have landed
        // (~90 ticks) dies to the next obstacle, not this click: no delay helps, so don't
        // spend the whole time budget searching (it was most of the per-click lag).
        bool groundPress = down && !anyFlyer && !anyRobot && !anySpider && !anyWave;
        // v2.63: only once the jump came back down. A long jump (Acheron's first: ~94 ticks in
        // the air, then onto a spike) crashes late too, and that crash *is* this click's.
        // v2.79: and only when no delay in range could help anyway. A saving delay has to be
        // bigger than the time the press-now jump spent rolling on the ground after landing
        // before it crashed (otherwise the delayed jump has also landed by the crash moment
        // and dies the same way). So if that gap fits inside the buffer - a big custom /
        // unlimited stage, or a click that landed just before the spike - the click plausibly
        // WAS an early click for that obstacle, and the search runs: how early you were is
        // how much delay it needs. With small stages the old skip still applies (perf).
        // v2.83: only when the press started on the ground. For a press made while
        // falling, the first touchdown recorded by the base run can be the landing
        // that starts the buffered jump - not the landing after it - so rollGap can
        // include that whole jump and skip exactly the cube clicks buffering is for.
        int rollGap = buf.baseTouchTick >= 0 ? base - buf.baseTouchTick : base;
        if (groundPress && grounded && buf.lateCrash > 0 && base >= st(buf.lateCrash) && buf.baseTouchedDown && rollGap >= maxDelay) {
            if (buf.explain) {
                say("pass press: crash at {}t is {}t after the jump lands, beyond the {}t buffer (late crash rule)", base, rollGap,
                    maxDelay);
            }
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }

        // v2.13 memory: saves at this spot kept ending in deaths, so the prediction can't be
        // trusted here. Leave the input alone.
        int slice = sliceOf(p1);
        if (memorySaysSkip(slice)) {
            say("memory: saves here failed before, input left alone");
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            pending.skipped = true;
            buf.appliedInput = down;
            return false;
        }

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
        int lateGain = anyWave ? 16 : 12;
        // v3.0: an early RELEASE is the same problem in reverse. Letting go two frames too soon
        // is what kills you, and holding a couple of frames longer is exactly the fix - but a
        // release used to need the whole look-ahead clear (or a late save 90+ ticks past the
        // release), which almost never happens in a tight level, so "I let go a bit early" was
        // never adjusted at all. A release only has to buy a frame and a half and push the crash
        // further out than letting go now does.
        if (!down) {
            lateLine = std::min(lateLine, st(6));
            lateGain = 6;
        }
        if (saved <= 0 && !(anyWave && buf.waveV46) && buf.lateCrash > 0 && lateLine > 0 && dbgBestK > 0 && dbgBestRet > 0) {
            int crashAt = dbgBestK + dbgBestRet;
            if (dbgBestRet >= lateLine && crashAt >= base + st(lateGain)) {
                saved = dbgBestK;
                landed = dbgBestRet;
                lateSave = true;
                if (buf.explain) {
                    if (!down) {
                        say("release late save: letting go now dies in {}t, holding {}t longer lives {}t and crashes at t{} ({}t later, past the "
                            "{}t late-crash line) - no timing clears the {}t look-ahead", base, saved, landed, crashAt, crashAt - base, lateLine,
                            horizon);
                    }
                    else {
                        say("late save: nothing clears the {}t look-ahead, +{}t survives {}t and crashes at t{} ({}t later than pressing now, past "
                            "the {}t late-crash line)", horizon, saved, landed, crashAt, crashAt - base, lateLine);
                    }
                }
            }
        }
        if (saved <= 0) {
            say("no save: {}{} dies in {}t (max {}t, best +{}t -> {}t of {}){}", down ? "press" : "release", tickTag, base, maxDelay,
                dbgBestK, dbgBestRet, horizon, !crashFixed ? "" : base < st(30) ? " - too late: waiting only makes it crash sooner" : " - same crash at any timing (next obstacle)");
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
        if (fragilePass && !chosenRobust) {
            // v2.90: your click already worked at the exact predicted spot and no delay holds up
            // better, so leave it alone instead of moving a working click for nothing.
            if (buf.explain) {
                say("pass {}{}: no delay holds up better than the click you made", down ? "press" : "release", tickTag);
            }
            decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
            buf.appliedInput = down;
            return false;
        }

        if (buf.avoidMovers) {
            // One extra run of the chosen delay with the moving-object watch on. (Watching
            // in every search run made cube searches hit the time budget.)
            buf.sawMover = false;
            buf.moverHits = 0;
            buf.moverHitsPredicted = 0;
            buf.trackMovers = true;
            simulateOrbs(layer, p1, p2, dual, saved, down, horizon, releaseAfter, horizon, &end);
            buf.trackMovers = false;
        }
        if (buf.avoidMovers && !buf.sawMover && buf.moverHitsPredicted > 0 && buf.explain) {
            say("mover: {} moving object(s) in this save, all at their predicted spot - save kept", buf.moverHitsPredicted);
        }
        if (buf.avoidMovers && buf.sawMover) {
            say("skip +{}t save: {} moving object(s) not predicted, {} were predicted", saved, buf.moverHits, buf.moverHitsPredicted);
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
        if (down) {
            int kept = keepOrbDelay(layer, p1, p2, dual, saved, horizon, releaseAfter);
            if (kept <= 0) {
                decided(layer, p1, p2, dual, 0, down, horizon, releaseAfter);
                buf.appliedInput = down;
                return false;
            }
            saved = kept;
        }
        noteSave(layer, saved);
        say("SAVED {}{} +{}t ({:g}f)  {}->{}  [max {}]{}", down ? "press" : "release", tickTag, saved, saved * TICK, base, landed, maxDelay,
            lateSave ? fmt::format("  (best effort, crash t{})", landed)
            : robustNote ? std::string("  (robust)")
            : fromMemory ? std::string("  (memory)")
            : cubeStyleWave && marginUsed ? std::string("  +margin")
            : robotPress ? fmt::format("  hold {}t", robotUsedHold) : std::string());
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
        if (layer && !buf.autoReleased && !buf.pickReleased && buf.appliedInput != buf.realInput) {
            sendButton(layer, buf.realInput);
        }
        applyStage();
        readSettings();
        saveProfile();
        say("F6 -> {}", stageText());
        refreshPanel();
    }

    // v2.97 survival scan ---------------------------------------------------------------
    // Three scripted things you can do with the button from right now: keep holding, stay
    // released, or tap (hold `survival-tap` ticks, let go the same, repeat). Each is run on the
    // ghost with no early "landed, so it's safe" exit, so the numbers are real survival ticks,
    // and the one that lives longest is what the game is told to do.
    bool survivalDriving() {
        return buf.autoAction != survival_policy::Action::None;
    }

    int survivalRun(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, survival_policy::Action action, int cap) {
        buf.simTapEvery = action == survival_policy::Action::Tap ? std::max(2, buf.survivalTap) : 0;
        buf.simPureSurvival = true;
        SimEnd end = SimEnd::Ok;
        bool down = survival_policy::wantsDown(action, 0, std::max(2, buf.survivalTap));
        int survived = simulate(layer, p1, p2, dual, 0, down, cap, -1, cap, &end);
        buf.simTapEvery = 0;
        buf.simPureSurvival = false;
        return std::min(survived, cap);
    }

    // The scan costs at most `survival-horizon` ghost ticks: the action the game is already doing
    // runs first, and every other one stops as soon as it has beaten it.
    survival_policy::Choice survivalScan(PlayLayer* layer, PlayerObject* p1, bool dual) {
        using survival_policy::Action;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        int horizon = std::max(24, buf.survivalHorizon);
        int deadline = std::clamp(buf.survivalWindow, 2, horizon);
        Action current = buf.appliedInput ? Action::Hold : Action::Release;
        // Only "do I die soon?" matters for the action you are doing, so that run stops right past
        // the deadline. The others only run when it did die, and stop as soon as they beat it.
        int cur = survivalRun(layer, p1, p2, dual, current, deadline + 1);
        if (cur > deadline) {
            return survival_policy::choose(current, cur, -1, -1, -1, deadline, 0);
        }
        int budget = horizon;
        int hold = current == Action::Hold ? cur : -1;
        int release = current == Action::Release ? cur : -1;
        int tap = -1;
        int best = cur;
        Action order[] = { Action::Hold, Action::Release, Action::Tap };
        for (Action a : order) {
            if (a == current || budget <= 0) {
                continue;
            }
            // v2.97.1: with "may press for you" off the scan can only ever let go, so it never
            // presses the button on its own
            if (!buf.survivalPress && a != Action::Release) {
                continue;
            }
            int cap = std::min(horizon, std::min(budget, best + SURVIVAL_MARGIN + 1));
            if (cap <= 0) {
                break;
            }
            int t = survivalRun(layer, p1, p2, dual, a, cap);
            budget -= t;
            if (a == Action::Hold) {
                hold = t;
            }
            else if (a == Action::Release) {
                release = t;
            }
            else {
                tap = t;
            }
            best = std::max(best, t);
        }
        auto choice = survival_policy::choose(current, cur, hold, release, tap, deadline, SURVIVAL_MARGIN);
        // v2.97.2: a hold the scan started is only let go when letting go is itself safe past the
        // deadline. Handing it back because "nothing beats it" would end the hold after one stride,
        // which is a click the player never made - exactly what the simulation did not test.
        if (!choice.takeOver && buf.autoAction == Action::Hold && !buf.realInput) {
            int rel = survivalRun(layer, p1, p2, dual, Action::Release, deadline + 1);
            if (rel <= deadline) {
                choice.action = Action::Hold;
                choice.ticks = rel;
                choice.takeOver = true;
            }
        }
        return choice;
    }

    // Called once per physics step, before the buffer delivers anything. Your own click always
    // wins: it cancels the pick (see intercept()) and goes through the normal prediction path.
    void survivalStep(PlayLayer* layer, PlayerObject* p1) {
        if (!buf.survivalPick || !buf.enabled || buf.simulating || buf.train || !buf.isPlayer1) {
            return;
        }
        if (buf.practiceOnly && !layer->m_isPracticeMode) {
            return;
        }
        if (layer->m_isPlatformer || (layer->m_level && layer->m_level->m_twoPlayerMode)) {
            return;
        }
        // v2.97.3: in ship a press is a held climb and the ship path puts the button back to what
        // you really hold every step, so the scan stays out of it (unless ship inputs are buffered)
        if (p1->m_isShip && !buf.shipBuffer) {
            return;
        }
        if (!buf.queue.empty() || p1->m_isDead) {
            return;
        }
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        if (--buf.sinceScan <= 0) {
            buf.sinceScan = std::max(12, buf.survivalStride);
            auto start = std::chrono::steady_clock::now();
            auto choice = survivalScan(layer, p1, dual);
            // a scan that costs more than a click's budget is done less often from now on
            auto cost = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (cost > buf.budgetMs) {
                buf.sinceScan = std::min(buf.sinceScan * 2, std::max(12, buf.survivalStride) * 8);
            }
            if (choice.takeOver) {
                if (buf.explain || buf.deathLog) {
                    say("survival: {} -> {} ({}t)", survival_policy::name(buf.autoAction), survival_policy::name(choice.action),
                        choice.ticks);
                }
                if (choice.action == survival_policy::Action::Release) {
                    // v2.97.3: letting go is handed to the game like wave auto-release does it. The
                    // button is released once and stays released - nothing is driven, nothing is
                    // re-pressed, and your own release afterwards is swallowed. Driving it instead
                    // meant handing control back one scan later, and that hand-back pressed the
                    // button again for a player who was still physically holding: a click they never
                    // made.
                    buf.autoAction = survival_policy::Action::None;
                    if (buf.appliedInput) {
                        buf.pickReleased = true;
                        buf.autoDash = false;
                        sendButton(layer, false);
                    }
                }
                else {
                    if (choice.action != buf.autoAction) {
                        buf.autoActionTicks = 0;
                    }
                    buf.pickReleased = false;
                    buf.autoAction = choice.action;
                }
            }
            else {
                // nothing imminent: follow what you're really holding again
                buf.autoAction = survival_policy::Action::None;
            }
        }
        if (buf.autoAction == survival_policy::Action::None) {
            return;
        }
        bool want = survival_policy::wantsDown(buf.autoAction, buf.autoActionTicks, std::max(1, buf.survivalTap));
        ++buf.autoActionTicks;
        if (want != buf.appliedInput) {
            sendButton(layer, want);
        }
    }

    // v2.4 wave auto-release (practice mode only): while you hold in wave, check every
    // tick whether holding crashes within the next `autoWindow` ticks. If it does and
    // letting go now clearly survives longer, let go for you. Your own release later is
    // swallowed, and your next press works as normal.
    void tryAutoRelease(PlayLayer* layer, PlayerObject* p1) {
        if ((!buf.autoRelease && !buf.robotAutoRelease && !buf.dashAutoRelease) || buf.autoReleased || layer->m_isPlatformer) {
            return;
        }
        if (!layer->m_isPracticeMode && !buf.autoNormalRuns) {
            // v3.0: silently doing nothing here is why auto-release looked broken in a normal run.
            if (!buf.autoReleaseToldNormal) {
                buf.autoReleaseToldNormal = true;
                say("auto release is practice-only: turn on \"Auto-release in normal runs\" to use it here");
            }
            return;
        }
        if (!buf.queue.empty() || !buf.realInput || !buf.appliedInput || !buf.isPlayer1 || !buf.ghost1) {
            return;
        }
        if (layer->m_level && layer->m_level->m_twoPlayerMode) {
            return;
        }
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        bool dash = p1->m_isDashing || (p2 && p2->m_isDashing);
        bool wave = !dash && (p1->m_isDart || (p2 && p2->m_isDart));
        bool robot = !dash && !wave && (p1->m_isRobot || (p2 && p2->m_isRobot));
        if (p1->m_isDead || !((dash && buf.dashAutoRelease) || (wave && buf.autoRelease) || (robot && buf.robotAutoRelease))) {
            return;
        }
        bool mini = (p1->m_isDart && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);

        int window = st(std::clamp(buf.autoWindow, 2, 24));
        buf.sawMover = false;
        buf.orbClick = buf.assumeOrbs;
        SimEnd end;
        // v3.0: "holding" is simulated both ways - pressing now and staying pressed, and
        // continuing the hold you are already in - and the longer of the two is used. The old
        // single run relied on the ghost inheriting your held button; when it does not, the
        // "hold" run was really a released run, so holding never looked dangerous and
        // auto-release never fired.
        int hold = simulate(layer, p1, p2, dual, 0, true, window, -1, window, &end);
        buf.skipPress = true;
        int keep = simulate(layer, p1, p2, dual, 0, true, window, -1, window, &end);
        buf.skipPress = false;
        hold = std::max(hold, keep);
        if (hold >= window || buf.ghostHitPortal) {
            return;
        }

        // v2.12 robot: letting go ends the jump boost; judged like a cube jump (landing = safe).
        int horizon = wave ? fullWaveHorizon(mini) : st(std::clamp(buf.groundHorizon, 48, 240));
        if (dash && (p1->m_isDart || p1->m_isBird || p1->m_isSwing)) {
            horizon = fullFlyerHorizon();
        }
        buf.trackMovers = buf.avoidMovers;
        int release = simulateOrbs(layer, p1, p2, dual, 0, false, horizon, -1, horizon, &end);
        buf.trackMovers = false;
        if (release < horizon && release < hold + st(10)) {
            // v3.0: say it once, so "auto release does nothing" can be told apart from "it
            // decided letting go was not better".
            if (buf.explain && !buf.autoReleaseToldWeak) {
                buf.autoReleaseToldWeak = true;
                say("auto release: letting go lives {}t, holding dies in {}t - not a clear enough gain to let go for you", release, hold);
            }
            return;
        }
        if (buf.avoidMovers && buf.sawMover) {
            return;
        }
        buf.autoReleased = true;
        buf.autoDash = dash;
        sendButton(layer, false);
        say("AUTO release{}: holding dies in {}t, letting go lives {}t", dash ? " (dash)" : (robot ? " (robot)" : ""), hold, release);
    }

    void deliverPending(PlayLayer* layer, PlayerObject* player) {
        if (buf.sinceInput <= 998) {
            ++buf.sinceInput;
        }
        if ((buf.avoidMovers || buf.predictMovers) && !watched.empty() && lastWatchedTick != tickCount) {
            updateWatched();
        }

        bool twoPlayer = layer->m_level && layer->m_level->m_twoPlayerMode;
        bool dual = !twoPlayer && layer->m_gameState.m_isDualMode && layer->m_player2;
        if (!buf.shipBuffer && (player->m_isShip || (dual && layer->m_player2->m_isShip))) {
            resetPending();
            buf.autoReleased = false;
            if (buf.appliedInput != buf.realInput && !survivalDriving() && !buf.pickReleased) {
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
            if (buf.appliedInput != buf.realInput && !buf.autoReleased && !survivalDriving() && !buf.pickReleased) {
                sendButton(layer, buf.realInput);
            }
            if (!survivalDriving()) {
                tryAutoRelease(layer, player);
            }
            sweepGhostLayer();
            return;
        }

        // Check before decrementing: an input queued with N ticks fires right before
        // physics step N, which is exactly what simulate(delay = N) tested.
        while (!buf.queue.empty() && buf.queue.front().ticksLeft <= 0) {
            bool down = buf.queue.front().down;
            buf.queue.pop_front();
            buf.releaseShift = down ? buf.shift : 0;
            if (down != buf.appliedInput) {
                sendButton(layer, down);
            }
        }
        for (auto& q : buf.queue) {
            --q.ticksLeft;
        }
        if (buf.queue.empty()) {
            buf.shift = 0;
        }
    }
}

// In-game menu: F3 in a level. Stage, the main switches,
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
        mod->setSettingValue<bool>("predict-moving-objects", true);
        if (which == 2) {
            mod->setSettingValue<bool>("ship-buffer", true);
            mod->setSettingValue<bool>("performance-mode", false);
            mod->setSettingValue<bool>("training-mode", false);
            mod->setSettingValue<bool>("smart-prediction", true);
            mod->setSettingValue<bool>("orb-align", true);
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
    // v3.9: enable moving-object & all-19-easing prediction by default once for existing installs.
    if (!Mod::get()->getSavedValue<bool>("predict-movers-v390", false)) {
        Mod::get()->setSettingValue<bool>("predict-moving-objects", true);
        Mod::get()->setSavedValue("predict-movers-v390", true);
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
    say("v3.9 loaded (GD 2.2091 / Geode 6.1). All 19 easing styles at any move time, orbs first, F3 x4 menu, hold Tab bypass");
}

class $modify(BufPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", HOOK_PRIORITY);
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
        // v2.96.2: dying while holding a click used to leave a button down. A press the buffer had
        // already delivered stays down in the game when the release that was queued behind it is
        // dropped here, and `realInput` used to keep saying "still holding", which re-pressed the
        // button by itself on the next body. Both are cleared now: the game is told the button is
        // up on the next live step, and nothing is considered held.
        buf.attemptReset = true;
        buf.autoAction = survival_policy::Action::None;
        buf.pickReleased = false;
        buf.sinceScan = 0;
        buf.realInput = false;
        buf.appliedInput = false;
        buf.autoReleased = false;
        buf.autoDash = false;
        buf.autoReleaseToldNormal = false;
        buf.autoReleaseToldWeak = false;
        buf.rapid = 0;
        buf.sinceInput = 999;
        // v2.96.1: a held bypass never outlives the attempt. Holding Tab through a death used
        // to leave the next attempt with the buffer switched off; the new attempt now always
        // starts on the stage it says it is on, and Tab has to be pressed again.
        buf.bypass.reset();
        applyStage();
        forgetPress();
        memoryDeath();
        benchFinish();
        refreshHeatmap();
        endAttempt();
        finishDrift(" (died)");
    }

    // v2.95: GD 2.209 removed the replay path from PlayLayer, so init() is (level, dontCreateObjects).
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) {
            return false;
        }
        dropGhosts();
        // v2.96.1: every attempt starts with the buffer as the stage says - a Tab that was
        // being held on the last attempt is not carried over (it has to be pressed again).
        buf.bypass.reset();
        // v2.96.2: brand new player objects, nothing of the last attempt is still held
        buf.attemptReset = false;
        buf.pickReleased = false;
        buf.autoAction = survival_policy::Action::None;
        buf.sinceScan = 0;
        buf.realInput = false;
        buf.appliedInput = false;
        buf.held1 = buf.held2 = false;
        readSettings();
        applyStage();
        exportLines.clear();
        logClock = 0;
        loadMemory(level);
        buf.orbsHeld = 0;  // v3.6: this level's count of clicks held onto an orb
        // v3.8: say what the orb rules will do on this level, so an off switch is never silent.
        say("orbs: align {}, timing {}, assume hit {}, window {}t{} | an orb press is decided before any other rule", buf.orbAlign ? "on" : "OFF",
            buf.orbTiming ? "on" : "OFF", buf.assumeOrbs ? "on" : "off", buf.orbWindow,
            buf.orbAlign && buf.orbTiming ? "" : " - turn \"Orb alignment\" and \"Orb timing\" on in the mod settings");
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

        auto* hint = CCLabelBMFont::create("F6 stage  F3 x4 menu  F8 copy log  F9 console  F10 path  F11 forget", "chatFont.fnt");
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

        buf.realInput = false;
        buf.appliedInput = false;
        buf.held1 = buf.held2 = false;
        buf.isPlayer1 = true;
        buf.sinceInput = 999;
        buf.rapid = 0;
        forgetPress();
        return true;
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
        benchFinish();
        benchNeedStart = true;
        endAttempt();
        buf.usedThisAttempt = false;
        buf.shipTapStreak = 0;
        buf.shipStraight = false;
        resetPending();
        forgetPress();
        if (buf.pathNode) {
            buf.pathNode->clear();
        }
        buf.autoReleased = false;
        watched.clear();
        movingNow.clear();
        movingRecent.clear();
        movers.clear();
        placedMovers.clear();
        activeMoveCmds.clear();
        activeRotateCmds.clear();
        liveMoveCmds.clear();
        liveRotateCmds.clear();
        lastWatchedTick = -1;
        lastNativeSyncTick = -1;
        drift.active = false;
        PlayLayer::resetLevel();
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
            return;
        }
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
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
        if (buf.simulating) {
            PlayerObject::update(dt);
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && this == layer->m_player1) {
            ++tickCount;
            ++logClock;
            // v2.96: the bypass key is read from the OS every step, so a key-up lost while
            // the game was out of focus still brings the buffer straight back.
            pollBypass();
            // v2.96.2: first live step of the body that replaced a dead one (a checkpoint respawn
            // in practice mode keeps the same PlayLayer, so init() never ran for it). Nothing may
            // still be held: no queued input, no phantom press, and if the buffer had delivered a
            // press whose release died with the attempt, the button is released in the game.
            if (buf.attemptReset && !this->m_isDead) {
                buf.attemptReset = false;
                resetPending();
                buf.autoAction = survival_policy::Action::None;
                buf.pickReleased = false;
                buf.sinceScan = 0;
                buf.realInput = false;
                buf.appliedInput = false;
                buf.held1 = buf.held2 = false;
                buf.autoReleased = false;
                buf.autoDash = false;
                buf.rapid = 0;
                buf.sinceInput = 999;
                // v2.96.3: always start the new body with the button up. In wave the game keeps
                // its own hold alive across a respawn (and a press made during the death
                // animation does too), so a stale hold is released here whether or not the
                // buffer thinks it delivered one.
                sendButton(layer, false);
            }
            if (buf.enabled) {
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
            if (buf.enabled) {
                // v2.97: hold / release / tap - whichever of them lives longest from here
                survivalStep(layer, this);
                deliverPending(layer, this);
                livePath(layer, this);
            }
        }

        bool isP1 = layer && this == layer->m_player1;
        if (isP1) {
            // v2.37: getPosition() is updated every physics step; PlayerObject::m_position lags
            // behind, which kept CBF sync, the drift check, path view and memory slices off.
            buf.tickStartX = getPosition().x;
            buf.inRealUpdate = true;
        }
        PlayerObject::update(dt);
        if (isP1) {
            benchStep(this);
            buf.inRealUpdate = false;
            float dx = getPosition().x - buf.tickStartX;
            if (std::abs(dx) > 0.01f) {
                buf.tickDx = dx;
            }
            // The ghost must step with the dt the real player gets. v2.23: with unlocked FPS the
            // step length jitters from frame to frame, so use a running average; a big jump
            // (FPS cap or time warp changed) is taken over straight away. (P1 only: with CBF,
            // P2 can be stepped in pieces of a tick.)
            if (dt > 0.f) {
                float avg = buf.tickLength;
                buf.tickLength = (avg > 0.f && std::abs(dt - avg) < avg * 0.3f) ? avg * 0.9f + dt * 0.1f : dt;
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
            // v2.43: the game can still refuse the orb inside ringJump, so the orb only counts
            // as used if it actually changed the ghost's motion or gravity.
            double vy = m_yVelocity;
            bool upsideDown = m_isUpsideDown;
            bool dashing = m_isDashing;
            PlayerObject::ringJump(ring, skipCheck);
            if (m_yVelocity != vy || m_isUpsideDown != upsideDown || m_isDashing != dashing) {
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
            buf.orbsUsed.insert(ring);
            if (buf.orbUsedTick < 0) {
                buf.orbUsedTick = buf.simTick;
                buf.usedOrb = ring;
            }
        }
        PlayerObject::startDashing(ring);
    }
};

// Shortcuts use the game's keyboard events, so they only fire while GD has focus.
class $modify(BufKeyboard, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(enumKeyCodes key, bool isKeyDown, bool isKeyRepeat, double timestamp) {
        auto* layer = GameManager::get()->m_playLayer;
        // v2.96: four quick F3 taps open the menu (v2.85-v2.95 opened it on one press). One
        // press now does nothing, so a stray F3 while playing can't pause the level.
        bool opened = false;
        buf.menuTaps.feed(key == KEY_F3, isKeyDown, isKeyRepeat, layer != nullptr,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(), opened);
        if (opened) {
            releaseBypassForMenu();
            if (!layer->m_isPaused) {
                layer->pauseGame(true);
            }
            BufferMenu::open();
            return true;
        }
        if (!isKeyRepeat && static_cast<int>(key) == BYPASS_VK) {
            // v2.96: hold Tab to step out of the buffer's way, let go to get it back. Only in
            // a level, and the event is still passed on so nothing else that listens loses its
            // key state.
            if (layer && !layer->m_isPaused) {
                setBypass(isKeyDown);
            }
            return CCKeyboardDispatcher::dispatchKeyboardMSG(key, isKeyDown, isKeyRepeat, timestamp);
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

class $modify(BufEffectManager, GJEffectManager) {
    void createMoveCommand(
        CCPoint pt, int groupID, float duration, int easingType, float easingRate,
        bool lockPlayerX, bool lockPlayerY, bool lockCameraX, bool lockCameraY,
        float moveModX, float moveModY, int uniqueID, int controlID
    ) {
        GJEffectManager::createMoveCommand(
            pt, groupID, duration, easingType, easingRate,
            lockPlayerX, lockPlayerY, lockCameraX, lockCameraY,
            moveModX, moveModY, uniqueID, controlID
        );
        if (!buf.simulating) {
            onMoveCommandCreated(
                pt, groupID, duration, easingType, easingRate,
                lockPlayerX, lockPlayerY, lockCameraX, lockCameraY,
                moveModX, moveModY, uniqueID, controlID
            );
        }
    }

    void createRotateCommand(
        float offset, float duration, int targetID, int centerID,
        int easingType, float easingRate, bool lockRotation,
        bool player1, bool player2, int uniqueID, int controlID
    ) {
        GJEffectManager::createRotateCommand(
            offset, duration, targetID, centerID,
            easingType, easingRate, lockRotation,
            player1, player2, uniqueID, controlID
        );
        if (!buf.simulating) {
            onRotateCommandCreated(
                offset, duration, targetID, centerID,
                easingType, easingRate, lockRotation,
                player1, player2, uniqueID, controlID
            );
        }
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

    void moveObjects(CCArray* objects, double dx, double dy, bool lockPlayerY) {
        GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
        if (!buf.simulating && objects && (dx != 0.0 || dy != 0.0)) {
            noteMovedObjects(this, objects, dx, dy);
        }
    }

    void rotateObjects(CCArray* objects, float rotation, CCPoint position, CCPoint offset, bool finished, bool unused) {
        if (!buf.simulating && objects && rotation != 0.f) {
            notePreRotateObjects(this, objects, rotation, position, offset, finished);
        }
        GJBaseGameLayer::rotateObjects(objects, rotation, position, offset, finished, unused);
    }

    void rotateObject(GameObject* object, float rotation) {
        if (!buf.simulating && object && rotation != 0.f) {
            notePreRotateSingle(this, object);
        }
        GJBaseGameLayer::rotateObject(object, rotation);
    }

    void processMoveActionsStep(float dt, bool visibleFrame) {
        GJBaseGameLayer::processMoveActionsStep(dt, visibleFrame);
        if (!buf.simulating) {
            onPostMoveActionsStep(this, dt);
        }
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
            if ((buf.avoidMovers || buf.predictMovers) && objects) {
                auto& list = *objects;
                for (int i = 0; i < objectCount; ++i) {
                    auto* object = list[i];
                    if (object && hasType(MOVER_TYPES, object)) {
                        watchObject(object);
                    }
                }
            }
            GJBaseGameLayer::collisionCheckObjects(player, objects, objectCount, dt);
            return;
        }
        buf.collisionCheckedStep = true;
        static std::vector<GameObject*> relevant;
        relevant.clear();
        if (static_cast<int>(relevant.capacity()) < objectCount + static_cast<int>(movers.size())) {
            relevant.reserve(objectCount + static_cast<int>(movers.size()));
        }

        // Hot loop: runs for every nearby object, every ghost tick. One type lookup per
        // object, no bounds-checked at(), and the ghost rect is only fetched if needed.
        uint64_t keep = buf.smart ? (COLLIDING_TYPES | INTERACT_TYPES) : COLLIDING_TYPES;
        if (player->m_isDart) {
            keep |= GRAVITY_PORTAL_TYPES;
        }
        bool haveRect = false;
        CCRect ghostRect;
        auto& list = *objects;
        for (int i = 0; i < objectCount; ++i) {
            auto* object = list[i];
            if (!object) {
                continue;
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
                        auto const& r = object->getObjectRect();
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

        // Fast-moving objects that started in another 100x100 section aren't in `*objects`
        // when `placeMovers` moves them into the ghost's path; include any that are now near
        // the ghost so cross-section fast movers (hazards, blocks, orbs, pads, portals) are
        // collision-checked on every step.
        if (buf.predictMovers && !movers.empty()) {
            CCPoint gp = player->getPosition();
            for (auto const& m : movers) {
                auto* object = m.object;
                if (!object || !prediction_policy::moverNearGhost(m.curX, m.curY, m.prevX, m.prevY, gp.x, gp.y)) {
                    continue;
                }
                if (!buf.simDisabled.empty() && buf.simDisabled.contains(object)) {
                    continue;
                }
                auto type = static_cast<unsigned>(object->m_objectType);
                uint64_t bit = type < 64 ? (1ull << type) : 0;
                if (!(keep & bit)) {
                    continue;
                }
                if (buf.haveRealRect && (bit & HAZARD_TYPES)) {
                    if (!buf.harmless.empty() && buf.harmless.contains(object)) {
                        continue;
                    }
                    if (buf.simTick <= 1) {
                        auto const& r = object->getObjectRect();
                        if (r.intersectsRect(buf.coreRect1) || r.intersectsRect(buf.coreRect2)) {
                            buf.harmless.insert(object);
                            continue;
                        }
                    }
                }
                if (std::find(relevant.begin(), relevant.end(), object) == relevant.end()) {
                    relevant.push_back(object);
                    if (buf.trackMovers && (COLLIDING_TYPES & bit)) {
                        watchObject(object);
                    }
                }
            }
        }

        GJBaseGameLayer::collisionCheckObjects(player, &relevant, static_cast<int>(relevant.size()), dt);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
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
        }
        GJBaseGameLayer::playerTouchedRing(player, ring);

        // v2.2 calculation mode: assume you click every orb you touch, on time. Without
        // this the ghost (which only has the one click being tested) misses the next orb in a
        // chain, falls, and the mod thinks a perfectly good click is a death.
        if (buf.simulating && buf.orbClick) {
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
                player->pushButton(PlayerButton::Jump);
                autoClick = true;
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
            // v2.75: a toggle orb that switches a group off: the ghost stops colliding with
            // that group for the rest of this prediction (the real objects aren't touched)
            if (!activate) {
                if (auto* objects = this->getGroup(group)) {
                    for (auto* object : CCArrayExt<GameObject*>(objects)) {
                        buf.simDisabled.insert(object);
                    }
                }
            }
            return;
        }
        GJBaseGameLayer::toggleGroupTriggered(group, activate, remapKeys, triggerID, controlID);
    }

    void spawnGroup(int group, bool ordered, double delay, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::spawnGroup(group, ordered, delay, remapKeys, triggerID, controlID);
    }

    void toggleGroup(int id, bool activate) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::toggleGroup(id, activate);
    }

    void pickupItem(EffectGameObject* object) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::pickupItem(object);
    }

    void updateCounters(int itemId, int value) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::updateCounters(itemId, value);
    }

    void activateItemEditTrigger(ItemTriggerGameObject* object) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::activateItemEditTrigger(object);
    }

    void activateItemCompareTrigger(ItemTriggerGameObject* object, std::vector<int> const& remapKeys) {
        if (buf.simulating) {
            return;
        }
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
