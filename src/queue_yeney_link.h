// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_lms_cli.h"
#include <functional>
#include <map>
#include <thread>

namespace bridge {
// Keep optional discovery off the SlimProto connection callback.
class QueueYeneYLink {
    using Fields = std::map<std::string, std::string>;
    const std::string mac;
    const std::function<void(const std::string &)> log;
    std::atomic_bool enabled{false};
    std::thread probe;

    // Split before decoding so escaped spaces stay inside one field.
    Fields request(const std::string &peer, const std::string &command) const {
        std::string reply;
        if (!queue_audio::controlLms(peer, mac, command, 9090, &reply, 400, nullptr, false, true))
            return {};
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

  public:
    QueueYeneYLink(const std::string &address, std::function<void(const std::string &)> logger)
        : mac(address), log(std::move(logger)) {}
    ~QueueYeneYLink() {
        if (probe.joinable()) probe.join();
    }
    bool available() const { return enabled.load(); }
    // Send only a speaker observation. A missing reply never triggers a retry.
    void moved(const std::string &peer, uint32_t ms) const {
        if (!enabled) return;
        const auto seconds = std::to_string(ms / 1000) + "." + std::to_string(1000 + ms % 1000).substr(1);
        auto reply = request(peer, "yeneylink pausedposition " + seconds);
        const auto result = reply["result"];
        log("yeneylink pausedposition " + seconds + " result=" + (result.empty() ? "unavailable" : result));
    }
    void connected(const std::string &peer) {
        // A reconnect may follow an LMS plugin installation or removal.
        if (probe.joinable()) probe.join();
        enabled = false;
        probe = std::thread([this, peer] {
            auto fields = request(peer, "yeneylink ?");
            const auto version = fields["plugin_version"];
            enabled = !version.empty() && fields["version"] == "1" && fields["paused_position"] == "1";
            log("yeneylink present=" + std::to_string(!version.empty()) +
                " version=" + (version.empty() ? "-" : version) +
                " tested=" + (fields["tested"] == "1" ? "1" : "0") +
                " paused_position=" + std::to_string(enabled.load()));
        });
    }
};
} // namespace bridge
