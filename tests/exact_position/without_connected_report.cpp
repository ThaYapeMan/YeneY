// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_exact_position.h"
#include <cassert>
#include <future>
#include <iostream>

int main(int argc, char **argv) {
    assert(argc == 2);
    std::promise<void> discovered;
    auto ready = discovered.get_future();
    const std::string fallback = "Exact Position seek fallback occurrence=1 reason=no-connected-report";
    unsigned fallbacks = 0;
    bridge::QueueExactPosition position(argv[1], [&](const std::string &line) {
        std::cout << line << std::endl;
        if (line.find("Exact Position available version=2 ") == 0)
            discovered.set_value();
        if (line == fallback)
            ++fallbacks;
    });
    position.connected("127.0.0.1");
    assert(ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    position.arm(1, 0, "41", "file:///test.flac", 250);
    position.source(1, 1);
    // A start without a core report cannot supply a matching offset.
    assert(!position.take(1));
    assert(fallbacks == 1);
}
