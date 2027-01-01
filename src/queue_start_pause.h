// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_lms_cli.h"

namespace bridge {
// SlimProto omits pauses during buffering. Read public controller events on
// the room worker so a blocked Play reply cannot lose the listener's choice.
class RoomEvents {
    int fd = -1;
    bool subscribed = false;
    std::string input;
    std::chrono::steady_clock::time_point retry{};

    // Keep an unavailable CLI off the speaker clock and reconnect after LMS restarts.
    bool connectTo(const std::string &host) {
        const auto now = std::chrono::steady_clock::now();
        if (now < retry) return false;
        retry = now + std::chrono::seconds(1);
        addrinfo hints{}, *address = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), "9090", &hints, &address)) return false;
        fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd >= 0) connect(fd, address->ai_addr, address->ai_addrlen);
        freeaddrinfo(address);
        return fd >= 0;
    }

    // Drop partial lines from the old session.
    void disconnect() {
        close(fd);
        fd = -1;
        subscribed = false;
        input.clear();
    }

public:
    ~RoomEvents() { if (fd >= 0) close(fd); }

    // Filter the player before interpreting an event. Never log its arguments.
    template<class Receive>
    void read(const std::string &host, const std::string &mac, Receive receive) {
        if (fd < 0 && !connectTo(host)) return;
        if (!subscribed) {
            pollfd ready{fd, POLLOUT, 0};
            if (poll(&ready, 1, 0) <= 0) return;
            if (send(fd, "listen 1\n", 9, MSG_NOSIGNAL) != 9) return disconnect();
            subscribed = true;
        }
        char bytes[8192];
        for (;;) {
            auto n = recv(fd, bytes, sizeof(bytes), 0);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (n <= 0) return disconnect();
            input.append(bytes, n);
            size_t end;
            while ((end = input.find('\n')) != std::string::npos) {
                auto line = queue_audio::decodeLms(input.substr(0, end));
                line.erase(line.find_last_not_of(" \r") + 1);
                input.erase(0, end + 1);
                if (line.rfind(mac + " ", 0) == 0) receive(line.substr(mac.size() + 1));
            }
        }
    }
};

// The first speaker observation ends admission. A second newsong for the
// same start can still undo a pause accepted during LMS's automatic start.
struct StartPause {
    bool opening = false, requested = false, reported = false, sent = false;

    bool resumePending = false, resume = false;

    // SlimProto and CLI notifications travel on separate sockets in either order.
    void event(const std::string &line) {
        if (line.rfind("playlist jump", 0) == 0) {
            *this = {};
            opening = true;
        } else if (line == "pause 1" && opening) {
            requested = true;
        } else if (line.rfind("playlist newsong ", 0) == 0) {
            reported = true;
        } else if (line == "play" || line == "pause 0" || line == "playlist pause 0") {
            const bool play = resumePending || resume;
            *this = {};
            resume = play;
        } else if (line == "stop" || line == "playlist stop" || line.rfind("playlist index ", 0) == 0) {
            *this = {};
        }
    }
};
} // namespace bridge
