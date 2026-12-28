#include "consumption_diagnostic.h"
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "core_queue_sink.h"
#include "core_sonos.h"
namespace bridge {
// The player's single sink. Selection changes only after an explicit stop or
// confirmed drain; immutable relay assets and the continuous feeder stay separate.
class QueuePathSink : public yeney::Sink {
    queue_audio::CoreQueueSink &relay;
    CoreSonosSink stream;
    std::atomic_bool relayPath{true}, ready{false}, reset{false}, waiting{false}, boundary{false};
    std::function<void()> pendingBoundary;
    bool nextRelay = true;
    std::map<uint64_t, uint32_t> elapsedOrigins;
    std::atomic_bool successor{false};
    yeney::Command start{'s', 0, false};
    yeney::Sink &target() { return relayPath ? static_cast<yeney::Sink &>(relay) : stream; }
    const yeney::Sink &target() const { return relayPath ? static_cast<const yeney::Sink &>(relay) : stream; }

public:
    std::function<void(uint64_t)> describeSource;
    std::function<void(uint64_t, uint32_t)> describeConnected;
    explicit QueuePathSink(queue_audio::CoreQueueSink &q, const uint8_t *mac) : relay(q), stream(mac) {}
    void setProgressCallback(const std::function<void()> &callback) override {
        yeney::Sink::setProgressCallback(callback);
        relay.setProgressCallback(callback);
        stream.setProgressCallback(callback);
    }
    unsigned clockPollMs() const override { return target().clockPollMs(); }
    bool isRelay() const { return relayPath; }
    void waitBoundary(bool alreadyStopped = false) {
        boundary = alreadyStopped;
        waiting = !alreadyStopped;
    }
    bool atBoundary() const { return boundary; }
    void cancelSelection() { waiting = ready = reset = false; }
    void select(bool local, bool fresh, yeney::Command c) {
        nextRelay = local;
        start = c;
        if (fresh)
            start.playing = false;
        waiting = false;
        reset = fresh;
        // Release publishes nextRelay/start/reset before the core takes ready.
        ready = true;
        notifyProgress();
    }
    bool takePlaybackReset() override {
        if (!ready || !reset.exchange(false))
            return false;
        relayPath = nextRelay;
        return true;
    }
    // A selected request is still deferred until the player takes it.
    bool startReady() const { return ready; }
    bool takeQueueStart() override {
        if (ready.exchange(false)) {
            relayPath = nextRelay;
            if (!relayPath)
                stream.command(start);
            return true;
        }
        return relay.takeQueueStart();
    }
    void command(const yeney::Command &c) {
        if (!relayPath)
            stream.command(c);
    }
    uint32_t maxSampleRate() const override { return audioMode() == AudioMode::Legacy ? 44100 : 192000; }
    uint32_t conversionRate() const override { return audioMode() == AudioMode::Legacy ? 0 : 48000; }
    bool sourceMayContinue() const override { return successor; }
    void mayContinue(bool value) { successor = value; }
    bool queuePrefixProduced(uint64_t id, uint64_t n) const override {
        return target().queuePrefixProduced(id, n);
    }
    bool decodeAhead() const override { return relayPath; }
    bool speakerDriven() const override { return relayPath; }
    // A confirmed buffering start must carry zero through every timer tick.
    bool holdElapsedZero() const override { return relayPath && relay.holdElapsedZero(); }
    void contentPosition(uint64_t frame, bool known) override { contentPosition(frame, known, 0); }
    void contentPosition(uint64_t frame, bool known, uint64_t warmup) override {
        bridge::consumptionContent().set(frame, known);
        target().contentPosition(frame, known, warmup);
        if (pendingBoundary) {
            auto boundary = std::move(pendingBoundary);
            pendingBoundary = {};
            boundary();
        }
    }
    bool paced() const override { return false; }
    void trackDescriptor(const yeney::TrackDescriptor &d) override { target().trackDescriptor(d); }
    void streamConnected(uint64_t occurrence, uint32_t reading) override {
        if (relayPath && describeConnected) describeConnected(occurrence, reading);
    }
    void resolvedItemBoundary(const yeney::ItemBoundary &b) override { target().resolvedItemBoundary(b); }
    void coreEvent(const std::string &e, uint64_t id, uint64_t frame) override {
        if (e == "strm" && describeSource)
            describeSource(id);
        target().coreEvent(e, id, frame);
    }
    void trackBoundary(uint64_t f, const yeney::Format &v, bool gapless) override {
        // Core supplies the landed coordinate immediately before the first write.
        // Delay admission until that coordinate accompanies the boundary.
        pendingBoundary = [this, f, v, gapless] { target().trackBoundary(f, v, gapless); };
    }
    size_t write(const yeney::Frame *p, size_t n) override { return target().write(p, n); }
    size_t write(const yeney::Frame *p, size_t n, bool dsp) override { return target().write(p, n, dsp); }
    void pause() override { target().pause(); }
    void resume() override { target().resume(); }
    void stop() override { target().stop(); }
    void flush() override { pendingBoundary = {}; target().flush(); }
    void volume(uint32_t l, uint32_t r) override { target().volume(l, r); }
    void power(bool p) override { target().power(p); }
    uint64_t audibleFrames() const override { return target().audibleFrames(); }
    uint64_t startedFrames() const override { return target().startedFrames(); }
    bool drained(uint64_t n) const override {
        bool done = target().drained(n);
        if (waiting && done && !relayPath) {
            const_cast<QueuePathSink *>(this)->boundary = true;
            return false; // The already-received successor owns this boundary, not STMu.
        }
        return done;
    }
    bool outputEmpty(uint64_t n) const override { return target().outputEmpty(n); }
    bool queueCommand(char c, uint32_t v) override { return relayPath && relay.queueCommand(c, v); }
    bool takeQueueRefetch() override { return relayPath && relay.takeQueueRefetch(); }
    bool takeQueueCachedStart() override { return relayPath && relay.takeQueueCachedStart(); }
    bool takeQueueFailure() override { return relayPath && relay.takeQueueFailure(); }
    std::optional<yeney::EncodedSpool> encodedSpool(uint64_t id) override { return relay.encodedSpool(id); }
    bool queueEndRequiresPlayed(uint64_t id) const override { return target().queueEndRequiresPlayed(id); }
    bool queueItemProduced(uint64_t id) const override { return target().queueItemProduced(id); }
    bool queueItemSealed(uint64_t id) const override { return target().queueItemSealed(id); }
    bool takeAudibleStart(yeney::AudibleStart &s) override {
        if (!relayPath || !relay.takeAudibleStart(s)) return false;
        elapsedOrigins[s.occurrence] = relay.audibleElapsedMs(s.occurrence).value_or(0);
        while (elapsedOrigins.size() > 1024) elapsedOrigins.erase(elapsedOrigins.begin());
        return true;
    }
    bool takeAudibleState(yeney::AudibleState &s) override {
        while (relayPath && relay.takeAudibleState(s)) {
            if (waiting && s.state == yeney::PlaybackState::Stopped) {
                boundary = true;
                continue;
            }
            return true;
        }
        return false;
    }
    std::optional<uint32_t> audibleElapsedMs(uint64_t id) const override {
        if (!relayPath) return target().audibleElapsedMs(id);
        const auto origin = elapsedOrigins.find(id);
        return relay.relativeElapsedMs(id, origin == elapsedOrigins.end() ? 0 : origin->second);
    }
    std::optional<uint64_t> committedItemFrames(uint64_t id) const override {
        return target().committedItemFrames(id);
    }
    bool awaitingPublication(uint64_t id) const override { return target().awaitingPublication(id); }
};
} // namespace bridge
