// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"

// Give the actual LMS timer a turn while the fitted callback is absent.
#define speakerPosition(...) speakerPosition(__VA_ARGS__); \
    if (clock.precise && update.elapsedMs >= 1785 && update.elapsedMs < 2300) { \
        static bool sampled = false; \
        if (!std::exchange(sampled, true)) { \
            requestStatus(); \
            std::this_thread::sleep_for(std::chrono::milliseconds(25)); \
        } \
    }
#include "../src/queue_speaker.cpp"
