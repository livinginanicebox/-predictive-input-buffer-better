#include "../src/replay_guide_policy.hpp"
#include <cassert>
#include <limits>
#include <vector>

using namespace replay_guide_policy;

int main() {
    assert(displayText("A<cg>\nB\t") == "A cg  B ");
    assert(displayText("abcdef", 3) == "abc...");
    assert(displayText("\xc3\xa9", 2) == "\xc3\xa9"); // valid UTF-8 preserved
    assert(displayText("\xc3\xa9", 1) == "...");      // never cut between bytes
    assert(displayText("\xff\xc0\xaf") == "???");  // invalid/overlong UTF-8 replaced
    assert(displayText("\xed\xa0\x80") == "???");  // surrogate codepoint rejected
    assert(displayText("\xf4\x90\x80\x80") == "????");
    assert(displayText("\xe2\x80\xae" "evil") == " evil"); // bidi controls removed
    assert(displayText(std::string("a\0b", 3)) == "a b");
    assert(frame(480) == 240.0 && frame(481) == 240.5);
    assert(frame(480, ClockMode::NativeCounter) == 480.0);
    assert(unitsPerStep(ClockMode::PhysicsTicks) == 1.0 && unitsPerStep(ClockMode::NativeCounter) == 2.0);
    assert(ratesMatch(240, 240) && ratesMatch(240, 240.01));
    assert(!ratesMatch(240, 288) && !ratesMatch(240, 480) && !ratesMatch(240, 120));
    assert(!ratesMatch(240, std::numeric_limits<double>::quiet_NaN()));

    Clock clock;
    for (uint32_t i = 0; i < 100; ++i) assert(clock.observe(i * 2, i / 240.0));
    assert(clock.ready && ratesMatch(240, clock.tps) && clock.stepFrames == 1.0);
    assert(clock.observe(198, 99 / 240.0)); // duplicate sample from a mid-tick click
    assert(!clock.observe(100, 10 / 240.0) && !clock.ready); // unannounced backwards seek
    assert(!clock.observe(10, std::numeric_limits<double>::infinity()));
    clock.reset();
    for (uint32_t i = 0; i < 40; ++i) assert(clock.observe(1000 + i, 5.0 + i / 480.0));
    assert(clock.ready && ratesMatch(240, clock.tps) && clock.stepFrames == 0.5); // native split steps
    // Unwarped time, not the time-warped PlayerObject delta, sets the recorded rate.
    clock.reset();
    for (uint32_t i = 0; i < 24; ++i) clock.observe(i * 2, i / 240.0);
    for (uint32_t i = 24; i < 80; ++i) clock.observe(i * 2, 23 / 240.0 + (i - 23) / 360.0);
    assert(clock.ready && ratesMatch(360, clock.tps) && !ratesMatch(240, clock.tps));

    gdr2::Replay r;
    r.levelID = 1001; r.levelName = "Test"; r.gameVersion = 22091;
    r.inputs = {{10,1,false,true},{20,1,false,false},{40,1,false,true},{50,1,false,false}};
    r.player1Inputs = r.inputs.size();
    assert(incompatibility(r, 1001, "Test", false, false).empty());
    assert(!incompatibility(r, 1002, "Test", false, false).empty());
    assert(!incompatibility(r, 1001, "Test", true, false).empty());
    assert(!incompatibility(r, 1001, "Test", false, true).empty());
    auto bad = r; bad.player1Inputs = 0;
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());
    bad = r; bad.inputs[0].player2 = true;
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());
    bad = r; bad.deaths = { 24 };
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());
    bad = r; bad.inputs[0].button = 3;
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());
    bad = r; bad.inputs.clear();
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());
    bad = r; bad.levelID = 0;
    assert(incompatibility(bad, 0, "Test", false, false).empty());
    assert(!incompatibility(bad, 0, "Other Test", false, false).empty());
    bad.levelName.clear(); // no metadata is visibly warned about before explicit arming
    assert(incompatibility(bad, 0, "Other Test", false, false).empty());
    bad = r; bad.inputs.back().frame = 240 * 86400 + 1;
    assert(!incompatibility(bad, 1001, "Test", false, false).empty());

    Cursor c;
    c.reset(r.inputs, 0, 0, false, false);
    assert(c.running && c.next == 0);
    auto m = c.match(r.inputs, 7.25, 0, true, 4.0);
    assert(m.kind == MatchKind::Delay && m.target == 10 && m.index == 0);
    assert(c.next == 0); // probes do not consume a click
    assert(c.match(r.inputs, 0, 0, true, 4).kind == MatchKind::TooEarly);
    assert(c.match(r.inputs, 7, 0, false, 10).kind == MatchKind::Mismatch); // don't skip ahead to a later release
    c.consume(m);
    assert(c.next == 1 && c.match(r.inputs, 8, 0, true, 40).kind == MatchKind::Mismatch);
    assert(c.match(r.inputs, 20, 0, false, 4).kind == MatchKind::Immediate);
    assert(c.match(r.inputs, 20.75, 0, false, 4).kind == MatchKind::Immediate); // cannot undo a late edge
    assert(!c.expired(r.inputs, 21, 0) && c.expired(r.inputs, 21.01, 0));
    assert(c.match(r.inputs, 22, 0, false, 4).kind == MatchKind::Missed);
    c.reset(r.inputs, 20, 0, false, true); // native checkpoint includes its frame's release
    assert(c.running && c.next == 2);
    c.reset(r.inputs, 15, 0, true, true);
    assert(c.running && c.next == 1);
    c.reset(r.inputs, 15, 0, false, true);
    assert(!c.running && c.reason.find("hold") != std::string::npos);
    c.reset(r.inputs, 0, 5, false, false);
    assert(c.match(r.inputs, 12, 5, true, 4).target == 15);
    c.reset(r.inputs, 0, -15, false, false);
    assert(!c.running); // never synthesize a held input from before the run
    c.reset(r.inputs, 60, 0, false, true);
    assert(!c.running);

    gdr2::Replay redundant;
    redundant.inputs = {{0,1,false,false},{10,1,false,true},{11,1,false,true},
        {12,1,false,false},{12,1,false,true},{13,1,false,false},{15,1,false,false}};
    removeRedundantStates(redundant);
    assert(redundant.inputs.size() == 4 && redundant.player1Inputs == 4);
    assert(redundant.inputs[0].frame == 10 && redundant.inputs[1].frame == 12 && redundant.inputs[2].frame == 12);
    c.reset(redundant.inputs, 0, 0, false, false);
    assert(c.running && c.next == 0);
    std::vector<gdr2::Input> zero {{0,1,false,true},{1,1,false,false}};
    c.reset(zero, 0, 0, false, false);
    assert(c.running && c.next == 0); // from-zero preserves frame-zero inputs
    c.reset(zero, 0, 0, true, true);
    assert(c.running && c.next == 1); // checkpoint doesn't replay an already-applied frame zero

    // Forecast only: exact absolute future edges, no guessed tap length or 'click
    // every orb / skip every orb' alternative. Each candidate starts afresh.
    Forecast f { r.inputs, 0, 0, 7.25, 1.0, 0.75f };
    assert(f.frameAt(0) == 7.25 && f.frameAt(1) == 8.0 && f.frameAt(3) == 10.0);
    assert(f.delayFor(10) == 3 && f.delayFor(20) == 13 && f.delayFor(7) == 0);
    std::vector<std::pair<int,bool>> applied;
    for (int tick = 0; tick <= 44; ++tick) assert(f.through(tick, [&](bool down) { applied.emplace_back(tick, down); }));
    assert(applied == (std::vector<std::pair<int,bool>>{{3,true},{13,false},{33,true},{43,false}}));
    f = { redundant.inputs, 0, 0, 0, 1.0, 1.f };
    applied.clear();
    for (int tick = 0; tick < 20; ++tick) assert(f.through(tick, [&](bool down) { applied.emplace_back(tick, down); }));
    assert(applied == (std::vector<std::pair<int,bool>>{{10,true},{12,false},{12,true},{13,false}}));
    Forecast raw { r.inputs, 0, 2, 6, 2.0, 1.f };
    assert(raw.delayFor(12) == 3 && raw.frameAt(3) == 12);
    std::vector<gdr2::Input> flood(MAX_FORECAST_EVENTS + 1, {1,1,false,true});
    f = { flood, 0, 0, 0, 1.0, 1.f };
    size_t calls = 0;
    assert(f.through(0, [&](bool) { ++calls; }));
    assert(!f.through(1, [&](bool) { ++calls; }) && calls == MAX_FORECAST_EVENTS);
}
