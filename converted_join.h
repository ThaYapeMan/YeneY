// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>

namespace bridge {

struct ConvertedJoinSetting {
    bool exact = false;
    const char *source = "default";
    bool invalid = false;

    const char *name() const { return exact ? "exact" : "separate"; }
};

inline ConvertedJoinSetting convertedJoinSetting(const std::string &room) {
    const auto parse = [](const std::string &value, const char *source) -> ConvertedJoinSetting {
        return {value == "exact", source, value != "exact" && value != "separate"};
    };
    constexpr auto key = "YENEY_CONVERTED_JOIN";
    if (const auto *value = std::getenv(key)) return parse(value, "environment");

    const auto trim = [](const std::string &value) {
        const auto first = value.find_first_not_of(" \t\r");
        return first == std::string::npos ? std::string{} :
            value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
    };
    const auto *config = std::getenv("YENEY_CONFIG");
    std::ifstream input(config ? config : "/etc/yeney/config");
    const auto roomKey = "room." + room + "." + key;
    std::optional<std::string> global, local;
    std::string line;
    while (std::getline(input, line)) {
        const auto delimiter = line.find('=');
        if (delimiter == std::string::npos) continue;
        const auto name = trim(line.substr(0, delimiter));
        if (name == roomKey) local = trim(line.substr(delimiter + 1));
        if (name == key) global = trim(line.substr(delimiter + 1));
    }
    if (local) return parse(*local, "room-config");
    if (global) return parse(*global, "global-config");
    return {};
}

} // namespace bridge
