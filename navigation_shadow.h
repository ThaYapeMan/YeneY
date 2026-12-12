// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace bridge {
// A worker-owned record. All times are monotonic milliseconds supplied by the caller.
class NavigationShadow {
public:
    enum Side { Speaker, LMS };
    enum Move { Track, Time, Play, Pause, Stop };
    enum State { Open, Done, Overtaken, Unknown };
    enum Verdict { Echo, Natural, NewsSpeaker, NewsLms, Multiple, Late };
    struct Event {
        Side side;
        Move move;
        int64_t value = 0;
        bool operator==(Event b) const {
            return side == b.side && move == b.move && value == b.value;
        }
    };
    struct Entry {
        uint64_t number, cause;
        Event command, expected;
        int64_t opened;
        State state;
    };
    struct Result {
        Verdict verdict;
        uint64_t cause;
    };
    struct Counts {
        uint64_t reports = 0, echo = 0, natural = 0, news = 0, overlap = 0, unclear = 0, differ = 0;
        std::array<unsigned, 9> elapsed{};
    } counts;
    static constexpr int limit = 5000;
    static constexpr int bins[] = {10, 25, 50, 100, 250, 500, 1000, 2000};

    const Entry &at(unsigned i) const noexcept { return entries[i]; }
    unsigned size() const noexcept { return used; }
    uint64_t cause() noexcept { return ++lastCause; }

    void expire(int64_t now) noexcept {
        for (unsigned i = 0; i < used; ++i)
            if (entries[i].state == Open && now - entries[i].opened >= limit)
                entries[i].state = Unknown;
    }

    // Count each opening once, naming the oldest other cause.
    Entry send(Event command, Event expected, uint64_t origin, int64_t now) noexcept {
        expire(now);
        Entry other{};
        unsigned drop = used;
        for (unsigned i = 0; i < used; ++i) {
            const auto &e = entries[i];
            if (e.state != Open && drop == used) drop = i;
            if (e.state == Open && e.cause != origin && !other.number) other = e;
        }
        if (other.number) ++counts.overlap;
        if (used == entries.size()) {
            if (drop == used) drop = 0; // All open: retain the newest 64.
            std::move(entries.begin() + drop + 1, entries.end(), entries.begin() + drop);
            --used;
        }
        entries[used++] = {++sequence, origin, command, expected, now, Open};
        return other;
    }

    Result report(Event seen, int64_t now, uint64_t followerCause = 0) noexcept {
        expire(now);
        ++counts.reports;
        Entry *match = nullptr;
        bool late = false;
        for (unsigned i = 0; i < used; ++i) {
            auto &e = entries[i];
            if (!(e.expected == seen)) continue;
            if (e.state == Overtaken || e.state == Unknown) late = true;
            if (e.state != Open) continue;
            if (match) return unclear(Multiple);
            match = &e;
        }
        if (match) {
            match->state = Done;
            ++counts.echo;
            ++counts.elapsed[std::upper_bound(std::begin(bins), std::end(bins), now - match->opened) - bins];
            return {Echo, match->cause};
        }
        if (late) return unclear(Late);
        if (followerCause && seen.side == Speaker && seen.move == Track) {
            ++counts.natural;
            return {Natural, followerCause};
        }
        for (unsigned i = 0; i < used; ++i)
            if (entries[i].state == Open && entries[i].expected.side == seen.side)
                entries[i].state = Overtaken;
        ++counts.news;
        return {seen.side == Speaker ? NewsSpeaker : NewsLms, cause()};
    }

private:
    Result unclear(Verdict verdict) noexcept {
        ++counts.unclear;
        return {verdict, cause()};
    }
    std::array<Entry, 64> entries{};
    unsigned used = 0;
    uint64_t lastCause = 0, sequence = 0;
};
} // namespace bridge
