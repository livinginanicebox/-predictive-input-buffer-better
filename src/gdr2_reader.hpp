#pragma once

// Original, bounded implementation of the GDR v2 wire format. Format reference:
// maxnut/GDReplayFormat, branch gdr2, d8d2f0b1193a46cdf47b413dc832616dd052b6a9.
// Integers/string lengths are unsigned LEB128; floats are BIG endian. Do not
// substitute the older JSON GDR format or the upstream README's wire tables.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace gdr2 {
    constexpr size_t MAX_FILE_BYTES = 32 * 1024 * 1024;
    constexpr size_t MAX_STRING_BYTES = 65535;
    constexpr size_t MAX_EXTENSION_BYTES = 1024 * 1024;
    constexpr size_t MAX_INPUTS = 500000;
    constexpr size_t MAX_DEATHS = 100000;
    constexpr uint64_t MAX_FRAME = std::numeric_limits<uint32_t>::max();

    struct Input {
        uint64_t frame = 0;
        uint8_t button = 1;
        bool player2 = false;
        bool down = false;
    };

    struct Replay {
        std::string inputTag, author, description, botName, levelName;
        float duration = 0.f;
        double tps = 240.0;
        uint32_t gameVersion = 0, botVersion = 0, levelID = 0;
        uint64_t seed = 0, coins = 0;
        bool ldm = false, platformer = false;
        size_t player1Inputs = 0;
        std::vector<uint64_t> deaths;
        std::vector<Input> inputs;
    };

    struct ParseResult {
        std::optional<Replay> replay;
        std::string error;
        explicit operator bool() const { return replay.has_value(); }
    };

    namespace detail {
        class Reader {
            std::span<uint8_t const> m_data;
            size_t m_at = 0;
        public:
            std::string error;
            explicit Reader(std::span<uint8_t const> bytes) : m_data(bytes) {}
            bool ok() const { return error.empty(); }
            size_t remaining() const { return m_data.size() - m_at; }
            void fail(char const* message) {
                if (ok()) error = std::string(message) + " (byte " + std::to_string(m_at) + ")";
            }
            uint8_t byte() {
                if (!ok()) return 0;
                if (remaining() == 0) { fail("Truncated GDR2 data"); return 0; }
                return m_data[m_at++];
            }
            uint64_t varint() {
                uint64_t value = 0;
                for (unsigned i = 0; i < 10 && ok(); ++i) {
                    auto b = byte();
                    if (i == 9 && b > 1) { fail("Overflowing GDR2 integer"); return 0; }
                    value |= uint64_t(b & 0x7f) << (7 * i);
                    if ((b & 0x80) == 0) {
                        if (i > 0 && b == 0) fail("Overlong GDR2 integer");
                        return value;
                    }
                }
                fail("Unterminated GDR2 integer");
                return 0;
            }
            uint32_t uint32() {
                auto n = varint();
                if (n > std::numeric_limits<uint32_t>::max()) fail("Overflowing 32-bit GDR2 metadata");
                return static_cast<uint32_t>(n);
            }
            size_t length(size_t cap) {
                auto n = varint();
                if (n > cap || n > remaining()) { fail("Invalid GDR2 length or count"); return 0; }
                return static_cast<size_t>(n);
            }
            std::span<uint8_t const> take(size_t n) {
                if (!ok()) return {};
                if (n > remaining()) { fail("Truncated GDR2 payload"); return {}; }
                auto bytes = m_data.subspan(m_at, n);
                m_at += n;
                return bytes;
            }
            std::string text() {
                auto bytes = take(length(MAX_STRING_BYTES));
                if (bytes.empty()) return {};
                return std::string(reinterpret_cast<char const*>(bytes.data()), bytes.size());
            }
            bool boolean() {
                auto b = byte();
                if (b > 1) fail("Invalid GDR2 boolean");
                return b == 1;
            }
            float f32() {
                uint32_t n = 0;
                for (int i = 0; i < 4; ++i) n = (n << 8) | byte();
                return std::bit_cast<float>(n);
            }
            double f64() {
                uint64_t n = 0;
                for (int i = 0; i < 8; ++i) n = (n << 8) | byte();
                return std::bit_cast<double>(n);
            }
        };
    }

    inline ParseResult parse(std::span<uint8_t const> bytes) {
        if (bytes.size() > MAX_FILE_BYTES) return { {}, "GDR2 file exceeds the 32 MiB import limit" };
        detail::Reader r(bytes);
        if (r.byte() != 'G' || r.byte() != 'D' || r.byte() != 'R') return { {}, "Not a binary GDR2 file (expected GDR)" };
        if (r.varint() != 2 || !r.ok()) return { {}, "Only binary GDR version 2 (.gdr2) is supported" };
        Replay out;
        out.inputTag = r.text();
        out.author = r.text();
        out.description = r.text();
        out.duration = r.f32();
        out.gameVersion = r.uint32();
        out.tps = r.f64();
        out.seed = r.varint();
        out.coins = r.varint();
        out.ldm = r.boolean();
        out.platformer = r.boolean();
        out.botName = r.text();
        out.botVersion = r.uint32();
        out.levelID = r.uint32();
        out.levelName = r.text();
        // Bot-specific replay data is never executed or applied to GD.
        r.take(r.length(MAX_EXTENSION_BYTES));
        if (!std::isfinite(out.duration) || out.duration < 0.f || out.duration > 86400.f)
            r.fail("Invalid GDR2 duration (limit: 24 hours)");
        if (!std::isfinite(out.tps) || out.tps < 30.0 || out.tps > 1920.0)
            r.fail("Unsupported GDR2 tick rate (30 to 1920 TPS required)");
        auto deathCount = r.length(MAX_DEATHS);
        if (!r.ok()) return { {}, r.error };
        out.deaths.reserve(deathCount);
        uint64_t frame = 0;
        for (size_t i = 0; i < deathCount && r.ok(); ++i) {
            auto delta = r.varint();
            if (delta > MAX_FRAME - frame) { r.fail("GDR2 death frame overflow"); break; }
            frame += delta;
            out.deaths.push_back(frame);
        }
        auto total = r.length(MAX_INPUTS);
        auto p1 = r.varint();
        if (p1 > total) r.fail("GDR2 P1 count exceeds total input count");
        if (!r.ok()) return { {}, r.error };
        out.player1Inputs = static_cast<size_t>(p1);
        out.inputs.reserve(total);
        frame = 0;
        for (size_t i = 0; i < total && r.ok(); ++i) {
            if (i == p1) frame = 0; // P2 deltas start again at zero, NOT at P1's last frame.
            auto packed = r.varint();
            auto delta = packed >> (out.platformer ? 3 : 1);
            if (delta > MAX_FRAME - frame) { r.fail("GDR2 input frame overflow"); break; }
            frame += delta;
            auto button = out.platformer ? static_cast<uint8_t>((packed >> 1) & 3) : uint8_t(1);
            if (button == 0) r.fail("Invalid GDR2 platformer button");
            out.inputs.push_back({ frame, button, i >= p1, (packed & 1) != 0 });
            if (!out.inputTag.empty()) {
                // Even UNKNOWN tags carry a length and payload on EVERY input.
                auto payload = r.take(r.length(MAX_EXTENSION_BYTES));
                if (out.inputTag == "Phys" && r.ok()) {
                    if (payload.size() != 28) { r.fail("Invalid GDR2 Phys payload size"); break; }
                    detail::Reader phys(payload);
                    for (int j = 0; j < 3; ++j) if (!std::isfinite(phys.f32())) r.fail("Non-finite GDR2 Phys value");
                    for (int j = 0; j < 2; ++j) if (!std::isfinite(phys.f64())) r.fail("Non-finite GDR2 Phys velocity");
                    // Validated, but deliberately NOT used as a teleport/physics correction.
                }
            }
        }
        if (!r.ok()) return { {}, r.error };
        if (r.remaining() != 0) return { {}, "GDR2 has trailing data or an incorrect input count" };
        std::stable_sort(out.inputs.begin(), out.inputs.end(), [](Input const& a, Input const& b) { return a.frame < b.frame; });
        return { std::move(out), {} };
    }
}
