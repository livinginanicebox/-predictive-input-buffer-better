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

    assert(activated(true, false, false, false, false)); // normal boost / gravity flip
    assert(activated(false, false, true, false, false)); // custom/toggle ring, no velocity change
    assert(activated(false, false, false, false, true)); // used this step without a second impulse
    assert(!activated(false, true, true, true, true));    // already-used ring is not a new activation
    assert(!activated(false, false, false, false, false)); // GD rejected the press

    assert(preserveCurrentActivation(true, true, false, 3)); // exit during the current CBF remainder
    assert(preserveCurrentActivation(true, true, true, 0));  // no later contact tick remains
    assert(!preserveCurrentActivation(true, true, true, 2)); // room for safe-window retiming
    assert(!preserveCurrentActivation(false, true, false, 0)); // never invent an unverified current activation
    assert(!preserveCurrentActivation(true, false, false, 0)); // already outside: do not substitute another orb

    int target = 1, other = 2;
    PendingActivation<int> pending;
    assert(pending.decide(true, false, 12) == Delivery::KeepTiming);
    pending.arm(&target, 20);
    assert(pending.target == &target && pending.remaining == 20);
    assert(pending.decide(false, false, 10) == Delivery::KeepTiming);
    assert(pending.decide(true, true, 4) == Delivery::KeepTiming); // retiming still works inside contact
    assert(pending.decide(true, false, 3) == Delivery::FireNow);  // last real contact beats the ideal route
    assert(pending.target != &other); // the guard never switches to a later orb
    pending.clear();
    assert(!pending.active() && !pending.seenContact && pending.remaining == 0);

    pending.arm(&target, 10);
    assert(pending.decide(true, true, 5) == Delivery::KeepTiming);
    assert(pending.decide(false, false, 4) == Delivery::FireNow); // never keep waiting after contact is lost
    pending.arm(&target, 0);
    assert(pending.decide(false, false, 4) == Delivery::FireNow); // deadline is a hard upper bound
    pending.arm(&target, -10);
    assert(pending.remaining == 0);

    // A slightly late/moving orb can still be clicked on actual contact, but the
    // wait is bounded even if it never appears. No indefinite "find a route" stall.
    pending.arm(&target, 3);
    for (int tick = 0; tick < 3; ++tick) {
        assert(pending.decide(false, false, 0) == Delivery::WaitForContact);
        pending.tick();
    }
    assert(pending.decide(false, false, 0) == Delivery::FireNow);
    pending.arm(&target, 3);
    assert(pending.decide(false, false, 0) == Delivery::WaitForContact);
    pending.tick();
    assert(pending.decide(true, true, 0) == Delivery::FireNow);

    struct Input { int ticksLeft; bool down; };
    std::deque<Input> queued{{6, true}, {9, false}, {13, true}};
    shiftSequence(queued, -6); // orb would leave before the selected center tick
    assert(queued[0].ticksLeft == 0 && queued[1].ticksLeft == 3 && queued[2].ticksLeft == 7);
    assert(queued[0].down && !queued[1].down && queued[2].down);
    shiftSequence(queued, 1); // a moving orb is not in contact yet
    assert(queued[0].ticksLeft == 1 && queued[1].ticksLeft == 4 && queued[2].ticksLeft == 8);
    return 0;
}
