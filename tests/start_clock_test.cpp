// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core_queue_sink.h"
#include "test_temp.h"
#include <cassert>
#include <cstdio>

using namespace queue_audio;

// Simulate the timer running after speakerPosition but before positionClock.
// The playing row has no seek offset, even with a nonzero first observation.
static void startClock(const Config &config) {
    CoreQueueSink sink("StartClock", config, 1);
    sink.useSpeakerClock();
    sink.coreEvent("strm", 1, 0);
    sink.trackDescriptor({1, 8000, 48000, 0, 0});
    sink.trackBoundary(0, {8000, 24, 2, false}, false);
    std::vector<yeney::Frame> pcm(1000, {256, -256});
    assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
    sink.waitIdle();
    const auto playing = yeney::PlaybackState::Playing;
    sink.speakerPosition(1, 418 * 8, playing);
    yeney::AudibleStart first;
    assert(sink.takeAudibleStart(first));
    const auto origin = sink.audibleElapsedMs(1).value();
    assert(origin == 418);
    sink.positionClock(1, [] { return 1718u; });
    const auto before = sink.relativeElapsedMs(1, origin).value();
    sink.speakerPosition(1, 1785 * 8, playing);
    const auto during = sink.relativeElapsedMs(1, origin).value();
    sink.positionClock(1, [] { return 1785u; });
    const auto after = sink.relativeElapsedMs(1, origin).value();
    fprintf(stderr, "origin=%u before=%u during=%u after=%u\n", origin, before, during, after);
    assert(before == 1718 && during == 1785 && after == 1785);
    // A real rewind must remain visible and cannot trigger a duplicate start.
    sink.speakerPosition(1, 700 * 8, playing);
    assert(sink.relativeElapsedMs(1, origin) == 700);
    assert(!sink.takeAudibleStart(first));
    sink.positionClock(0, {});
    assert(sink.relativeElapsedMs(1, origin) == 282);
}

int main() {
    std::string pattern = testTempRoot() + "/start-clock-XXXXXX";
    Config config;
    config.root = mkdtemp(pattern.data());
    startClock(config);
}
