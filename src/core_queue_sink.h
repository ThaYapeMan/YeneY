// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "audio_mode.h"
#include "queue_item_store.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <thread>

namespace queue_audio {
struct QueueRecord {
    yeney::TrackDescriptor source;
    std::chrono::steady_clock::time_point strmAt{};
    uint64_t expectedIndex = 0;
    uint64_t sourceToken = 0, pairedFrom = 0;
    std::optional<uint64_t> landedFrame;
    uint32_t gain = 0;
    uint64_t wavOrigin = 0, attachOffset = 0, verificationFrames = 0;
    uint64_t warmupFrames = 0, warmupRemaining = 0;
    std::vector<yeney::Frame> verificationPcm;
    std::string seekReason;
    std::map<uint64_t, const char *> pairingRejections;
    const char *pairingSkipped = nullptr;
    std::string sourceUrl, trackId;
    // A complete local row owns its audio. The restarted stream only supplies time.
    bool completeSeek = false;
    unsigned requestedMs = 0;
    // Only a producer which could append PCM must wait for verification.
    bool awaitingProof() const {
        return pairedFrom && !completeSeek && actual - attachOffset < verificationFrames;
    }
    bool fileOwned = false; // LMS supplies time only after a native restart.
    unsigned originMs = 0, seekPositionMs = 0;
    uint64_t parent = 0, segmentOffset = 0;
    bool estimated = false, productionComplete = false;
    std::shared_ptr<SecondSource> second;
    bool nativeSixteenBits = false;
    double duration = 0;
    uint32_t sourceOriginMs = 0;
    double strm = -1, decoded = -1, stmd = -1, audible = -1, stms = -1, end = -1;
    uint64_t first = 0, actual = 0, overlap = 0, prefixFrames = 0;
    std::optional<uint64_t> promised, finalFrame;
    std::optional<uint32_t> finalElapsedMs;
    std::string continuationDecision;
    std::string publication = "pending", transition, fault, incomplete;
    bool storageFault = false;
    struct LmsSample {
        double stamp;
        std::string index, time, title;
        std::optional<bool> matches;
        double audibleElapsed = -1, timeErrorWall = -1;
    };
    std::vector<LmsSample> lms;
    double mismatchedSeconds = 0, mismatchRun = 0;
    bool lmsMismatch = false;
    std::shared_ptr<Item> item;
};
class CoreQueueSink : public yeney::Sink {
    struct Job {
        double seconds;
        std::function<void()> run;
        std::vector<yeney::Frame> pcm;
        bool processed = false;
    };
    Store store;
    const uint64_t continuationLimit;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    // Only the storage worker assigns a file writer to a parked item.
    std::map<Item *, std::future<void>> writers;
    std::atomic<bool> retiring{false};
    std::optional<QueueRecord> storageTarget(size_t);
    void resumeFile(std::shared_ptr<Item>);
    std::thread worker;
    bool closing = false, busy = false, paused = false;
    double staged = 0, budget, mismatchSince = -1, clockSpeed;
    std::map<uint64_t, QueueRecord> records;
    std::deque<uint64_t> descriptorOrder;
    std::deque<yeney::AudibleStart> audibleSignals;
    std::deque<yeney::AudibleState> speakerStates;
    bool speakerClock = false;
    std::atomic_bool queueFailed{false};
    std::atomic_bool retainInterruptedFlush{false};
    std::function<bool(char, uint32_t)> commandHandler;
    std::optional<yeney::PlaybackState> speakerState;
    std::optional<uint32_t> speakerElapsed;
    uint64_t recoveredClockOccurrence = 0;
    std::atomic<std::chrono::steady_clock::time_point> pendingRead{};
    std::optional<uint32_t> coarseSpeakerElapsed() const;
    std::function<std::optional<uint32_t>()> preciseElapsed;
    uint64_t preciseOccurrence = 0;
    // Keep the wire coordinate separate from the renderer frame used by I5.
    mutable uint64_t reportedOccurrence = 0;
    mutable uint32_t reportedMs = 0;
    mutable bool changingClock = false;
    uint32_t elapsedReport(uint64_t occurrence, uint32_t elapsed, bool fitted) const;
    // A buffering row already owns its start, but LMS must not extrapolate yet.
    uint64_t heldStart = 0;
    uint64_t interruptedAudible = 0;
    uint64_t describedLast = 0, active = 0, audibleId = 0, audibleFrame = 0, submitted = 0;
    uint64_t continuationSerial = UINT64_MAX / 2, producingSegment = 0;
    uint64_t speakerItemFrame = 0;
    uint64_t lastEnded = 0, nextIndex = 0, audibleSource = 0;
    unsigned retainedHistory = 0, retainedUpcoming = 1;
    bool cacheRetention = false;
    std::vector<std::shared_ptr<Item>> publishedItems, preferredItems;
    bool prefixPending = false, freshRender = false, cachedReanchor = false;
    std::atomic_bool refetchRequested{false}, startRequested{false}, cachedStartRequested{false};
    std::atomic<uint64_t> latestProducer{0};
    std::optional<uint64_t> nextContent;
    uint64_t nextWarmup = 0;
    uint32_t rate = 48000;
    std::string workerFault;
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();
    double now() const;
    void enqueue(std::function<void()>, double seconds = 0);
    void work();
    void append(const std::vector<yeney::Frame> &, bool);
    uint64_t continuationAfter(uint64_t predecessor);
    void publishEstimated(uint64_t id, bool force = false);
    void appendEstimated(const std::vector<yeney::Frame> &, bool);
    void protectItems();
    void commit(uint64_t previous, const yeney::TrackDescriptor &next);
    bool handleSilentItem(uint64_t id, const QueueRecord &r, uint64_t produced, yeney::PlaybackState state);
    void beginAudibleSource(uint64_t id, QueueRecord &r, bool recovered);
    void updateSpeakerElapsed(uint64_t id, QueueRecord &r, uint64_t frame, uint64_t produced, bool recovered);
    void scheduleSpeakerWork(uint64_t id, bool changed, bool estimatedEpisode);
    void finish(const yeney::ItemBoundary &);

public:
    explicit CoreQueueSink(const std::string &room, Config config, double seconds = 30, double speed = 1);
    ~CoreQueueSink() override;
    bool decodeAhead() const override { return true; }
    uint32_t maxSampleRate() const override { return audioMode() == AudioMode::Legacy ? 44100 : 48000; }
    bool paced() const override { return false; }
    void estimate(uint64_t occurrence, double duration, unsigned originMs);
    void trackDescriptor(const yeney::TrackDescriptor &) override;
    void sourceIdentity(uint64_t id, uint64_t token, const std::string &url, unsigned originMs, uint32_t gain = 0, const std::string &track = {});
    void nativeFlac(uint64_t, std::shared_ptr<SecondSource>);
    void nativeDepth16(uint64_t occurrence);
    void coreEvent(const std::string &, uint64_t, uint64_t) override;
    void resolvedItemBoundary(const yeney::ItemBoundary &) override;
    void trackBoundary(uint64_t, const yeney::Format &, bool) override;
    void contentPosition(uint64_t frame, bool known) override { nextContent = known ? std::optional<uint64_t>(frame) : std::nullopt; nextWarmup = 0; }
    void contentPosition(uint64_t frame, bool known, uint64_t warmup) override {
        contentPosition(frame, known); nextWarmup = warmup;
    }
    size_t write(const yeney::Frame *p, size_t n) override { return write(p, n, false); }
    size_t write(const yeney::Frame *, size_t, bool) override;
    // Explicit audible control, used only by a device controller or the dry-run
    // clock.
    void audibleFrom(uint64_t occurrence, uint64_t firstFrame);
    bool isPaused() const;
    // Enable before starting the player. Only the controller calls this path,
    // after speaker identity/position confirmation; never an HTTP reader.
    void useSpeakerClock();
    // Bind before Player::run. The handler enqueues work and must not wait.
    void onQueueCommand(std::function<bool(char, uint32_t)>);
    void retainInterruptedOnNextFlush() { retainInterruptedFlush = true; }
    bool queueCommand(char, uint32_t) override;
    // Before an LMS re-render/seek run: do not carry an old outgoing tail
    // into the independently selected asset. Cached mixed intros are untouched.
    void beginRender();
    void restartCached();
    uint64_t latestOccurrence() const { return latestProducer.load(); }
    void resumeReceivedStart() {
        startRequested = true;
        notifyProgress();
    }
    bool takeQueueStart() override { return startRequested.exchange(false); }
    void confirmCachedStart() {
        refetchRequested = true;
        cachedStartRequested = true;
        notifyProgress();
    }
    bool takeQueueCachedStart() override { return cachedStartRequested.exchange(false); }
    bool takeQueueRefetch() override { return refetchRequested.exchange(false); }
    void reanchorSpeaker(uint64_t occurrence, uint32_t sourceOriginMs, uint32_t seekPositionMs);
    void rebindRecoveredClock(uint64_t from, uint64_t to);
    void speakerPosition(uint64_t occurrence, uint64_t renderedFrame, yeney::PlaybackState, bool recovered = false,
                         bool buffering = false);
    bool holdElapsedZero() const override;
    void positionClock(uint64_t occurrence, std::function<std::optional<uint32_t>()> clock);
    // Retries must not restart the outage clock.
    void extrapolateSpeakerClock(bool enabled) {
        using Clock = std::chrono::steady_clock;
        if (!enabled) pendingRead = Clock::time_point{};
        else if (pendingRead.load() == Clock::time_point{}) pendingRead = Clock::now();
    }
    void speakerReadAnswered() {
        // After a missed poll, wait for an actual position before resynchronizing.
        using Clock = std::chrono::steady_clock;
        if (Clock::now() - pendingRead.load() < std::chrono::milliseconds(500))
            pendingRead = Clock::time_point{};
    }
    std::optional<uint32_t> relativeElapsedMs(uint64_t occurrence, uint32_t coarseOrigin) const;
    bool speakerDriven() const override;
    std::optional<yeney::EncodedSpool> encodedSpool(uint64_t) override;
    bool queueEndRequiresPlayed(uint64_t) const override;
    bool queueItemProduced(uint64_t) const override;
    bool queueItemSealed(uint64_t) const override;
    bool queuePrefixProduced(uint64_t, uint64_t) const override;
    void failQueueTrack() {
        queueFailed = true;
        notifyProgress();
    }
    bool takeQueueFailure() override { return queueFailed.exchange(false); }
    bool takeAudibleState(yeney::AudibleState &) override;
    std::optional<uint32_t> audibleElapsedMs(uint64_t occurrence) const override;
    void audibleEnd(uint64_t occurrence);
    void recordLms(uint64_t occurrence, QueueRecord::LmsSample sample);
    void advanceAudible(uint64_t cumulativeFrame);
    bool takeAudibleStart(yeney::AudibleStart &) override;
    std::optional<uint64_t> committedItemFrames(uint64_t) const override;
    bool awaitingPublication(uint64_t) const override;
    uint64_t audibleFrames() const override;
    bool outputEmpty(uint64_t submitted) const override;
    uint64_t audibleOccurrence() const;
    void waitIdle();
    std::string workerError() const;
    // Configure before playback. Parent budgets do not count continuations.
    void windowRetention(unsigned history, unsigned upcoming, bool cacheOnly = false);
    void protectWindow(std::vector<std::shared_ptr<Item>>, std::vector<std::shared_ptr<Item>> preferred);
    void releaseParent(uint64_t occurrence);
    std::vector<QueueRecord> snapshot() const;
    double secondsSinceStart() const { return now(); }
    double wallSecondsSinceStart() const { return now() / clockSpeed; }
    void pause() override;
    void resume() override;
    void stop() override;
    void flush() override;
    void volume(uint32_t, uint32_t) override {}
    void power(bool) override {}
};
} // namespace queue_audio
