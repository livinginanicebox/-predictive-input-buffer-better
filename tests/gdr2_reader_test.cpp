#include "../src/gdr2_reader.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

namespace {
    // Independent fixture writer, intentionally explicit about the wire types.
    struct Bytes {
        std::vector<uint8_t> data { 'G', 'D', 'R' };
        void var(uint64_t n) {
            do { auto b = static_cast<uint8_t>(n & 127); n >>= 7; data.push_back(b | (n ? 128 : 0)); } while (n);
        }
        void text(std::string const& s) { var(s.size()); data.insert(data.end(), s.begin(), s.end()); }
        void f32(float n) { auto v = std::bit_cast<uint32_t>(n); for (int i = 3; i >= 0; --i) data.push_back(static_cast<uint8_t>(v >> (i * 8))); }
        void f64(double n) { auto v = std::bit_cast<uint64_t>(n); for (int i = 7; i >= 0; --i) data.push_back(static_cast<uint8_t>(v >> (i * 8))); }
    };
    Bytes header(std::string const& tag = "", bool platformer = false, float duration = 2.f, double tps = 240.0) {
        Bytes b;
        b.var(2); b.text(tag); b.text("author"); b.text("description");
        b.f32(duration); b.var(22091); b.f64(tps); b.var(4567); b.var(2);
        b.data.push_back(1); b.data.push_back(platformer);
        b.text("FixtureBot"); b.var(7); b.var(1001); b.text("Orb platform route");
        b.var(3); b.data.insert(b.data.end(), {9, 8, 7}); // opaque replay extension
        return b;
    }
    std::vector<uint8_t> basic() {
        auto b = header();
        b.var(0); b.var(4); b.var(4);
        for (auto n : { 21, 20, 41, 20 }) b.var(static_cast<uint64_t>(n)); // frames 10,20,40,50
        return b.data;
    }
    gdr2::Replay loadFixture(char const* name) {
        auto path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / name;
        std::ifstream in(path, std::ios::binary);
        assert(in);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto parsed = gdr2::parse(bytes);
        assert(parsed);
        return std::move(*parsed.replay);
    }
}

int main() {
    auto data = basic();
    auto result = gdr2::parse(data);
    assert(result && result.error.empty());
    auto const& r = *result.replay;
    assert(r.duration == 2.f && r.tps == 240.0 && r.gameVersion == 22091);
    assert(r.levelID == 1001 && r.levelName == "Orb platform route" && r.botName == "FixtureBot");
    assert(r.seed == 4567 && r.coins == 2 && r.ldm && !r.platformer);
    assert(r.inputs.size() == 4 && r.player1Inputs == 4 && r.deaths.empty());
    assert(r.inputs[0].frame == 10 && r.inputs[0].down && r.inputs[0].button == 1 && !r.inputs[0].player2);
    assert(r.inputs[3].frame == 50 && !r.inputs[3].down);

    // Every truncation fails, including missing input bytes, payload lengths and
    // prefixes. Malformed files never produce a partial, usable recording.
    for (size_t i = 0; i < data.size(); ++i) assert(!gdr2::parse(std::span(data).first(i)));
    auto bad = data; bad[0] = 'X'; assert(!gdr2::parse(bad));
    bad = data; bad[3] = 1; assert(!gdr2::parse(bad));
    bad = data; bad.push_back(0); assert(!gdr2::parse(bad));
    assert(!gdr2::parse(std::vector<uint8_t>(gdr2::MAX_FILE_BYTES + 1, 0)));
    assert(!gdr2::parse(std::vector<uint8_t>{'G','D','R',0x82,0})); // noncanonical integer
    assert(!gdr2::parse(std::vector<uint8_t>{'G','D','R',2,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,2}));

    auto b = header(); b.var(0); b.var(gdr2::MAX_INPUTS + 1); b.var(0);
    assert(!gdr2::parse(b.data));
    b = header(); b.var(gdr2::MAX_DEATHS + 1); assert(!gdr2::parse(b.data));
    b = header(); b.var(0); b.var(1); b.var(2); b.var(1); assert(!gdr2::parse(b.data)); // P1 > total
    b = header(); b.var(0); b.var(2); b.var(2); b.var(gdr2::MAX_FRAME * 2 + 1); b.var(2);
    assert(!gdr2::parse(b.data)); // cumulative frame overflow, not just delta overflow
    b = header(); b.var(2); b.var(gdr2::MAX_FRAME); b.var(1); b.var(0); b.var(0);
    assert(!gdr2::parse(b.data));
    b = header("", false, -1.f); b.var(0); b.var(0); b.var(0); assert(!gdr2::parse(b.data));
    for (double rate : { 0.0, -240.0, 29.0, 1921.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() }) {
        b = header("", false, 2.f, rate); b.var(0); b.var(0); b.var(0); assert(!gdr2::parse(b.data));
    }
    b = header(); b.var(0); b.var(0); b.var(0); assert(gdr2::parse(b.data)); // parsing != eligibility for assistance

    // P2 frame accumulator resets, equal-frame ordering stays stable (P1 first).
    b = header(); b.var(2); b.var(25); b.var(25); b.var(4); b.var(2);
    b.var(201); b.var(40); // P1 100 down,120 up
    b.var(11); b.var(190); // P2 5 down,100 up
    result = gdr2::parse(b.data); assert(result);
    auto const& dual = *result.replay;
    assert(dual.deaths == (std::vector<uint64_t>{25,50}));
    assert(dual.inputs[0].player2 && dual.inputs[0].frame == 5);
    assert(!dual.inputs[1].player2 && dual.inputs[1].frame == 100);
    assert(dual.inputs[2].player2 && dual.inputs[2].frame == 100);
    b = header("", true); b.var(0); b.var(2); b.var(2);
    b.var((12 << 3) | (2 << 1) | 1); b.var((3 << 3) | (3 << 1));
    result = gdr2::parse(b.data); assert(result && result.replay->inputs[0].button == 2 && result.replay->inputs[1].frame == 15);
    b = header("", true); b.var(0); b.var(1); b.var(1); b.var(1); assert(!gdr2::parse(b.data)); // button zero

    // Unknown input tags must consume EACH length+payload; otherwise payload
    // bytes are accidentally turned into extra input frames.
    b = header("OtherBotState"); b.var(0); b.var(2); b.var(2);
    b.var(21); b.var(3); b.data.insert(b.data.end(), {0xff, 0xff, 0xff});
    b.var(20); b.var(0);
    result = gdr2::parse(b.data); assert(result && result.replay->inputs[1].frame == 20);
    for (size_t i = b.data.size() - 7; i < b.data.size(); ++i) assert(!gdr2::parse(std::span(b.data).first(i)));
    b = header("Phys"); b.var(0); b.var(1); b.var(1); b.var(21); b.var(28);
    b.f32(100.f); b.f32(20.f); b.f32(90.f); b.f64(1.25); b.f64(-2.5);
    assert(gdr2::parse(b.data));
    b.data.back() = 0xff; assert(gdr2::parse(b.data)); // finite but odd velocity still not applied
    b = header("Phys"); b.var(0); b.var(1); b.var(1); b.var(21); b.var(1); b.data.push_back(0);
    assert(!gdr2::parse(b.data));
    b = header("Phys"); b.var(0); b.var(1); b.var(1); b.var(21); b.var(28);
    b.f32(std::numeric_limits<float>::quiet_NaN()); b.f32(0); b.f32(0); b.f64(0); b.f64(0);
    assert(!gdr2::parse(b.data));

    // Golden files were exported by the actual upstream v2 writer, not this test
    // writer; see fixtures/README.md for provenance and regeneration details.
    auto plain = loadFixture("gdr2-v2-plain.gdr2");
    assert(plain.tps == 240.0 && plain.gameVersion == 22091 && plain.inputs.size() == 4);
    assert(plain.inputs[0].frame == 12 && plain.inputs[2].frame == 120);
    auto phys = loadFixture("gdr2-v2-phys.gdr2");
    assert(phys.inputTag == "Phys" && phys.inputs.size() == 2 && phys.inputs[1].frame == 48);

    // Deterministic corruption sweep: malformed inputs terminate with no unsafe
    // allocation/shift/read. Run the same code under ASan/UBSan as well.
    std::mt19937 rng(4421);
    for (int i = 0; i < 6000; ++i) {
        bad = data;
        auto index = static_cast<size_t>(rng()) % bad.size();
        bad[index] = static_cast<uint8_t>(rng());
        auto parsed = gdr2::parse(bad);
        if (parsed) assert(parsed.replay->inputs.size() <= gdr2::MAX_INPUTS);
    }
}
