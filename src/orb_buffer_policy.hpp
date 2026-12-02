#pragma once

#include <algorithm>
#include <deque>
#include <vector>

// All distances are physics ticks; the caller scales settings with st().
namespace orb_buffer_policy {
    constexpr int DEFAULT_WINDOW = 64; // 16 frames at 60 fps (was 8 frames)

    // Motion is not the only proof of activation: custom/toggle orbs can record
    // their use without changing velocity or gravity at all.
    constexpr bool activated(bool motionChanged, bool recordedBefore, bool recordedAfter,
        bool usedStepBefore, bool usedStepAfter) {
        return motionChanged || (!recordedBefore && recordedAfter) || (!usedStepBefore && usedStepAfter);
    }

    // A mid-tick click may be the LAST current contact: waiting even until the
    // next delivery callback would already be too late. Preserve its verified
    // activation immediately instead of queuing an otherwise better route.
    constexpr bool preserveCurrentActivation(bool alreadyActivates, bool touching, bool staysThisStep, int remaining) {
        return alreadyActivates && touching && (!staysThisStep || remaining <= 0);
    }

    enum class Delivery { KeepTiming, WaitForContact, FireNow };

    template <typename Target>
    struct PendingActivation {
        Target* target = nullptr;
        int remaining = 0;
        bool seenContact = false;

        void clear() { target = nullptr; remaining = 0; seenContact = false; }
        void arm(Target* orb, int lastClickTick) {
            target = orb;
            remaining = std::max(0, lastClickTick);
            seenContact = false;
        }
        bool active() const { return target != nullptr; }

        Delivery decide(bool touching, bool staysNextStep, int scheduledIn) {
            if (!active()) {
                return Delivery::KeepTiming;
            }
            bool lostContact = seenContact && !touching;
            seenContact = seenContact || touching;
            // A nominal safe route must never push the click past real contact.
            if (remaining <= 0 || lostContact || (touching && (scheduledIn <= 0 || !staysNextStep))) {
                return Delivery::FireNow;
            }
            // A moving orb / timing mismatch can arrive a tick later than predicted.
            // Wait for actual contact, bounded by the original contact deadline.
            if (!touching && scheduledIn <= 0) {
                return Delivery::WaitForContact;
            }
            return Delivery::KeepTiming;
        }
        void tick() { remaining = std::max(0, remaining - 1); }
        bool operator==(PendingActivation const&) const = default;
    };

    // Move the whole pending sequence equally: preserve tap/hold lengths and
    // follow-up ordering when the orb's last real contact forces an earlier click.
    template <typename Queue>
    void shiftSequence(Queue& queue, int delta) {
        for (auto& input : queue) {
            input.ticksLeft += delta;
        }
    }

    inline int alignmentReach(int window, int stage, bool ship, bool lowLatency, int latencyCap) {
        int reach = ship ? window : std::max(window, stage);
        return std::max(0, lowLatency ? std::min(reach, latencyCap) : reach);
    }

    struct ClickRange {
        int first = -1;
        int last = -1;

        constexpr bool empty() const { return first < 1 || last < first; }
        constexpr bool contains(int tick) const { return !empty() && tick >= first && tick <= last; }
        constexpr int center() const { return empty() ? 0 : first + (last - first) / 2; }
    };

    // Contact is measured after a ghost update, but the press fires before it. The
    // last observed contact tick is usable; lastTouch + 1 is the fragile exit edge.
    // Only the FIRST target orb's contact span belongs here, not a later orb's.
    inline ClickRange clickRange(int touch, int lastTouch, int reach) {
        if (touch < 0 || lastTouch < touch || reach <= 0 || touch > reach) {
            return {};
        }
        return { std::max(1, touch - 1), std::min(reach, lastTouch) };
    }

    // Sample across the pass before filling in every tick. A sequential scan could
    // spend its entire budget on the entry edge and never try a late frame-perfect
    // window. A learned tick is a hint, not an unchecked early return. Returning
    // false from visit stops the scan (e.g. the click budget has been exhausted).
    template <typename Visit>
    void scanDelays(ClickRange range, int learned, Visit visit) {
        if (range.empty()) {
            return;
        }
        bool hasLearned = range.contains(learned);
        if (hasLearned && !visit(learned)) {
            return;
        }
        if ((!hasLearned || learned != range.first) && !visit(range.first)) {
            return;
        }
        std::deque<ClickRange> gaps { range };
        while (!gaps.empty()) {
            auto gap = gaps.front();
            gaps.pop_front();
            int middle = gap.center();
            if (gap.first < middle) {
                gaps.push_back({ gap.first, middle - 1 });
            }
            if (middle < gap.last) {
                gaps.push_back({ middle + 1, gap.last });
            }
            if (middle != range.first && (!hasLearned || middle != learned) && !visit(middle)) {
                return;
            }
        }
    }

    // Search order is deliberately nonsequential. Only adjacent, actually tested
    // safe ticks form a window: an untested gap must never be called safe. On equal
    // widths prefer the center of the contact span (if supplied), then the earlier
    // window. This avoids choosing the entry edge when only sparse samples fit.
    inline ClickRange widestSafeWindow(std::vector<int> ticks, int preferredTick = 0) {
        std::sort(ticks.begin(), ticks.end());
        ticks.erase(std::unique(ticks.begin(), ticks.end()), ticks.end());
        ClickRange best, run;
        auto distance = [preferredTick](int tick) {
            return tick >= preferredTick ? tick - preferredTick : preferredTick - tick;
        };
        for (int tick : ticks) {
            if (tick < 1) {
                continue;
            }
            if (run.empty() || tick != run.last + 1) {
                run = { tick, tick };
            }
            else {
                run.last = tick;
            }
            if (best.empty() || run.last - run.first > best.last - best.first ||
                (preferredTick > 0 && run.last - run.first == best.last - best.first &&
                    distance(run.center()) < distance(best.center()))) {
                best = run;
            }
        }
        return best;
    }
}
