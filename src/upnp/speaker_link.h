// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <future>
#include <string>

namespace upnp {
// A radio may be active even when the network connection is wired.
struct SpeakerLink {
    std::string type, description;
    unsigned mhz = 0, channel = 0;
    std::string band() const;
    std::string display() const;
    std::string diagnostic() const;
};

std::future<SpeakerLink> readSpeakerLink(std::string location);
std::future<void> logSpeakerLink(std::string location);
}
