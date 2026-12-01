#include "../src/orb_buffer_policy.hpp"
#include <cassert>
#include <set>

using namespace orb_buffer_policy;

std::vector<int> scan(ClickRange range, int learned = 0, int budget = 1000000) {
    std::vector<int> ticks;
    scanDelays(range, learned, [&](int k) {
        if (static_cast<int>(ticks.size()) >= budget) {
            return false;
        }
        ticks.push_back(k);
        return true;
    });
    return ticks;
}

int main() {
    assert(DEFAULT_WINDOW == 64);
    assert(alignmentReach(64, 16, false, false, 4) == 64);
    assert(alignmentReach(64, 128, false, false, 4) == 128);
    assert(alignmentReach(32, 128, true, false, 4) == 32); // no far-orb ship steering
    assert(alignmentReach(64, 128, false, true, 4) == 4);
    assert(alignmentReach(64, 128, true, true, 4) == 4);
    assert(alignmentReach(96, 192, false, true, 6) == 6); // scaled physics ticks
    assert(alignmentReach(0, 0, false, false, 4) == 0);

    assert(clickRange(-1, -1, 64).empty());
    assert(clickRange(8, 7, 64).empty());
    assert(clickRange(65, 80, 64).empty());
    assert(clickRange(8, 20, 0).empty());
    auto inside = clickRange(0, 20, 64);
    assert(inside.first == 1 && inside.last == 20); // no tick 0 or exit-edge +21
    assert(clickRange(0, 0, 64).empty());           // no future tick inside this orb
    auto early = clickRange(12, 30, 64);
    assert(early.first == 11 && early.last == 30);
    auto bounded = clickRange(12, 30, 16);
    assert(bounded.first == 11 && bounded.last == 16);
    assert(clickRange(0, 30, 4).last == 4);         // low latency is a real limit

    // Every possible delay is visited exactly once, even with a learned hint at
    // an edge or the midpoint. No recursion / stack growth on unlimited stages.
    for (int length = 1; length <= 128; ++length) {
        ClickRange range { 3, length + 2 };
        for (int learned : { -1, 0, 2, 3, range.center(), range.last, range.last + 1 }) {
            auto ticks = scan(range, learned);
            std::set<int> unique(ticks.begin(), ticks.end());
            assert(static_cast<int>(ticks.size()) == length);
            assert(unique.size() == ticks.size());
            assert(*unique.begin() == range.first && *unique.rbegin() == range.last);
            assert(ticks.front() == (range.contains(learned) ? learned : range.first));
        }
    }
    assert(scan({}).empty());
    assert(scan({ 1, 64 }, 0, 0).empty());
    assert(scan({ 1, 64 }, 48, 1) == std::vector<int> { 48 });
    auto large = scan({ 1, 192000 });
    assert(large.size() == 192000);
    std::sort(large.begin(), large.end());
    for (int i = 0; i < 192000; ++i) {
        assert(large[i] == i + 1);
    }

    // Regression: eight sequential probes never reached a late +45..+51 orb
    // window. The same budget now samples all quarters of the orb's pass.
    auto limited = scan({ 1, 64 }, 0, 8);
    assert(limited.size() == 8);
    std::vector<int> safe;
    for (int k : limited) {
        if (k >= 45 && k <= 51) {
            safe.push_back(k);
        }
    }
    assert(!widestSafeWindow(safe).empty());

    // A late probe dying before its press only rules out later delays. Earlier
    // gaps must still be tested, including +20 which saves this simulated click.
    int lastReachable = 64;
    bool foundEarlier = false;
    scanDelays({ 1, 64 }, 0, [&](int k) {
        if (k > lastReachable) {
            return true;
        }
        if (k >= 24) {
            lastReachable = k - 1;
        }
        if (k == 20) {
            foundEarlier = true;
        }
        return true;
    });
    assert(foundEarlier);

    // Unordered / duplicated samples cannot invent safety across untested gaps.
    assert(widestSafeWindow({}).empty());
    assert(widestSafeWindow({ 0, -1 }).empty());
    assert(widestSafeWindow({ 17 }).center() == 17);
    auto window = widestSafeWindow({ 30, 12, 10, 13, 11, 12, 31 });
    assert(window.first == 10 && window.last == 13 && window.center() == 11);
    auto gap = widestSafeWindow({ 10, 12, 14 });
    assert(gap.first == 10 && gap.last == 10);
    auto tied = widestSafeWindow({ 8, 7, 4, 3 });
    assert(tied.first == 3 && tied.last == 4); // earlier on equal width
    assert(widestSafeWindow({ 3, 4, 5, 6, 7 }).center() == 5);
    // Sparse safe samples should favor a tested central tick, not the entry edge.
    assert(widestSafeWindow({ 1, 8, 16, 24, 32, 40, 48, 56 }, 32).center() == 32);
    assert(widestSafeWindow({ 3, 4, 17, 18 }, 16).first == 17);
    assert(widestSafeWindow({ 1, 2, 3, 32 }, 32).center() == 2); // width still wins
    assert(widestSafeWindow({ 7, 9 }, 8).center() == 7);       // earlier on a final tie
    return 0;
}
