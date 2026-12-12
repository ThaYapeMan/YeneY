// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "navigation_shadow.h"
#include "upnp/soap.h"
#include <atomic>
#include <cstdio>
#include <string_view>

namespace bridge {
// Only the room worker touches the record. Each stream producer is serialized
// already (core dispatch or transportMutex). Neither wakes the worker.
class StreamNotices {
    std::array<char, 64> pending{};
    std::atomic<unsigned> head{0}, tail{0};
public:
    void put(char c) noexcept {
        const unsigned end = tail.load();
        if (end - head == pending.size()) return;
        pending[end % pending.size()] = c;
        tail = end + 1;
    }
    char take() noexcept {
        const unsigned start = head.load();
        if (start == tail) return 0;
        const char c = pending[start % pending.size()];
        head = start + 1;
        return c;
    }
};

class RoomNavigationShadow {
    using S = NavigationShadow;
    using Event = S::Event;
    S record;
    void (*log)(const std::string &);
    int64_t (*now)();
    S::Result handling{};
    Event seen{};
    std::string sent, lastUri;
    S::Move transport = S::Stop;
    int previousStart = -1, follower = -1, parent = -1;
    uint64_t followerCause = 0;
    bool flushed = true, released = false, dirty = false, seeking = false;
    int64_t seekSecond = 0;

    static std::string describe(Event e) {
        static constexpr const char *names[][5] = {
            {"speaker.seekTrack", "speaker.seekTime", "speaker.play", "speaker.pause", "speaker.stop"},
            {"lms.playlist-index", "lms.time", "lms.pause-0", "lms.pause-1", "lms.stop"}};
        return names[e.side][e.move] + (e.move <= S::Time ? "(" + std::to_string(e.value) + ")" : std::string{});
    }

    void finish() noexcept try {
        if (!handling.cause) return;
        const auto verdict = handling.verdict;
        handling = {};
        const bool quiet = sent.empty();
        if ((quiet && (verdict == S::NewsSpeaker || verdict == S::NewsLms)) ||
            (!quiet && (verdict == S::Echo || verdict == S::Natural))) {
            ++record.counts.differ;
            static constexpr const char *names[] = {"echo", "natural", "news-speaker", "news-lms"};
            log(std::string("shadow differ kind=") + (quiet ? "old-silent" : "old-acted") +
                " verdict=" + names[verdict] + " seen=" + describe(seen) + " sent=" + (quiet ? "none" : sent));
        }
        sent.clear();
    } catch (...) {}

    void report(Event event, uint64_t natural = 0) noexcept try {
        finish();
        dirty = true;
        seen = event;
        handling = record.report(event, now(), natural);
        if (handling.verdict == S::Multiple || handling.verdict == S::Late)
            log(std::string("shadow unclear kind=") + (handling.verdict == S::Multiple ? "multiple" : "late") +
                " side=" + (event.side == S::Speaker ? "speaker" : "lms") + " seen=" + describe(event));
    } catch (...) {}

    void send(Event command) noexcept try {
        dirty = true;
        const auto origin = handling.cause ? handling.cause : record.cause();
        const auto other = record.send(command, command, origin, now());
        if (handling.cause) sent += (sent.empty() ? "" : ",") + describe(command);
        if (other.number)
            log("shadow overlap cause=" + std::to_string(origin) + " sent=" + describe(command) +
                " open_cause=" + std::to_string(other.cause) + " open=" + describe(other.command));
    } catch (...) {}

    void totals() noexcept try {
        const auto &c = record.counts;
        std::string times;
        for (auto count : c.elapsed) times += (times.empty() ? "" : ",") + std::to_string(count);
        log("shadow totals reports=" + std::to_string(c.reports) + " echo=" + std::to_string(c.echo) +
            " natural=" + std::to_string(c.natural) + " news=" + std::to_string(c.news) +
            " overlap=" + std::to_string(c.overlap) + " unclear=" + std::to_string(c.unclear) +
            " differ=" + std::to_string(c.differ) + " done_ms=" + times);
    } catch (...) {}

public:
    StreamNotices streamControls, streamWrites;
    RoomNavigationShadow(void (*output)(const std::string &), int64_t (*clock)()) : log(output), now(clock) {}

    void streamControl(char command, bool relay) noexcept {
        if (!relay && (command == 'p' || command == 'u')) streamControls.put(command);
    }

    void control(char c) noexcept {
        if (c == 'q' || c == 'Q' || c == 'F' || c == 'H') {
            flushed = true;
            followerCause = 0;
        }
        if (c == 'p' || c == 'u' || c == 'C')
            report({S::LMS, c == 'p' ? S::Pause : S::Play});
        if (c == 'Q' || c == 'Z') {
            report({S::LMS, S::Stop});
            if (c == 'Q') release();
        }
    }

    void start(int index, unsigned offsetMs) noexcept {
        const bool follows = !flushed && previousStart >= 0 && index >= 0 && previousStart != index;
        if (offsetMs || (flushed && recordExpectsTime()))
            report({S::LMS, S::Time, offsetMs / 1000});
        else
            report({S::LMS, S::Track, index});
        parent = previousStart;
        follower = index;
        followerCause = follows ? handling.cause : 0;
        previousStart = index;
        flushed = false;
    }

    bool recordExpectsTime() const noexcept {
        for (unsigned i = 0; i < record.size(); ++i) {
            const auto &e = record.at(i);
            if (e.expected.side == S::LMS && e.expected.move == S::Time && e.state == S::Open) return true;
        }
        return false;
    }

    void lms(std::string_view command) noexcept {
        send({S::LMS, command == "stop" ? S::Stop : command == "pause 1" ? S::Pause : S::Play});
    }
    void index(unsigned n) noexcept { send({S::LMS, S::Track, n}); }
    void time(unsigned seconds) noexcept { send({S::LMS, S::Time, seconds}); }
    void stop() noexcept { send({S::Speaker, S::Stop}); }

    void action(const std::string &name, const upnp::SoapArguments &args) noexcept {
        if (name == "Stop") stop();
        if (name == "Pause") send({S::Speaker, S::Pause});
        if (name == "Play") send({S::Speaker, S::Play});
        if (name != "Seek") return;
        const auto target = args.back().second.c_str();
        unsigned h, m, s;
        if (std::sscanf(target, "%u:%u:%u", &h, &m, &s) == 3) {
            seeking = true;
            seekSecond = h * 3600 + m * 60 + s;
            send({S::Speaker, S::Time, seekSecond});
        } else if (std::sscanf(target, "%u", &s) == 1) send({S::Speaker, S::Track, s});
    }

    void position(uint64_t seconds, bool valid) noexcept {
        if (valid && seeking && int64_t(seconds) == seekSecond) {
            seeking = false;
            report({S::Speaker, S::Time, seekSecond});
        }
    }

    void row(const std::string &uri, unsigned ordinal, int from = -1, int to = -1) noexcept try {
        if (!ordinal || uri == lastUri) return;
        lastUri = uri;
        report({S::Speaker, S::Track, ordinal}, from == parent && to == follower ? followerCause : 0);
        followerCause = 0;
    } catch (...) {}

    void state(std::string_view value) noexcept {
        auto move = value == "PLAYING" ? S::Play : value == "STOPPED" ? S::Stop : S::Pause;
        if (move == transport) return;
        transport = move;
        report({S::Speaker, move});
    }

    void drain() noexcept {
        while (auto c = streamControls.take()) control(c);
        while (auto c = streamWrites.take())
            send({S::Speaker, c == 'p' ? S::Pause : c == 'q' ? S::Stop : S::Play});
    }

    void release() noexcept {
        released = true;
        transport = S::Stop;
        lastUri.clear();
        seeking = false;
        followerCause = 0;
    }

    void closeIfStopped(bool stopped) noexcept { if (stopped) endTurn(true); }

    void endTurn(bool closing = false) noexcept {
        if (closing) drain();
        // Source admission can finish in a later worker turn. Keep a start
        // until its first writes, the next report or release.
        if (!closing && !released && handling.cause && seen.side == S::LMS &&
            (seen.move == S::Track || seen.move == S::Time) && sent.empty()) return;
        finish();
        if ((released || closing) && dirty) {
            totals();
            dirty = false;
        }
        released = false;
    }
};
} // namespace bridge
