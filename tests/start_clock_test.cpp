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

// A confirmed row may buffer across many ticks. Announce it once and let
// the core distinguish its held zero from a running gapless start.
static void bufferedStart(const Config &config) {
    CoreQueueSink sink("BufferedStart", config, 1);
    sink.useSpeakerClock();
    sink.coreEvent("strm", 1, 0);
    sink.trackDescriptor({1, 8000, 48000, 0, 0});
    sink.trackBoundary(0, {8000, 24, 2, false}, false);
    std::vector<yeney::Frame> pcm(1000, {256, -256});
    assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
    sink.waitIdle();
    const auto playing = yeney::PlaybackState::Playing;
    yeney::AudibleStart first;
    sink.speakerPosition(1, 0, playing, false, true);
    assert(sink.takeAudibleStart(first));
    for (unsigned tick = 0; tick < 3; ++tick) {
        sink.speakerPosition(1, 32, playing, false, true);
        sink.positionClock(1, [] { return 4u; });
        assert(sink.holdElapsedZero() && sink.relativeElapsedMs(1, 0) == 0);
    }
    // The fitted clock can start while the next identity read is unanswered.
    sink.positionClock(1, [] { return 50u; });
    assert(sink.relativeElapsedMs(1, 0) == 50);
    sink.speakerPosition(1, 400, playing);
    assert(!sink.holdElapsedZero() && sink.relativeElapsedMs(1, 0) == 50);
    assert(!sink.takeAudibleStart(first));
}

int main() {
    std::string pattern = testTempRoot() + "/start-clock-XXXXXX";
    Config config;
    config.root = mkdtemp(pattern.data());
    startClock(config);
    bufferedStart(config);
}
