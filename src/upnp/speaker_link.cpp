// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "speaker_link.h"
#include "http.h"
#include "xml.h"
#include <charconv>
#include <cstdio>
#include <sstream>

namespace upnp {
namespace {
// These pages are optional and undocumented. A failed lookup has no room error path.
XmlNode page(HttpUrl url, const char *path) {
    url.path = path;
    auto reply = httpGet(url, 2000);
    XmlNode root;
    if (reply.status != 200 || !reply.error.empty() || !parseXml(reply.body, root) ||
        root.name != "ZPSupportInfo") return {};
    return root;
}

// Reject unrelated numbers in a changed status format.
unsigned number(const std::string &line, const std::string &prefix) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos || line.compare(first, prefix.size(), prefix)) return 0;
    const auto start = line.find_first_not_of(" \t", first + prefix.size());
    if (start == std::string::npos) return 0;
    unsigned value = 0;
    const auto end = line.data() + line.find_last_not_of(" \t\r") + 1;
    auto parsed = std::from_chars(line.data()+start, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end ? value : 0;
}

// Home channel describes a different radio setting on some speakers.
void operatingChannel(const XmlNode &radio, SpeakerLink &link) {
    std::istringstream input(radio.value("File"));
    std::string line;
    while (std::getline(input, line)) {
        if (line.find("Operating on channel") == std::string::npos) continue;
        link.mhz = number(line, "Operating on channel ");
        if (std::getline(input, line)) link.channel = number(line, "IEEE channel:");
        return;
    }
}

// Read both endpoints concurrently so a silent device costs one deadline.
SpeakerLink lookup(const std::string &location) {
    HttpUrl url;
    if (!parseHttpUrl(location, url)) return {};
    auto radio = std::async(std::launch::async, page, url, "/status/proc/ath_rincon/status");
    auto wireless = page(url, "/status/wireless");
    auto parent = wireless.child("Wireless");
    auto info = parent ? parent->child("WirelessInfo") : nullptr;
    if (!info) return {};
    SpeakerLink link;
    link.type = info->value("ConnectionType");
    if (link.type.empty() || link.type.find_first_not_of("0123456789") != std::string::npos) return {};
    link.description = info->value("ConnectionTypeString");
    for (auto &ch : link.description)
        if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = ' ';
    operatingChannel(radio.get(), link);
    return link;
}
}

// Leave an unfamiliar frequency visible without assigning a band.
std::string SpeakerLink::band() const {
    if (!mhz) return {};
    if (mhz < 3000) return "2.4 GHz";
    if (mhz >= 5925) return "6 GHz";
    if (mhz >= 5000) return "5 GHz";
    return std::to_string(mhz);
}

std::string SpeakerLink::display() const {
    if (type == "1") return "cable";
    const auto label = type == "5" ? "WiFi" : description;
    if (label.empty()) return "-";
    if (!mhz || !channel) return type == "5" ? "-" : label;
    return label + " " + band() + " ch " + std::to_string(channel);
}

// Preserve an unknown type's own description without interpreting it as WiFi.
std::string SpeakerLink::diagnostic() const {
    if (type == "1") return "type=cable";
    std::string result = type == "5" ? "type=wifi" : "type=unknown";
    if (type != "5" && !description.empty()) result += " description=" + description;
    if (mhz && channel) {
        auto name = band();
        auto space = name.find(' ');
        if (space != std::string::npos) name.erase(space, 1);
        result += " band=" + name + " channel=" + std::to_string(channel) + " mhz=" + std::to_string(mhz);
    }
    return result;
}

// Start all rooms before waiting for any single listing result.
std::future<SpeakerLink> readSpeakerLink(std::string location) {
    return std::async(std::launch::async, lookup, std::move(location));
}

// The future lives through playback. Only shutdown joins this diagnostic.
std::future<void> logSpeakerLink(std::string location) {
    try {
        return std::async(std::launch::async, [location] {
            try {
                std::printf("yeney: speaker link %s\n", lookup(location).diagnostic().c_str());
            } catch (...) {
                std::puts("yeney: speaker link type=unknown");
            }
        });
    } catch (...) {
        std::puts("yeney: speaker link type=unknown");
        return {};
    }
}
}
