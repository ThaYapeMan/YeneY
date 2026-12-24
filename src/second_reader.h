// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_item_store.h"
#include <functional>

namespace queue_audio {
// Lives on the HTTP worker. Destruction joins the core decoder.
class SecondReader {
    struct Input;
    std::unique_ptr<Input> input;
    const Descriptor &row;
    const uint64_t first;
    const std::chrono::steady_clock::time_point began;
    std::function<bool()> active;
    unsigned lead = 0, asks = 0, concurrent;
    long long firstByte = -1, firstSent = -1;
    uint64_t sentBlocks = 0;
    void convert(yeney::Frame *, size_t);
    long long elapsed() const;
public:
    const char *ending = "closed";
    SecondReader(const Descriptor &, uint64_t, std::chrono::steady_clock::time_point,
                 std::function<bool()>);
    ~SecondReader();
    bool alive() const { return active(); }
    bool start(uint64_t samples);
    void read(char *pcm, size_t frames);
    // Resume the parked writer at an arbitrary output sample.
    void complete(Item &item);
    void sent(uint64_t block);
};
}
