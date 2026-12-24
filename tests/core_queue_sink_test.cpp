#include "test_temp.h"
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core_queue_sink.h"
#include "queue_report.h"
#include <algorithm>
#include <cassert>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
using namespace queue_audio;
// Feed the same short prefix at the storage boundary for each non-FLAC
// decoder. A known landing alone never authorizes a file restart.
static void shortPrefix(const Config &config, const std::string &extension, char codec) {
    CoreQueueSink sink("Prefix", config, 1);
    sink.windowRetention(2, 3);
    std::vector<yeney::Frame> pcm(100);
    for (unsigned id : {1u, 2u}) {
        sink.sourceIdentity(id, 1, "file://fixture." + extension, id == 1 ? 0 : 500);
        sink.coreEvent("strm", id, 0);
        sink.trackDescriptor({id, 8000, id == 1 ? 8000u : 4000u, 0, 0, 0, codec});
        sink.contentPosition(id == 1 ? 0 : 4000, true);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.waitIdle();
        if (id == 1) {
            sink.retainInterruptedOnNextFlush();
            sink.flush();
        }
    }
    const auto rows = sink.snapshot();
    assert(!rows[1].pairedFrom && rows[0].item != rows[1].item);
    assert(rows[1].seekReason == "prefix-unavailable");
    assert(rows[1].item->producedFrames() == pcm.size());
    std::cout << "PASS short prefix replaced " << extension << std::endl;
}
// A native writer seals at the header count with no LMS boundary.
static void nativeEnd(const Config &config) {
    CoreQueueSink sink("NativeEnd", config, 1);
    auto source = std::make_shared<SecondSource>();
    source->header.resize(42);
    source->header[25] = 100;
    source->fixed = true;
    sink.coreEvent("strm", 1, 0);
    sink.nativeFlac(1, source);
    sink.trackDescriptor({1, 48000, 100, 0, 0});
    sink.contentPosition(0, true);
    sink.trackBoundary(0, {48000, 24, 2, false}, false);
    std::vector<yeney::Frame> pcm(100);
    assert(sink.write(pcm.data(), 99, false) == 99);
    sink.waitIdle();
    assert(!sink.queueItemSealed(1));
    assert(sink.write(pcm.data()+99, 1, false) == 1);
    sink.waitIdle();
    assert(sink.queueItemSealed(1));
    std::cout << "PASS native file sealed before stream boundary" << std::endl;
}
// An LMS transcode of an AIFF suffix starts a new FLAC timeline. While
// the original item is unfinished its length check must still reject it.
static void unfinishedSeek(const Config &config) {
    CoreQueueSink sink("Unfinished", config, 1);
    sink.windowRetention(2, 3);
    std::vector<yeney::Frame> pcm(6000);
    for (unsigned id : {1u, 2u}) {
        sink.sourceIdentity(id, 1, "file://fixture.aiff", id == 1 ? 0 : 500);
        sink.coreEvent("strm", id, 0);
        sink.trackDescriptor({id, 8000, id == 1 ? 8000u : 4000u, 0, 0, 0, 'f'});
        sink.contentPosition(0, true);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.waitIdle();
        if (id == 1) {
            assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
            sink.waitIdle();
            sink.audibleFrom(1, 0);
            sink.retainInterruptedOnNextFlush();
            sink.flush();
        }
    }
    const auto rows = sink.snapshot();
    assert(!rows[0].item->finished() && !rows[1].pairedFrom && rows[0].item != rows[1].item);
    assert(std::string(rows[1].pairingRejections.at(1)) == "source-frames");
    puts("PASS unfinished AIFF rejects suffix despite a stored seek point");
}

int main(int argc, char **argv) {
    std::string pattern = testTempRoot()+"/yeney-queue-sink-XXXXXX";
    auto root = mkdtemp(pattern.data());
    assert(root);
    Config c;
    c.root = root;
    if (argc == 2 && std::string(argv[1]) == "--unfinished-seek") {
        unfinishedSeek(c);
        shortPrefix(c, "mp3", 'm');
        shortPrefix(c, "m4a", 'f');
        return 0;
    }
    shortPrefix(c, "mp3", 'm');
    shortPrefix(c, "aac", 'a');
    shortPrefix(c, "aiff", 'p');
    nativeEnd(c);
    c.ramBytes = 6 * 64;
    {
        CoreQueueSink sink("Test", c, 1);
        assert(sink.maxSampleRate() == (audioMode() == AudioMode::Legacy ? 44100u : 48000u));
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        std::vector<yeney::Frame> pcm(1000, {123 * 65536, -456 * 65536});
        assert(sink.write(pcm.data(), 400, false) == 400);
        sink.waitIdle();
        sink.coreEvent("decode-complete", 1, 1000);
        sink.coreEvent("STMd", 1, 1000);
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 48000, 1000, 0, 0});
        sink.waitIdle();
        auto rows = sink.snapshot();
        assert(rows[0].publication == "progressive" && rows[0].promised == 1000);
        auto reader = rows[0].item->reader(44 + 900 * 6);
        auto waiting = std::async(std::launch::async, [reader]() mutable {
            char b[6];
            return reader.read(b, 6);
        });
        assert(sink.write(pcm.data() + 400, 600, false) == 600);
        sink.resolvedItemBoundary({1, 2, 1000, 0, "different-rates"});
        sink.trackBoundary(1000, {48000, 24, 2, false}, true);
        assert(sink.write(pcm.data(), 1000, false) == 1000);
        sink.resolvedItemBoundary({2, 0, 2000, 0, "end-of-input"});
        sink.waitIdle();
        assert(waiting.get() == 6);
        rows = sink.snapshot();
        assert(rows[1].publication == "progressive");
        yeney::AudibleStart a;
        assert(!sink.takeAudibleStart(a));
        sink.audibleFrom(1, 0);
        assert(!sink.takeAudibleStart(a));
        sink.advanceAudible(1);
        assert(sink.takeAudibleStart(a) && a.occurrence == 1);
        sink.advanceAudible(1000);
        sink.audibleFrom(2, 1000);
        sink.advanceAudible(1001);
        assert(sink.takeAudibleStart(a) && a.occurrence == 2);
        std::cout << "PASS queue sink: worker store, progressive commitment, "
                     "immediate exact commitment, independent future reader and "
                     "explicit audible signals\n";
    }
    {
        CoreQueueSink sink("Tail", c, 1);
        std::vector<yeney::Frame> pcm(1000, {256, -256});
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data(), 100, false);
        sink.waitIdle();
        // Real successor commits all 1000 frames to overlap: promised old count
        // zero.
        sink.trackDescriptor({2, 8000, 1000, 1, 1, 8000});
        sink.waitIdle();
        // Too late to promise zero after 100 produced: sealed, never trim.
        assert(sink.snapshot()[0].publication == "progressive");
        assert(sink.snapshot()[0].promised == 1000);
        sink.write(pcm.data(), 900, false);
        sink.resolvedItemBoundary({1, 2, 1000, 0, "insufficient-incoming-pcm"});
        sink.waitIdle();
        std::cout << "PASS queue sink: disproved impossible commitment remains "
                     "immutable without lost PCM\n";
    }
    {
        CoreQueueSink sink("Continuation", c, 1);
        std::vector<yeney::Frame> pcm(1000, {256, -256});
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 1, 1, 300});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data(), 100, false);
        sink.waitIdle();
        sink.trackDescriptor({2, 8000, 300, 0, 0});
        sink.waitIdle();
        assert(sink.snapshot()[0].promised == 700);
        // The incoming occurrence is replaced by a different-rate source after
        // commitment.
        sink.trackDescriptor({2, 48000, 300, 0, 0});
        sink.write(pcm.data() + 100, 900, false);
        sink.resolvedItemBoundary({1, 2, 1000, 0, "different-rates"});
        sink.trackBoundary(1000, {48000, 24, 2, false}, true);
        sink.write(pcm.data(), 300, false);
        sink.resolvedItemBoundary({2, 0, 1300, 0, "end-of-input"});
        sink.waitIdle();
        auto rows = sink.snapshot();
        assert(rows.size() == 3 && rows[0].item->producedFrames() == 700);
        assert(rows[2].item->descriptor().rate == 8000 && rows[2].item->producedFrames() == 300);
        assert(rows[1].item->descriptor().rate == 48000 && rows[1].item->producedFrames() == 300);
        assert(rows[0].actual + rows[1].actual + rows[2].actual == 1300);
        std::cout << "PASS queue promise recovery: immutable 700-frame item, "
                     "300-frame old-rate "
                     "continuation, different-rate successor; no PCM loss\n";
    }
    {
        CoreQueueSink sink("SameRateTail", c, 1);
        std::vector<yeney::Frame> pcm(1000, {256, -256});
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 1, 1, 300});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data(), 100, false);
        sink.waitIdle();
        sink.trackDescriptor({2, 8000, 300, 0, 0});
        sink.waitIdle();
        sink.write(pcm.data() + 100, 900, false);
        sink.resolvedItemBoundary({1, 2, 1000, 0, "insufficient-incoming-pcm"});
        sink.trackBoundary(1000, {8000, 24, 2, false}, true);
        sink.write(pcm.data(), 300, false);
        sink.resolvedItemBoundary({2, 0, 1300, 0, "end-of-input"});
        sink.waitIdle();
        auto rows = sink.snapshot();
        assert(rows.size() == 2 && rows[1].prefixFrames == 300);
        assert(rows[0].actual == 700 && rows[1].actual == 600 && rows[1].first == 700);
        sink.audibleFrom(1, 0);
        sink.advanceAudible(1);
        assert(sink.audibleOccurrence() == 1);
        yeney::AudibleStart a;
        assert(sink.takeAudibleStart(a));
        sink.advanceAudible(700);
        sink.audibleFrom(2, 700);
        assert(sink.audibleOccurrence() == 1);
        assert(!sink.takeAudibleStart(a));
        sink.advanceAudible(999);
        assert(sink.audibleOccurrence() == 1);
        assert(!sink.takeAudibleStart(a));
        sink.advanceAudible(1001);
        assert(sink.audibleOccurrence() == 2);
        assert(sink.takeAudibleStart(a) && a.occurrence == 2 && a.frame == 1000);
        sink.useSpeakerClock();
        sink.speakerPosition(1, 0, yeney::PlaybackState::Playing);
        assert(sink.takeAudibleStart(a));
        sink.speakerPosition(1, 700, yeney::PlaybackState::Playing);
        sink.speakerPosition(2, 0, yeney::PlaybackState::Playing);
        assert(sink.audibleOccurrence() == 1 && !sink.takeAudibleStart(a));
        assert(sink.audibleElapsedMs(1) == 87);
        sink.speakerPosition(2, 299, yeney::PlaybackState::Paused);
        assert(sink.audibleOccurrence() == 1 && !sink.takeAudibleStart(a));
        assert(sink.audibleElapsedMs(1) == 124);
        sink.speakerPosition(2, 300, yeney::PlaybackState::Playing);
        assert(sink.takeAudibleStart(a) && a.frame == 1000 && a.confirmed);
        assert(sink.audibleElapsedMs(2) == 0 && !sink.audibleElapsedMs(1));
        std::cout << "PASS speaker retained prefix: old source clock advances through prefix, incoming "
                     "confirmed start and zero only at source boundary\n";
        std::cout
            << "PASS same-rate tail recovery: successor carries 300 retained "
               "frames; incoming STMs "
               "waits until the prefix ends; LMS checks retain the outgoing source during that prefix\n";
    }
    {
        CoreQueueSink sink("BlockedIO", c, 1);
        std::vector<yeney::Frame> pcm(512, {256, -256});
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 10000, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data(), 100, false);
        sink.waitIdle();
        sink.trackDescriptor({2, 8000, 10000, 0, 0});
        sink.waitIdle();
        auto item = sink.snapshot()[0].item;
        const auto fifo = std::filesystem::path(root) / "BlockedIO" / "1-64.flac";
        assert(mkfifo(fifo.c_str(), 0600) == 0);
        // Force the worker's next spill to wait on disk without holding reader
        // metadata.
        assert(sink.write(pcm.data(), 512, false) == 512);
        auto reader = std::async(std::launch::async, [item] {
            char h[44];
            assert(item->reader(44).read(h, 6) == 6);
            return item->reader().read(h, 44);
        });
        assert(reader.wait_for(std::chrono::seconds(1)) == std::future_status::ready && reader.get() == 44);
        size_t accepted = 512;
        for (unsigned i = 0; i < 100; ++i)
            accepted += sink.write(pcm.data(), 512, false);
        assert(accepted <= 8000); // bounded in seconds, including the in-flight worker batch
        auto drain = std::async(std::launch::async, [fifo] {
            int fd = open(fifo.c_str(), O_RDONLY);
            assert(fd >= 0);
            char b[4096];
            while (read(fd, b, sizeof(b)) > 0) {
            }
            close(fd);
        });
        item->cancel("blocked I/O cancelled");
        drain.get();
        try {
            sink.waitIdle();
        } catch (const std::exception &) {
        }
        std::cout << "PASS queue worker backpressure: producer admission bounded to 1 s; "
                     "reader proceeds "
                     "while history disk write is blocked; cancellation completes\n";
    }
    {
        std::vector<QueueRecord> records(2);
        records[0].source = {1, 44100, 1000, 0, 0};
        records[0].end = 20;
        records[0].lms.push_back({1, "0", "1", "Track", true});
        records[1].source = {2, 48000, std::nullopt, 0, 0};
        records[1].strm = 8;
        std::ostringstream md, tsv;
        auto v = writeReadAheadReport(records, md, tsv);
        assert(v.ok && v.worst == 12 && v.pairs == 1);
        assert(md.str().find("LMS read-ahead OK") != std::string::npos);
        assert(tsv.str().find("promised_frames\tactual_frames") != std::string::npos);
        records[1].strm = 8.001;
        md.str("");
        tsv.str("");
        assert(!writeReadAheadReport(records, md, tsv).ok);
        records[0].end = -1;
        assert(!writeReadAheadReport(records, md, tsv).ok);
        records.clear();
        assert(!writeReadAheadReport(records, md, tsv).ok);
        std::cout << "PASS dry-run report: exact 12-second threshold, worst lead, "
                     "unobserved end and "
                     "empty-run failure; TSV and Markdown verdict\n";
    }
    {
        CoreQueueSink sink("EncodedStorageFault", c, 1);
        sink.coreEvent("strm",1,0);
        sink.coreEvent("fault:encoded spool disk I/O failed",1,0);
        sink.waitIdle();
        assert(sink.snapshot().front().storageFault);
        std::cout<<"PASS encoded I/O fault: room storage failure, never a source failure/playlist walk\n";
    }
    {
        std::vector<QueueRecord> rows(2);
        rows[0].end = 30;
        rows[1].strm = 1;
        std::ostringstream md, tsv;
        auto v = writeReadAheadReport(rows, md, tsv);
        assert(!v.ok && v.reasons.find("lms-cli-unavailable") != std::string::npos);
        rows[0].lms.push_back({1, "0", "1", "Track", true});
        rows[0].lms.push_back({2, "", "", "", std::nullopt});
        md.str("");
        assert(writeReadAheadReport(rows, md, tsv).ok);
        assert(md.str().find("WARNING: LMS CLI unknown") != std::string::npos);
        std::cout << "PASS LMS CLI coverage: zero successful polls fail; >10% unknown warns\n";
    }
    {
        CoreQueueSink sink("EarlySuccessor", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 1, 1, 300});
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 300, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.waitIdle();
        auto r = sink.snapshot();
        assert(r[0].publication == "progressive" && r[0].promised == 700);
        std::cout << "PASS early successor: progressive publication also works "
                     "when successor metadata "
                     "precedes the first output boundary\n";
    }
    {
        std::vector<QueueRecord> rows(5);
        for (size_t i = 0; i < rows.size(); ++i) {
            rows[i].source.occurrence = i + 1;
            rows[i].strm = i * 20;
        }
        rows[0].end = 40;
        rows[0].lms.push_back({1, "0", "1", "Track", true});
        rows[1].end = 60;
        rows[2].fault = "source error";
        rows[3].incomplete = "flushed";
        std::ostringstream md, tsv;
        auto v = writeReadAheadReport(rows, md, tsv);
        assert(v.ok && v.pairs == 2 && v.incomplete == 3 && v.worst == 20);
        assert(tsv.str().find("source-fault") != std::string::npos);
        assert(tsv.str().find("run-end") != std::string::npos);
        assert(tsv.str().find("flushed") != std::string::npos);
        rows[2].storageFault = true;
        assert(!writeReadAheadReport(rows, md, tsv).ok);
        rows[2].storageFault = false;
        rows[0].lmsMismatch = true;
        assert(!writeReadAheadReport(rows, md, tsv).ok);
        assert(md.str().find("lms-track-mismatch") != std::string::npos);
        std::cout << "PASS completed-pair verdict: unfinished, source-fault and flushed rows excluded; "
                     "storage and sustained LMS mismatch fail\n";
    }
    {
        CoreQueueSink sink("LmsSamples", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.waitIdle();
        sink.recordLms(1, {1, "1", "0", "wrong", false});
        sink.recordLms(1, {2, "1", "1", "wrong", false});
        sink.recordLms(1, {3, "1", "2", "wrong", false});
        assert(!sink.snapshot()[0].lmsMismatch);
        sink.recordLms(1, {4.01, "1", "3", "wrong", false});
        assert(sink.snapshot()[0].lmsMismatch && sink.snapshot()[0].mismatchedSeconds == 4);
        std::cout << "PASS LMS sampling: boundary tolerance through 2 seconds, sustained mismatch counted "
                     "and fails\n";
    }
    {
        CoreQueueSink sink("SourceLengthFault", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 1000, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {256, -256});
        sink.write(pcm.data(), pcm.size(), false);
        sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        bool fault = false;
        try {
            sink.waitIdle();
        } catch (const std::exception &) {
            fault = true;
        }
        auto row = sink.snapshot().front();
        assert(!fault && !row.storageFault && row.fault.find("length fault") != std::string::npos);
        std::cout
            << "PASS source length fault: source-short beyond policy is not mislabeled as a storage fault\n";
    }
    {
        std::vector<QueueRecord> rows(2);
        rows[0].source.occurrence = 1;
        rows[0].end = 20;
        rows[0].lms.push_back({1, "0", "1", "Track", true});
        rows[1].source.occurrence = 2;
        rows[1].strm = 8;
        rows[1].prefixFrames = 100;
        std::ostringstream md, tsv;
        assert(writeReadAheadReport(rows, md, tsv).pairs == 0);
        rows[1].audible = 21;
        auto v = writeReadAheadReport(rows, md, tsv);
        assert(v.ok && v.pairs == 1 && v.worst == 13);
        rows[1].prefixFrames = 0;
        rows.emplace_back();
        rows[2].source.occurrence = UINT64_MAX - 1;
        assert(writeReadAheadReport(rows, md, tsv).pairs == 0);
        rows[2].end = 22;
        v = writeReadAheadReport(rows, md, tsv);
        assert(v.ok && v.pairs == 1 && v.worst == 14);
        std::cout << "PASS retained-tail report: pairs stay incomplete until prefix or continuation ends; "
                     "audible end includes all retained source PCM\n";
    }
    {
        CoreQueueSink sink("SpeakerProducerLag", c, 1);
        sink.useSpeakerClock();
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 48000, 1000, 0, 0});
        sink.trackBoundary(0, {48000, 24, 2, false}, false);
        std::vector<yeney::Frame> pcm(200, {256, -256});
        sink.write(pcm.data(), pcm.size(), false);
        sink.waitIdle();
        sink.speakerPosition(1, 400, yeney::PlaybackState::Playing);
        assert(!sink.outputEmpty(200)); // renderer confirms playback beyond producer progress
        sink.speakerPosition(1, 400, yeney::PlaybackState::Paused);
        assert(sink.outputEmpty(200)); // no playing observation to override producer exhaustion
        std::cout << "PASS speaker producer lag: confirmed playing before immutable end is not a local underrun\n";
    }
    for (uint32_t seek : {12000u, 12500u}) {
        CoreQueueSink sink("SeekClock", c, 1);
        sink.useSpeakerClock();
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 16000, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        std::vector<yeney::Frame> pcm(1000, {256, -256});
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.waitIdle();
        sink.reanchorSpeaker(1, 12000, seek);
        sink.speakerPosition(1, 0, yeney::PlaybackState::Playing);
        sink.positionClock(1, [] { return 13889u; });
        const auto exact = sink.audibleElapsedMs(1);
        assert(exact == 13889 && sink.relativeElapsedMs(1, 12000) == 13889 - seek);

        // reportPlayback reads the new baseline before reinstalling the clock.
        sink.speakerPosition(1, 1889 * 8, yeney::PlaybackState::Playing);
        const auto room = sink.audibleElapsedMs(1);
        const auto lms = sink.relativeElapsedMs(1, 12000);
        fprintf(stderr, "seek=%u exact=%u room=%u LMS=%u expected=%u\n",
                seek, exact.value(), room.value(), lms.value(), 13889 - seek);
        assert(room == exact);
        assert(lms == 13889 - seek);
    }
    {
        CoreQueueSink sink("SpeakerZero", c, 1);
        sink.useSpeakerClock();
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 48000, 1000, 0, 0});
        sink.trackBoundary(0, {48000, 24, 2, false}, false);
        sink.waitIdle();
        sink.speakerPosition(1, 0, yeney::PlaybackState::Playing);
        yeney::AudibleStart start;
        assert(!sink.takeAudibleStart(start)); // no source frames yet
        std::vector<yeney::Frame> pcm(1000, {256, -256});
        sink.write(pcm.data(), pcm.size(), false);
        sink.waitIdle();
        sink.speakerPosition(1, 0, yeney::PlaybackState::Playing);
        assert(sink.takeAudibleStart(start) && start.occurrence == 1 && start.confirmed);
        assert(sink.audibleFrames() == 0 && sink.audibleElapsedMs(1) == 0);
        assert(!sink.audibleElapsedMs(2)); // elapsed belongs to this occurrence only
        sink.speakerPosition(1, 960, yeney::PlaybackState::Playing);
        assert(sink.audibleElapsedMs(1) == 20 && !sink.outputEmpty(960));
        sink.speakerPosition(1, 480, yeney::PlaybackState::Paused);
        // App RelTime can rewind while decoded-frame accounting stays monotonic.
        assert(sink.audibleElapsedMs(1) == 10 && sink.audibleFrames() == 960);
        sink.speakerPosition(1, 1000000, yeney::PlaybackState::Playing);
        assert(sink.audibleFrames() == 1000 && sink.audibleElapsedMs(1) == 20 && sink.outputEmpty(1000));
        assert(!sink.takeAudibleStart(start));
        sink.flush();
        sink.waitIdle();
        yeney::AudibleState state;
        assert(!sink.takeAudibleState(state) && !sink.audibleElapsedMs(1));
        std::cout << "PASS speaker sink: confirmed zero keeps internal zero, source frames required, no "
                     "duplicate starts, occurrence-local rewindable capped elapsed, monotonic frames, flush fences state\n";
    }
    {
        CoreQueueSink sink("CancelledDescriptor", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.coreEvent("queue-refetch", 1, 0); // no PCM boundary existed
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.resolvedItemBoundary({2, 0, 100, 0, "replacement"});
        sink.waitIdle();
        auto records = sink.snapshot();
        assert(records.size() == 2 && !records[0].item && !records[0].incomplete.empty());
        assert(records[1].item && records[1].item->descriptor().occurrence == "2");
        assert(records[1].item->producedFrames() == 100 && sink.latestOccurrence() == 2);
        sink.flush();
        sink.waitIdle();
        assert(sink.latestOccurrence() == 2); // only actual core starts allocate occurrences
        std::cout << "PASS cancelled queue descriptor: unrendered producer removed, replacement owns its "
                     "PCM/identity, reservations never advance the actual core occurrence\n";
    }
    {
        CoreQueueSink sink("DeliveredGate", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        sink.waitIdle();
        assert(!sink.queueItemProduced(1));
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), 50, false) == 50);
        sink.waitIdle();
        assert(!sink.queueItemProduced(1));
        assert(sink.write(pcm.data() + 50, 50, false) == 50);
        sink.waitIdle();
        assert(sink.queueItemProduced(1));
        assert(!sink.queueItemSealed(1));
        sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        assert(sink.queueItemSealed(1));
        assert(!sink.takeQueueFailure());
        sink.failQueueTrack();
        assert(sink.takeQueueFailure() && !sink.takeQueueFailure());
        std::cout << "PASS relay delivery gate: STMd waits for all promised storage frames; renderer failure "
                     "consumed once\n";
    }
    {
        CoreQueueSink sink("CancelledJob", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), 50, false) == 50);
        sink.waitIdle();
        sink.snapshot().front().item->cancel("queue flushed");
        sink.resolvedItemBoundary({1, 0, 50, 0, "no-transition"});
        sink.waitIdle(); // A cancelled old finish must not become workerFault.
        sink.flush();
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 100, 0, 0});
        sink.trackBoundary(50, {8000, 16, 2, false}, false);
        sink.waitIdle();
        assert(sink.write(pcm.data(), 100, false) == 100);
        sink.waitIdle();
        auto records = sink.snapshot();
        auto replacement = std::find_if(records.begin(), records.end(),
                                        [](const auto &r) { return r.source.occurrence == 2; });
        assert(replacement != records.end() && replacement->actual == 100 && replacement->fault.empty());
        std::cout << "PASS cancelled queue job: stale finish cannot poison worker; replacement producer "
                     "writes all frames\n";
    }
    {
        CoreQueueSink sink("CompletedFlush", c, 1);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, std::nullopt, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), 100, false) == 100);
        sink.resolvedItemBoundary({1, 0, 100, 0, "sealed"});
        sink.waitIdle();
        auto item = sink.snapshot().front().item;
        auto bytes = [&] {
            std::vector<char> out(644);
            auto reader = item->reader();
            size_t n = 0;
            while (n < out.size()) {
                auto got = reader.read(out.data() + n, out.size() - n);
                assert(got);
                n += got;
            }
            return out;
        };
        auto before = bytes();
        sink.flush();
        sink.waitIdle();
        assert(item->contentLength() == 644 && bytes() == before);
        std::cout << "PASS immutable completed queue asset: LMS producer flush preserves exact WAV bytes and "
                     "length\n";
    }
    for (unsigned produced : {40u, 100u}) {
        CoreQueueSink sink("Pairing", c, 1);
        sink.windowRetention(2, 3);
        std::vector<yeney::Frame> pcm;
        for (int n = 0; n < 100; ++n) pcm.push_back({n * 65536, -n * 65536});
        sink.sourceIdentity(1, 7, "file://same-track", 0);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        assert(sink.write(pcm.data(), produced, false) == produced);
        if (produced == 100) sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        const auto original = sink.snapshot().front().item;
        auto waiting = std::async(std::launch::async, [original] {
            char bytes[600];
            auto reader = original->reader(44);
            size_t n = 0;
            while (n < sizeof(bytes)) n += reader.read(bytes + n, sizeof(bytes) - n);
            return std::vector<char>(bytes, bytes + sizeof(bytes));
        });
        sink.retainInterruptedOnNextFlush();
        sink.flush();
        sink.sourceIdentity(2, 7, "file://same-track", 1250);
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.waitIdle();
        sink.releaseParent(1);
        sink.waitIdle();
        assert(original->contentLength() == 644); // The fresh producer still owns this audio.
        assert(sink.write(pcm.data(), 100, false) == 100);
        sink.resolvedItemBoundary({2, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        const auto rows = sink.snapshot();
        assert(rows[1].item == original && rows[1].pairedFrom == 1 && rows[1].actual == 100);
        assert(rows[1].originMs == 0 && rows[1].seekPositionMs == 0 && rows[1].incomplete.empty());
        assert(original->finished() && original->producedFrames() == 100);
        const auto bytes = waiting.get();
        for (int n = 0; n < 100; ++n) {
            assert(uint8_t(bytes[n * 6 + 1]) == unsigned(n));
            assert(uint8_t(bytes[n * 6 + 4]) == unsigned(-n & 255));
        }
        sink.retainInterruptedOnNextFlush();
        sink.flush();
        sink.sourceIdentity(3, 7, "file://different-track", 0);
        sink.coreEvent("strm", 3, 0);
        sink.trackDescriptor({3, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        assert(sink.write(pcm.data(), 100, false) == 100);
        sink.waitIdle();
        assert(sink.snapshot()[2].item != original);
        sink.releaseParent(2);
        sink.waitIdle();
        bool released = false;
        try { (void)original->contentLength(); } catch (const ItemCancelled &) { released = true; }
        assert(released); // Retiring the last alias really releases its storage.
    }
    puts("PASS producer pairing: complete and unfinished immutable WAV, waiting reader, exact prefix continuation, source mismatch rejected, shared retirement keeps live readers and frees last owner");
    for (bool navigation : {false, true}) {
        CoreQueueSink sink(navigation ? "NavigationFlush" : "OrdinaryFlush", c, 1);
        sink.windowRetention(2, 3);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.trackBoundary(0, {8000, 16, 2, false}, false);
        std::vector<yeney::Frame> pcm(50, {65536, -65536});
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.waitIdle();
        auto item = sink.snapshot().front().item;
        if (navigation) sink.retainInterruptedOnNextFlush();
        sink.flush();
        sink.waitIdle();
        bool failed = false;
        try {
            (void)item->contentLength();
            assert(navigation);
            char bytes[300];
            assert(item->reader(44).read(bytes, sizeof(bytes)) == sizeof(bytes));
            assert(item->producedFrames() == 50);
        } catch (const ItemCancelled &) { failed = true; }
        assert(failed != navigation);
    }
    puts("PASS navigation flush retention: interrupted prefix survives LMS navigation; ordinary flush cancellation unchanged");
    for (bool corrupt : {false, true}) {
        CoreQueueSink sink("TrimAttach", c, 1);
        sink.windowRetention(2, 3);
        std::vector<yeney::Frame> pcm;
        for (int n = 0; n < 5000; ++n) pcm.push_back({(n + 113) * 65536, -(n + 113) * 65536});
        sink.sourceIdentity(1, 77, "file://trim-alac", 0);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 5000, 0, 0});
        sink.contentPosition(113, true);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        assert(sink.write(pcm.data(), pcm.size(), true) == pcm.size());
        sink.resolvedItemBoundary({1, 0, 5000, 0, "no-transition"});
        sink.waitIdle();
        auto original = sink.snapshot().front().item;
        auto read = [](const auto &item) {
            std::vector<char> bytes(*item->contentLength());
            auto reader = item->reader(0);
            size_t at = 0;
            while (at < bytes.size()) { auto n = reader.read(bytes.data() + at, bytes.size() - at); assert(n); at += n; }
            return bytes;
        };
        auto before = read(original);
        sink.retainInterruptedOnNextFlush();
        sink.flush();
        sink.sourceIdentity(2, 77, "file://trim-alac", 63);
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 4500, 0, 0});
        sink.contentPosition(613, true);
        sink.trackBoundary(5000, {8000, 24, 2, false}, false);
        sink.waitIdle();
        assert(sink.snapshot()[1].item == original);
        if (corrupt) pcm[623].left ^= 65536;
        assert(sink.write(pcm.data() + 500, 4500, true) == 4500);
        sink.resolvedItemBoundary({2, 0, 9500, 0, "no-transition"});
        sink.waitIdle();
        const auto row = sink.snapshot()[1];
        assert(sink.workerError().empty());
        assert(read(original) == before);
        if (corrupt) {
            assert(row.item != original && !row.pairedFrom && row.seekReason == "landed-pcm-mismatch");
            assert(row.item->producedFrames() == 4500);
            puts("PASS D1 component: injected overlap mismatch falls back; retained HTTP WAV unchanged; worker alive");
        } else {
            assert(row.item == original && row.pairedFrom == 1 && row.attachOffset == 500 && row.wavOrigin == 113);
            puts("PASS D4 component: trim origin=113 landed=613 attach_offset=500; exact overlap; immutable WAV");
        }
    }
    for (bool boundary : {false, true}) {
        CoreQueueSink sink("MissingDescriptor", c, 1);
        sink.sourceIdentity(1, 7, "file://missing-descriptor", 0);
        sink.coreEvent("strm", 1, 0);
        if (boundary) sink.trackBoundary(0, {8000, 24, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        const auto row = sink.snapshot()[0];
        assert(sink.workerError().empty() && row.item && row.actual == 100);
        assert(row.item->finished() && row.item->producedFrames() == 100);
        puts("PASS missing descriptor/boundary: independent sealed production, no lost PCM, worker alive");
    }
    for (uint64_t landed : {uint64_t(0), uint64_t(500)}) {
        CoreQueueSink sink("AdmissionClock", c, 1);
        sink.sourceIdentity(1, 7, "file://admitted-row", 1250);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.contentPosition(landed, true);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        std::vector<yeney::Frame> pcm(100, {65536, -65536});
        assert(sink.write(pcm.data(), pcm.size(), false) == pcm.size());
        sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        const auto row = sink.snapshot()[0];
        assert(row.originMs == (landed ? 1250u : 0u));
        assert(row.seekPositionMs == (landed ? 1250u : 0u));
        assert(row.wavOrigin == landed && row.item->producedFrames() == 100);
    }
    puts("PASS decoded frame zero overrides stale admission clock; in-item seek origin retained");
    {
        CoreQueueSink sink("UnknownPcmSeek", c, 1);
        sink.windowRetention(2, 3);
        std::vector<yeney::Frame> pcm;
        for (int n = 0; n < 100; ++n) pcm.push_back({n * 65536, -n * 65536});
        sink.sourceIdentity(1, 7, "file://pcm-origin", 0);
        sink.coreEvent("strm", 1, 0);
        sink.trackDescriptor({1, 8000, 100, 0, 0});
        sink.contentPosition(0, true);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data(), pcm.size(), false);
        sink.resolvedItemBoundary({1, 0, 100, 0, "no-transition"});
        sink.waitIdle();
        const auto original = sink.snapshot().front().item;
        sink.retainInterruptedOnNextFlush(); sink.flush();
        sink.sourceIdentity(2, 7, "file://pcm-origin", 1);
        sink.coreEvent("strm", 2, 0);
        sink.trackDescriptor({2, 8000, 92, 0, 0});
        sink.contentPosition(0, false);
        sink.trackBoundary(0, {8000, 24, 2, false}, false);
        sink.write(pcm.data()+8, 92, false);
        sink.resolvedItemBoundary({2, 0, 92, 0, "no-transition"});
        sink.waitIdle();
        const auto row = sink.snapshot().back();
        assert(!row.landedFrame && row.item != original && !row.pairedFrom);
        assert(row.seekReason == "landed-frame-unknown" && row.originMs == 1 && row.seekPositionMs == 1);
        assert(original->finished() && original->producedFrames() == 100);
        puts("PASS C1 unknown PCM seek: no false landing or in-item pairing; retained full WAV unchanged");
    }
    std::filesystem::remove_all(root);
}
