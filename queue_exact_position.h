// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_lms_cli.h"
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace bridge {
class QueueExactPosition {
    using Fields = std::map<std::string, std::string>;
    static constexpr int supportedVersion = 2;
    static constexpr bool acceptUntestedLms = true;
    static constexpr auto retryInterval = std::chrono::milliseconds(2);
    struct Seek {
        uint64_t request, occurrence = 0;
        int index;
        std::string id, url;
        unsigned timeoutMs;
        std::optional<uint32_t> reading, position;
        std::string reason = "no-connected-report";
        bool done = false;
    };

    const std::string mac;
    const std::function<void(const std::string &)> log;
    std::mutex mutex;
    std::condition_variable changed;
    std::thread worker;
    std::string host, lastStatus;
    bool stopping = false, probe = false, discovered = false, available = false;
    uint64_t connection = 0;
    std::optional<Seek> seek;
    std::atomic_bool cancelIo{false};

    static std::string field(const Fields &fields, const char *name) {
        const auto it = fields.find(name);
        return it == fields.end() ? std::string{} : it->second;
    }
    template <class T> static std::optional<T> integer(const std::string &value) {
        T result;
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, result);
        if (parsed.ec == std::errc{} && parsed.ptr == end)
            return result;
        return std::nullopt;
    }
    std::optional<Fields> query(const std::string &peer, unsigned timeoutMs) {
        std::string reply;
        if (!queue_audio::controlLms(peer, mac, "exactposition ?", 9090, &reply, timeoutMs,
                                     &cancelIo, false, true))
            return std::nullopt;
        Fields fields;
        std::istringstream input(reply);
        std::string token;
        input >> token >> token;
        while (input >> token) {
            token = queue_audio::decodeLms(token);
            const auto colon = token.find(':');
            if (colon != std::string::npos)
                fields.emplace(token.substr(0, colon), token.substr(colon + 1));
        }
        return fields;
    }
    bool status(const Fields &fields) {
        const auto version = field(fields, "version");
        const auto tested = field(fields, "tested");
        const bool compatible = integer<int>(version) == supportedVersion;
        const bool unsupported = field(fields, "state") == "unsupported";
        std::string text = !compatible ? "absent" : unsupported ? "unsupported" :
            tested == "0" && !acceptUntestedLms ? "untested-disabled" : "available";
        for (const auto *name : {"version", "plugin_version", "lms_version", "tested", "missing"}) {
            const auto value = field(fields, name);
            if (!value.empty())
                text += " " + std::string(name) + "=" + value;
        }
        if (text != lastStatus) {
            log("Exact Position " + text);
            lastStatus = std::move(text);
        }
        return compatible && (tested != "0" || acceptUntestedLms);
    }
    static void match(Seek &seek, const Fields &fields) {
        if (field(fields, "state") == "unsupported")
            seek.reason = "unsupported";
        else if (field(fields, "opened") != "1")
            seek.reason = "unopened";
        else if (integer<int>(field(fields, "index")) != seek.index ||
                 field(fields, "url") != seek.url ||
                 (!seek.id.empty() && field(fields, "track_id") != seek.id))
            seek.reason = "another-song";
        else if (fields.count("streaming_index") || fields.count("streaming_url") ||
                 fields.count("streaming_opened"))
            seek.reason = "streamed-ahead";
        else if (const auto reading = integer<uint32_t>(field(fields, "connected_jiffies_ms")); !reading)
            seek.reason = "no-connected-reading";
        else if (reading != seek.reading)
            seek.reason = "different-connected-reading";
        else {
            const auto value = field(fields, "start_s");
            char *end = nullptr;
            const double ms = std::strtod(value.c_str(), &end) * 1000;
            if (end != value.c_str() && !*end && std::isfinite(ms) &&
                ms >= 0 && ms <= std::numeric_limits<uint32_t>::max()) {
                seek.position = uint32_t(std::llround(ms));
                seek.done = true;
            } else
                seek.reason = "invalid-start";
        }
    }
    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopping) {
            changed.wait(lock, [&] {
                return stopping || probe || (available && seek && seek->reading && !seek->done);
            });
            if (stopping) break;
            const auto generation = connection;
            const auto peer = host;
            const bool discovering = std::exchange(probe, false);
            const auto occurrence = discovering ? 0 : seek->occurrence;
            const auto timeout = discovering ? 0 : seek->timeoutMs;
            if (!discovering && seek->reason == "no-connected-report") seek->reason = "no-answer";
            cancelIo = false;
            lock.unlock();
            auto answer = query(peer, timeout);
            lock.lock();
            if (stopping || generation != connection || cancelIo) continue;
            if (discovering) {
                available = status(answer.value_or(Fields{}));
                discovered = true;
                if (!available) seek.reset();
                continue;
            }
            if (!seek || occurrence != seek->occurrence) continue;
            if (answer) {
                if (status(*answer))
                    match(*seek, *answer);
                else
                    seek->reason = "invalid-format";
            } else
                seek->reason = "no-answer";
            if (!seek->done)
                changed.wait_for(lock, retryInterval);
        }
    }

public:
    QueueExactPosition(const std::string &address, std::function<void(const std::string &)> logger)
        : mac(address), log(std::move(logger)) {}
    ~QueueExactPosition() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = cancelIo = true;
        }
        changed.notify_one();
        if (worker.joinable()) worker.join();
    }
    void connected(const std::string &peer) {
        std::lock_guard<std::mutex> lock(mutex);
        ++connection;
        cancelIo = true;
        discovered = available = false;
        host = peer;
        seek.reset();
        probe = true;
        if (!worker.joinable()) worker = std::thread([this] { run(); });
        changed.notify_one();
    }
    void arm(uint64_t request, int index, const std::string &id, const std::string &url,
             unsigned timeoutMs) {
        std::lock_guard<std::mutex> lock(mutex);
        if (available || (connection && !discovered))
            seek = Seek{request, 0, index, id, url, timeoutMs, {}, {}};
    }
    void source(uint64_t request, uint64_t occurrence) {
        std::lock_guard<std::mutex> lock(mutex);
        if (seek && seek->request == request && !seek->occurrence)
            seek->occurrence = occurrence;
    }
    void streamConnected(uint64_t occurrence, uint32_t reading) {
        std::lock_guard<std::mutex> lock(mutex);
        if (seek && seek->occurrence == occurrence) {
            seek->reading = reading;
            changed.notify_one();
        }
    }
    void supersede() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!seek) return;
        seek.reset();
        if (discovered) cancelIo = true;
        changed.notify_one();
    }
    std::optional<uint32_t> take(uint64_t occurrence) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!seek || seek->occurrence != occurrence) return std::nullopt;
        if (!discovered) {
            seek.reset();
            return std::nullopt;
        }
        const auto position = seek->position;
        if (position)
            log("Exact Position seek occurrence=" + std::to_string(occurrence) +
                " start_ms=" + std::to_string(*position));
        else
            log("Exact Position seek fallback occurrence=" + std::to_string(occurrence) +
                " reason=" + seek->reason);
        seek.reset();
        cancelIo = true;
        changed.notify_one();
        return position;
    }
};
} // namespace bridge
