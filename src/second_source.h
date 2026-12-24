// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace queue_audio {
// Only the first download supplies STREAMINFO. A time request may omit it.
struct SecondSource {
    std::string host, track;
    unsigned port = 9000;
    std::vector<uint8_t> header;
    bool joined = false;
    std::atomic<bool> fixed{false}; // Set when the playing wire format is chosen.
    std::atomic<unsigned> live{0};

    unsigned rate() const {
        return (unsigned(header[18]) << 12) | (header[19] << 4) | (header[20] >> 4);
    }
    uint64_t samples() const {
        uint64_t count = header[21] & 15;
        for (unsigned i = 22; i < 26; ++i) count = count * 256 + header[i];
        return count;
    }
};
}
