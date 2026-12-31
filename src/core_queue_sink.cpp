// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core_queue_sink.h"
#include "second_reader.h"
#include "flac_writer.h"
#include "pcm_pack.h"
#include "queue_declaration.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
namespace queue_audio {
double CoreQueueSink::now() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch).count() * clockSpeed;
}
CoreQueueSink::CoreQueueSink(const std::string &room, Config c, double seconds, double speed)
    : store(room, c), continuationLimit(std::min<uint64_t>((UINT32_MAX-36ull)/6,
          std::max(c.diskBytes,c.estimatedDiskBytes)/6)), budget(seconds), clockSpeed(speed) {
    if (!std::isfinite(speed) || speed <= 0)
        throw std::invalid_argument("invalid queue clock speed");
    if (!std::isfinite(seconds) || seconds < 1 || seconds > 600)
        throw std::invalid_argument("invalid queue job seconds");
    worker = std::thread([this] { work(); });
}
CoreQueueSink::~CoreQueueSink() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        closing = true;
    }
    changed.notify_all();
    retiring = true;
    worker.join();
    writers.clear(); // Join downloads before releasing the store.
}
// A second move adopts the same writer. Never block queue admission on HTTP.
void CoreQueueSink::resumeFile(std::shared_ptr<Item> item) {
    for (auto it = writers.begin(); it != writers.end();) {
        if (it->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            it = writers.erase(it);
        else ++it;
    }
    if (writers.count(item.get()) || item->finished()) return;
    writers.emplace(item.get(), std::async(std::launch::async, [this, item] {
        try {
            const auto block = item->producedFrames() / FlacLayout::blockSize;
            SecondReader reader(item->descriptor(), block, std::chrono::steady_clock::now(),
                                [this] { return !retiring; });
            reader.ending = "production";
            reader.complete(*item);
        } catch (const std::exception &e) {
            item->cancel(e.what());
            std::lock_guard<std::mutex> lock(mutex);
            for (auto &entry : records)
                if (entry.second.item == item) entry.second.fault = "native restart failed";
        }
        notifyProgress(); // The stream may have ended before the file.
    }));
}
void CoreQueueSink::enqueue(std::function<void()> run, double seconds) {
    std::lock_guard<std::mutex> lock(mutex);
    if (closing || !workerFault.empty())
        return;
    if (jobs.size() >= 8192) {
        records[active].fault = "queue control job limit";
        records[active].storageFault = true;
        std::printf("yeney: pairing decision=re-produced reason=control-job-limit\n");
        return;
    }
    staged += seconds;
    jobs.push_back({seconds, std::move(run), {}});
    changed.notify_all();
}
void CoreQueueSink::work() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [&] { return closing || !jobs.empty(); });
            if (jobs.empty() && closing)
                break;
            job = std::move(jobs.front());
            jobs.pop_front();
            busy = true;
        }
        try {
            if (job.run)
                job.run();
            else
                append(job.pcm, job.processed);
        } catch (const ItemCancelled &) {
            // A queued job may still reference an item retired by LMS flush.
            // Drop that job; cancellation must not poison the next producer.
        } catch (const LengthFault &e) {
            std::lock_guard<std::mutex> lock(mutex);
            records[active].fault = e.what();
            std::printf("yeney: pairing decision=re-produced reason=source-length-fault\n");
        } catch (const SampleDepthFault &e) {
            std::lock_guard<std::mutex> lock(mutex);
            records[active].fault = e.what();
            std::printf("yeney: queue sample depth fault occurrence=%llu reason=%s\n",
                        (unsigned long long)active, e.what());
        } catch (const std::runtime_error &e) {
            std::lock_guard<std::mutex> lock(mutex);
            records[active].fault = e.what();
            records[active].storageFault = true;
            std::printf("yeney: pairing decision=re-produced reason=storage-failure\n");
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> lock(mutex);
            workerFault = e.what();
            std::printf("yeney: queue worker fault=%s\n", workerFault.c_str());
            jobs.clear();
            staged = job.seconds;
            closing = true;
            for (auto &p : records)
                if (p.second.item) {
                    p.second.fault = e.what();
                    p.second.storageFault = true;
                    p.second.item->cancel(e.what());
                }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            workerFault = "unknown exception";
            std::printf("yeney: queue worker fault=%s\n", workerFault.c_str());
            jobs.clear();
            staged = job.seconds;
            closing = true;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            staged -= job.seconds;
            busy = false;
            changed.notify_all();
        }
        notifyProgress();
    }
}
std::string CoreQueueSink::workerError() const {
    std::lock_guard<std::mutex> lock(mutex);
    return workerFault;
}
void CoreQueueSink::waitIdle() {
    std::unique_lock<std::mutex> lock(mutex);
    changed.wait(lock, [&] { return jobs.empty() && !busy; });
}
std::vector<QueueRecord> CoreQueueSink::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<QueueRecord> out;
    for (const auto &p : records)
        out.push_back(p.second);
    std::stable_sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
        return std::make_pair(a.parent ? a.parent : a.source.occurrence, a.segmentOffset) <
               std::make_pair(b.parent ? b.parent : b.source.occurrence, b.segmentOffset);
    });
    return out;
}
void CoreQueueSink::coreEvent(const std::string &event, uint64_t id, uint64_t) {
    if (event == "strm")
        latestProducer = id;
    const double stamp = now();
    const auto receivedAt = std::chrono::steady_clock::now();
    enqueue([=] {
        std::lock_guard<std::mutex> lock(mutex);
        auto &r = records[id];
        r.source.occurrence = id;
        if (event == "strm") {
            r.strm = stamp;
            r.strmAt = receivedAt;
            r.expectedIndex = nextIndex++;
        } else if (event.rfind("codec:", 0) == 0 && event.size() == 7)
            r.source.codec = event[6];
        else if (event == "decode-complete")
            r.decoded = stamp;
        else if (event == "STMd")
            r.stmd = stamp;
        else if (event.rfind("fault:", 0) == 0) {
            r.fault = event.substr(6);
            r.storageFault = r.storageFault || r.fault.rfind("encoded spool",0) == 0 || r.fault.rfind("queue disk quota",0) == 0;
        }
        else if (event == "STMs")
            r.stms = stamp;
        else if (event == "queue-refetch") {
            r.incomplete = "superseded by queue seek";
            descriptorOrder.erase(std::remove(descriptorOrder.begin(), descriptorOrder.end(), id),
                                  descriptorOrder.end());
            if (r.item)
                r.item->cancel("queue seek superseded incomplete production; LMS re-render required");
        }
    });
}
void CoreQueueSink::windowRetention(unsigned history, unsigned upcoming, bool cacheOnly) {
    std::lock_guard<std::mutex> lock(mutex);
    cacheRetention = cacheOnly;
    retainedHistory = history;
    retainedUpcoming = upcoming;
}
void CoreQueueSink::releaseParent(uint64_t owner) {
    enqueue([this, owner] {
        std::vector<std::shared_ptr<Item>> released;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto &p : records) {
                if (p.first != owner && p.second.parent != owner) continue;
                p.second.incomplete = "outside queue window";
                if (p.second.item) released.push_back(p.second.item);
            }
            released.erase(std::remove_if(released.begin(), released.end(), [&](const auto &item) {
                return std::any_of(records.begin(), records.end(), [&](const auto &record) {
                    return record.second.item == item && record.second.incomplete != "outside queue window" &&
                        record.second.fault.empty();
                });
            }), released.end());
        }
        for (auto &item : released) item->releaseAudio();
        protectItems();
    });
}
void CoreQueueSink::protectItems() {
    std::vector<std::shared_ptr<Item>> retained, preferred;
    {
        std::lock_guard<std::mutex> lock(mutex);
        retained = publishedItems;
        preferred = preferredItems;
        const auto id = audibleId ? audibleId : active;
        const auto audible = records.find(id);
        const auto owner = audible != records.end() && audible->second.parent ? audible->second.parent :
                           id > UINT64_MAX / 2 ? UINT64_MAX - id : id;
        if (cacheRetention) {
            // The room's playlist order defines retention. Stream occurrence
            // order can differ after Back.
            const auto producing = records.find(active);
            if (producing != records.end()) retained.push_back(producing->second.item);
        } else {
            std::vector<uint64_t> before, after;
            for (const auto &p : records) {
                if (p.first >= UINT64_MAX / 2 || !p.second.item ||
                    (!p.second.incomplete.empty() && p.second.incomplete != "flushed")) continue;
                (p.first <= owner ? before : after).push_back(p.first);
            }
            const auto history = retainedHistory;
            if (before.size() > history + 1) before.erase(before.begin(), before.end() - history - 1);
            if (after.size() > retainedUpcoming) after.resize(retainedUpcoming);
            before.insert(before.end(), after.begin(), after.end());
            for (const auto &p : records) {
                const auto parent = p.second.parent ? p.second.parent : p.first;
                if (std::find(before.begin(), before.end(), parent) != before.end()) retained.push_back(p.second.item);
            }
        }
        // Temporary outgoing tails remain protected until carried or published.
        const auto tail = records.find(id);
        if (tail != records.end()) retained.push_back(tail->second.item);
    }
    store.protect(retained, preferred);
}
void CoreQueueSink::protectWindow(std::vector<std::shared_ptr<Item>> items,
                                  std::vector<std::shared_ptr<Item>> preferred) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        publishedItems = std::move(items);
        preferredItems = std::move(preferred);
    }
    enqueue([this] { protectItems(); });
}
void CoreQueueSink::commit(uint64_t previous, const yeney::TrackDescriptor &next) {
    QueueRecord old;
    {
        std::lock_guard<std::mutex> lock(mutex);
        old = records[previous];
    }
    if (old.estimated || !old.item || old.promised || !old.source.sourceFrames)
        return;
    const auto promise = declaredLocalFrames(old.source, next, old.prefixFrames);
    if (!promise || old.item->producedFrames() > *promise)
        return; // already sealed/late: preserve audio
    auto item = store.publish(old.item, *promise);
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto &r = records[previous];
        r.item = item;
        r.promised = promise;
        r.publication = "progressive";
    }
}
void CoreQueueSink::estimate(uint64_t id, double duration, unsigned originMs) {
    // Source capability must be visible to the core before it opens input.
    std::lock_guard<std::mutex> lock(mutex);
    auto &r = records[id];
    r.estimated = true;r.duration = duration;r.sourceOriginMs = originMs;
}
void CoreQueueSink::sourceIdentity(uint64_t id, uint64_t token, const std::string &url, unsigned originMs, uint32_t gain, const std::string &track) {
    // Identity belongs to this producer's queued admission. Publishing it
    // synchronously could let an older pending flush mark the new run flushed.
    enqueue([=] {
        std::lock_guard<std::mutex> lock(mutex);
        auto &record = records[id];
        record.sourceToken = token;
        record.sourceUrl = url;
        record.trackId = track;
        record.originMs = originMs;
        record.requestedMs = originMs;
        // A local suffix starts at its LMS source offset. Its fitted speaker
        // clock must include that offset before STAT subtracts it.
        if (!record.estimated) record.sourceOriginMs = originMs;
        record.gain = gain;
    });
}
// Enqueue the immutable source before the first decoder boundary.
void CoreQueueSink::nativeFlac(uint64_t occurrence, std::shared_ptr<SecondSource> source) {
    enqueue([=] {
        std::lock_guard<std::mutex> lock(mutex);
        records[occurrence].second = source;
    });
}
void CoreQueueSink::nativeDepth16(uint64_t occurrence) {
    enqueue([=] {
        std::lock_guard<std::mutex> lock(mutex);
        records[occurrence].nativeSixteenBits = true;
    });
}
void CoreQueueSink::trackDescriptor(const yeney::TrackDescriptor &d) {
    enqueue([=] {
        uint64_t previous = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (describedLast != d.occurrence) {
                previous = describedLast;
                descriptorOrder.push_back(d.occurrence);
                describedLast = d.occurrence;
            }
            records[d.occurrence].source = d;
        }
        if (previous)
            commit(previous, d);
        // Current strm carries player-level settings: promise the outgoing
        // transition before a successor is requested. Unknown counts stay sealed.
        commit(d.occurrence, d);
    });
}
// Source token and output rate have already matched. The download stays
// immutable for this play, including samples beyond the parked prefix.
static bool nativeMove(const QueueRecord &candidate, const QueueRecord &next) {
    const auto &row = candidate.item->descriptor();
    return row.second && row.second->fixed && row.second->track == next.trackId &&
        !next.source.transition && next.source.codec == 'f' &&
        row.promisedFrames && uint64_t(next.originMs) * row.rate < *row.promisedFrames * 1000;
}
// Keep the landed frame for LMS even when the file owns all remaining PCM.
static void bindPair(QueueRecord &r, const Item &item, uint64_t from, uint64_t start,
                     unsigned origin, bool zero) {
    r.pairedFrom = from;
    r.actual = r.attachOffset = start;
    if (zero) r.warmupFrames = r.seekPositionMs = 0;
    r.warmupRemaining = r.warmupFrames;
    r.verificationFrames = r.fileOwned ? 0 : zero ? std::min<uint64_t>(4096, item.producedFrames()) : 4096;
    r.originMs = r.sourceOriginMs = origin;
    r.promised = item.descriptor().promisedFrames;
    if (r.completeSeek) {
        r.promised = item.producedFrames();
        r.verificationFrames = std::min<uint64_t>(4096, *r.promised - start);
        std::printf("yeney: queue seek measurement occurrence=%llu landed_frame=%s position_ms=%u item_frames=%llu stream_frames=%s remaining=%llu\n",
            (unsigned long long)r.source.occurrence, r.landedFrame ? std::to_string(*r.landedFrame).c_str() : "unknown",
            r.seekPositionMs, (unsigned long long)*r.promised,
            r.source.sourceFrames ? std::to_string(*r.source.sourceFrames).c_str() : "unknown",
            (unsigned long long)(*r.promised - start));
    }
    r.publication = "paired";
}
// A native FLAC header belongs to the file, even on a seek into its
// first block. A converted stream can instead restart its own clock at zero.
static bool localSuffix(const QueueRecord &row, const QueueRecord &next) {
    if (!next.requestedMs || next.estimated || !next.sourceToken || next.second) return false;
    if (next.source.codec == 'f' && (row.second || row.item->descriptor().second)) return false;
    // Keep an actual file landing on the verified pairing path. A full
    // frame-zero replay must also pair normally despite stale LMS time.
    if (next.landedFrame && *next.landedFrame) return false;
    return !next.landedFrame || !next.source.sourceFrames ||
        *next.source.sourceFrames != row.item->producedFrames();
}

// The playing file must be a single exact render from track zero. A
// previous count-only move keeps this provenance across repeated seeks.
static bool completeRow(const QueueRecord &row, const QueueRecord &next) {
    if (!row.item || row.parent || row.estimated || row.originMs || row.wavOrigin ||
        (row.requestedMs && !row.completeSeek) || row.source.codec == 'l' ||
        row.prefixFrames || row.item->descriptor().mixed || !row.fault.empty() ||
        // A queue flush retires the LMS producer, not its sealed file.
        (!row.incomplete.empty() && row.incomplete != "flushed") || row.sourceToken != next.sourceToken ||
        row.sourceUrl != next.sourceUrl || row.source.rate != next.source.rate ||
        row.item->descriptor().kind != PromiseKind::Exact || row.item->evicted() ||
        !row.item->finished()) return false;
    const auto frames = row.item->producedFrames();
    return row.item->descriptor().promisedFrames.value_or(frames) == frames &&
        uint64_t(next.requestedMs) * next.source.rate < frames * 1000;
}
void CoreQueueSink::trackBoundary(uint64_t frame, const yeney::Format &f, bool) {
    // These are producer coordinates, never audible notifications.
    rate = f.rate;
    const auto landed = nextContent;
    const auto warmup = nextWarmup;
    const auto producer = latestProducer.load();
    enqueue([=] {
        uint64_t id, pairedFrom = 0;
        std::shared_ptr<Item> item;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (descriptorOrder.empty()) {
                std::printf("yeney: pairing decision=re-produced reason=boundary-without-descriptor\n");
                id = producer;
                if (!id) return;
                auto &record = records[id];
                record.source.occurrence = id;
                record.source.rate = f.rate;
                descriptorOrder.push_back(id);
            }
            id = descriptorOrder.front();
            descriptorOrder.pop_front();
            active = id;
            records[id].first = frame;
            records[id].landedFrame = landed;
            records[id].warmupFrames = warmup;
            records[id].wavOrigin = landed.value_or(0);
            auto &r = records[id];
            const auto playing = records.find(audibleId ? audibleId : interruptedAudible);
            if (playing != records.end() && completeRow(playing->second, r) && localSuffix(playing->second, r)) {
                // A suffix zero cannot identify a sample in the retained file.
                item = playing->second.item;
                pairedFrom = playing->first;
                r.completeSeek = true;
                r.landedFrame.reset();
                r.wavOrigin = 0;
            } else if (landed && !*landed && !r.estimated) {
                // Decoded source coordinates outrank the pre-start LMS clock.
                // A genuine frame-zero production is a complete row, including
                // when no retained candidate exists to pair it with.
                records[id].originMs = records[id].sourceOriginMs = 0;
            }
            records[id].seekPositionMs = records[id].originMs;
        }
        QueueRecord tail;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = records.find(UINT64_MAX - lastEnded);
            if (it != records.end())
                tail = it->second;
        }
        QueueRecord estimated;
        {
            std::lock_guard<std::mutex> lock(mutex);
            estimated = records.at(id);
        }
        Descriptor descriptor{std::to_string(id), f.rate, std::nullopt, 0};
        descriptor.gain = estimated.gain;
        descriptor.mixed = tail.item || estimated.source.transition;
        // sourceStart refuses a nonzero phase. Even phase zero can depend
        // on history or successor lookahead in exact join mode.
        if (auto source = estimated.second) {
            if (estimated.estimated || !landed || *landed || estimated.originMs)
                descriptor.secondReason = "origin-or-phase";
            else if (descriptor.mixed) descriptor.secondReason = "tail-or-transition";
            else if (source->joined && source->rate() != f.rate) descriptor.secondReason = "joined";
            else if (!source->samples()) descriptor.secondReason = "unknown-length";
            else {
                descriptor.second = source;
                descriptor.secondReason = "plain";
            }
        }
        // A predecessor tail, replay gain or an LMS transition may change the PCM.
        if (!estimated.estimated && estimated.nativeSixteenBits && f.bits == 16 && !tail.item &&
            !estimated.sourceUrl.empty() && !estimated.source.transition &&
            (!estimated.gain || estimated.gain == 65536))
            descriptor.bits = 16;
        if (estimated.estimated) {
            // Remote status duration can describe the remaining stream already.
            // The pre-start player clock can still belong to the previous run.
            // Preserve the larger bound; never subtract that clock a second time.
            const auto remaining = estimated.duration;
            descriptor.promisedFrames = declaredRemoteFrames(remaining, f.rate);
            descriptor.kind = PromiseKind::UpperBound;
        }
        uint64_t pairedStart = 0;
        bool pairedZero = false, fileOwned = false;
        unsigned pairedOriginMs = 0;
        std::string seekReason = landed ? "prefix-unavailable" : "landed-frame-unknown";
        const char *pairingSkipped = estimated.estimated ? "estimated" :
            !estimated.sourceToken ? "missing-source-token" :
            (estimated.originMs && !landed && !estimated.source.sourceFrames) ? "missing-coordinate" : nullptr;
        if (estimated.completeSeek) {
            // The time-derived cursor is for comparison and counting only.
            pairedStart = estimated.landedFrame.value_or(uint64_t(estimated.requestedMs) * f.rate / 1000);
            pairedStart = std::min(pairedStart + warmup, item->producedFrames());
            pairingSkipped = nullptr;
        } else if (!pairingSkipped) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto audible = records.find(audibleId ? audibleId : interruptedAudible);
            auto pair = [&](const auto &entry) {
                const auto &candidate = entry.second;
                const bool frameZero = !estimated.originMs ||
                    (estimated.source.sourceFrames && candidate.source.sourceFrames == estimated.source.sourceFrames &&
                     (!landed || !*landed));
                const auto reject = [&](const char *reason) {
                    // Historical records remain in the report after their audio
                    // has left the window. Keep reasons for relevant rows only.
                    if ((candidate.sourceToken == estimated.sourceToken &&
                         candidate.incomplete != "outside queue window") ||
                        (candidate.item && std::find(publishedItems.begin(), publishedItems.end(),
                                                    candidate.item) != publishedItems.end()))
                        records[id].pairingRejections.emplace(entry.first, reason);
                    return false;
                };
                if (entry.first == id) return false;
                if (candidate.parent) return reject("continuation");
                if (!candidate.item) return reject("missing-item");
                if (candidate.item->evicted()) return reject("evicted");
                if (candidate.originMs && (frameZero || audible == records.end() || candidate.item != audible->second.item))
                    return reject("origin");
                if (candidate.sourceToken != estimated.sourceToken) return reject("source-token");
                if (candidate.sourceUrl != estimated.sourceUrl) return reject("url");
                if (candidate.source.rate != estimated.source.rate) return reject("rate");
                if (frameZero && candidate.source.sourceFrames != estimated.source.sourceFrames)
                    return reject("source-frames");
                if (!frameZero) {
                    if (!landed) return reject("missing-coordinate");
                    if (*landed < candidate.wavOrigin) return reject("before-origin");
                    if (candidate.item->producedFrames() < *landed - candidate.wavOrigin + warmup + 4096 &&
                        !nativeMove(candidate, estimated)) return reject("short-prefix");
                }
                if (candidate.item->descriptor().kind != PromiseKind::Exact) return reject("declaration");
                if (candidate.incomplete == "outside queue window") return reject("outside-window");
                if (!candidate.fault.empty()) return reject("fault");
                if (!frameZero) {
                    auto origin = records.find(entry.first);
                    while (origin != records.end() && origin->second.pairedFrom)
                        origin = records.find(origin->second.pairedFrom);
                    if (origin == records.end() || !origin->second.landedFrame) {
                        seekReason = "landed-frame-unknown";
                        return reject("landed-frame-unknown");
                    }
                }
                try {
                    const auto length = candidate.item->contentLength();
                    if (!length) return reject("unknown-length");
                    if (candidate.item->finished() && candidate.item->producedFrames() != (*length - 44) / 6)
                        return reject("finished-length");
                    item = candidate.item;
                    fileOwned = !item->finished() && (writers.count(item.get()) ||
                        (!frameZero && nativeMove(candidate, estimated)));
                    records[id].fileOwned = fileOwned;
                    pairedFrom = entry.first;
                    pairedZero = frameZero;
                    pairedStart = frameZero ? 0 : *landed - candidate.wavOrigin + warmup;
                    pairedOriginMs = candidate.originMs;
                    records[id].wavOrigin = candidate.wavOrigin;
                    return true;
                } catch (const std::exception &) { return reject("unreadable"); }
            };
            if (audible == records.end() || !pair(*audible))
                for (const auto &entry : records)
                    if (pair(entry)) break;
        }
        if (fileOwned) resumeFile(item);
        if (!item) item = store.create(descriptor);
        if (estimated.originMs) {
            std::lock_guard<std::mutex> lock(mutex);
            records[id].seekReason = pairedFrom ? "" : seekReason;
        }
        if (pairedFrom) {
            std::lock_guard<std::mutex> lock(mutex);
            bindPair(records[id], *item, pairedFrom, pairedStart, pairedOriginMs, pairedZero);
        }
        if (estimated.estimated) {
            std::lock_guard<std::mutex> lock(mutex);
            records[id].promised = descriptor.promisedFrames;
            records[id].publication = "upper-bound";
            producingSegment = id;
            std::printf("yeney: queue promise occurrence=%llu lms_duration_s=%.6f lms_start_offset_ms=0 lms_status_time_ms=%u declared_frames=%llu declared_s=%.6f kind=upper-bound reason=duration-preserved-clock-not-subtracted\n",
                        (unsigned long long)id, estimated.duration, estimated.sourceOriginMs,
                        (unsigned long long)*descriptor.promisedFrames, double(*descriptor.promisedFrames)/f.rate);
        }
        bool tailPlaying;
        {
            std::lock_guard<std::mutex> lock(mutex);
            tailPlaying = tail.item && audibleId == tail.source.occurrence;
        }
        if (freshRender && tail.item) {
            tail.item->cancel("independent LMS render excludes predecessor tail");
            std::lock_guard<std::mutex> lock(mutex);
            records.erase(UINT64_MAX - lastEnded);
        }
        if (!freshRender && tail.item && tail.source.rate == f.rate && !tailPlaying) {
            const auto count = tail.item->producedFrames();
            auto reader = tail.item->reader(44);
            char bytes[6];
            for (uint64_t i = 0; i < count; ++i) {
                size_t got = 0;
                while (got < 6)
                    got += reader.read(bytes + got, 6 - got);
                auto sample = [&](unsigned at) {
                    return int32_t(uint32_t(uint8_t(bytes[at])) << 8 |
                                   uint32_t(uint8_t(bytes[at + 1])) << 16 |
                                   uint32_t(uint8_t(bytes[at + 2])) << 24);
                };
                yeney::Frame pcm{sample(0), sample(3)};
                item->append(&pcm, 1, false);
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto &r = records[id];
                r.first = tail.first;
                r.prefixFrames = count;
                r.actual = count;
                records.erase(UINT64_MAX - lastEnded);
            }
            tail.item->cancel("tail carried into same-rate successor");
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            records[id].item = item;
            records[id].pairingSkipped = pairingSkipped;
            std::printf("yeney: queue production occurrence=%llu content_frame=%s wav_origin=%llu\n",
                (unsigned long long)id, records[id].landedFrame ? std::to_string(*records[id].landedFrame).c_str() : "unknown",
                (unsigned long long)records[id].wavOrigin);
        }
        freshRender = false;
        std::optional<yeney::TrackDescriptor> successor;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!descriptorOrder.empty())
                successor = records.at(descriptorOrder.front()).source;
        }
        yeney::TrackDescriptor prediction;
        {
            std::lock_guard<std::mutex> lock(mutex);
            prediction = records.at(id).source;
        }
        commit(id, prediction);
        if (successor)
            commit(id, *successor);
        protectItems();
    });
}
size_t CoreQueueSink::write(const yeney::Frame *p, size_t n, bool processed) {
    // Admission and enqueue are atomic; event-loop thread never waits for
    // storage.
    std::lock_guard<std::mutex> lock(mutex);
    if (closing || !workerFault.empty())
        return 0;
    n = std::min(n, size_t(std::max(0.0, budget - staged) * rate));
    if (!n)
        return 0;
    constexpr size_t decoderBatch = 1024;
    const double seconds = double(n) / rate;
    // Adjacent PCM with the same DSP provenance can share a storage job.
    // Control jobs stay in order and separate PCM on either side of a boundary.
    if (!jobs.empty() && !jobs.back().run && jobs.back().processed == processed &&
        jobs.back().pcm.size() + n <= decoderBatch) {
        auto &tail = jobs.back();
        tail.pcm.insert(tail.pcm.end(), p, p + n);
        tail.seconds += seconds;
    } else {
        if (jobs.size() >= 8192)
            return 0;
        jobs.push_back({seconds, {}, std::vector<yeney::Frame>(p, p + n), processed});
    }
    staged += seconds;
    submitted += n;
    changed.notify_all();
    return n;
}
// Count the restarted stream on its own timeline. Only the file can write.
std::optional<QueueRecord> CoreQueueSink::storageTarget(size_t count) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!active || !records.count(active)) active = latestProducer.load();
    if (!active) return {};
    auto &record = records[active];
    // Once measured, even a longer-than-expected suffix is just counted.
    if (!record.fileOwned && !(record.completeSeek &&
        record.actual - record.attachOffset >= record.verificationFrames)) return record;
    // The attachment already includes the converter's leading frames.
    const auto warmup = std::min<uint64_t>(record.warmupRemaining, count);
    record.warmupRemaining -= warmup;
    record.actual += count - warmup;
    return {};
}
// Even on the first play the fixed native file can reach its count before
// LMS ends its stream. The later boundary can safely repeat Item::finish.
static void appendStored(const QueueRecord &r, const yeney::Frame *frames, size_t count,
                         bool processed, uint64_t end) {
    r.item->append(frames, count, processed);
    const auto &source = r.item->descriptor().second;
    if (source && source->fixed && r.promised == end) r.item->finish();
}
void CoreQueueSink::append(const std::vector<yeney::Frame> &input, bool processed) {
    auto target = storageTarget(input.size());
    if (!target) return;
    auto &r = *target;
    const auto settling = std::min<uint64_t>(r.warmupRemaining, input.size());
    std::vector<yeney::Frame> settled;
    if (settling) {
        r.warmupRemaining -= settling;
        r.verificationPcm.insert(r.verificationPcm.end(), input.begin(), input.begin() + settling);
        std::lock_guard<std::mutex> lock(mutex);
        records.at(active).warmupRemaining = r.warmupRemaining;
        records.at(active).verificationPcm = r.verificationPcm;
        if (settling == input.size()) return;
        settled.assign(input.begin() + settling, input.end());
    }
    const auto &pcm = settling ? settled : input;
    if (!r.item) {
        std::printf("yeney: pairing decision=re-produced reason=pcm-without-item\n");
        r.source.occurrence = active;
        if (!r.source.rate) r.source.rate = rate;
        Descriptor descriptor{std::to_string(active) + "-reproduced", r.source.rate, std::nullopt, 0};
        if (r.estimated) {
            descriptor.promisedFrames = declaredRemoteFrames(r.duration, r.source.rate);
            descriptor.kind = PromiseKind::UpperBound;
            r.promised = descriptor.promisedFrames;
        }
        r.item = store.create(descriptor);
        r.seekReason = "pcm-without-item";
        r.publication = r.estimated ? "upper-bound" : "pending";
        std::lock_guard<std::mutex> lock(mutex);
        records[active] = r;
        if (r.estimated) producingSegment = active;
    }
    if (r.estimated) {
        appendEstimated(pcm, processed);
        return;
    }
    const auto produced = r.item->producedFrames();
    const auto cursor = r.pairedFrom ? r.actual : produced;
    size_t n = pcm.size();
    if (r.promised)
        n = std::min<uint64_t>(n, *r.promised - cursor);
    const auto skip = r.pairedFrom && produced > cursor ? std::min<uint64_t>(n, produced - cursor) : 0;
    if (r.pairedFrom && cursor - r.attachOffset < r.verificationFrames && skip) {
        const auto count = std::min<uint64_t>(skip, r.verificationFrames - (cursor - r.attachOffset));
        std::vector<char> stored(count * 6), expected(count * 6);
        size_t got = 0;
        try {
            auto reader = r.item->reader(44 + cursor * 6);
            while (got < stored.size()) {
                const auto received = reader.read(stored.data() + got, stored.size() - got);
                if (!received) break;
                got += received;
            }
        } catch (const std::runtime_error &) {
            // Missing, retired, timed-out or unreadable verification bytes
            // are unavailable evidence, not a reason to cancel the retained WAV.
        }
        PcmDither unused;
        for (size_t i = 0; i < count; ++i) {
            packSonosSample(expected.data() + i * 6, pcm[i].left, 3, processed, unused);
            packSonosSample(expected.data() + i * 6 + 3, pcm[i].right, 3, processed, unused);
        }
        if (r.completeSeek) {
            // Compare at the best available coordinate without ever joining PCM.
            const auto diff = std::mismatch(stored.begin(), stored.end(), expected.begin());
            const bool equal = got == stored.size() && diff.first == stored.end();
            const auto checked = cursor + count - r.attachOffset;
            if (!equal || checked == r.verificationFrames)
                std::printf("yeney: queue seek comparison occurrence=%llu %s\n", (unsigned long long)active,
                    got != stored.size() ? "unreadable" : equal ? "equal" :
                    ("first_differing_frame=" + std::to_string(cursor + (diff.first - stored.begin()) / 6)).c_str());
            std::lock_guard<std::mutex> lock(mutex);
            auto &record = records.at(active);
            if (!equal) record.verificationFrames = checked;
            record.actual += pcm.size();
            return;
        }
        r.verificationPcm.insert(r.verificationPcm.end(), pcm.begin(), pcm.begin() + n);
        if (got != stored.size() || stored != expected) {
            const auto mismatch = std::mismatch(stored.begin(), stored.end(), expected.begin());
            const auto reason = got != stored.size() ? "verification-short-read" : "landed-pcm-mismatch";
            uint32_t retainedGain;
            { std::lock_guard<std::mutex> lock(mutex); retainedGain = records.at(r.pairedFrom).gain; }
            const auto landedText = r.landedFrame ? std::to_string(*r.landedFrame) : "unknown";
            // The window logs the final decision once, with its target.
            std::printf("yeney: queue seek comparison occurrence=%llu decision=fallback reason=%s first_differing_frame=%llu landed_frame=%s wav_origin=%llu retained_gain=%u producer_gain=%u\n",
                (unsigned long long)active, reason,
                (unsigned long long)(cursor + (got != stored.size() ? got : size_t(mismatch.first - stored.begin())) / 6),
                landedText.c_str(), (unsigned long long)r.wavOrigin,
                retainedGain, r.gain);
            // The outgoing immutable item remains owned by its existing route.
            // Publish this producer separately; the controller retires that route
            // only after its single speaker switch.
            auto replacement = store.create({std::to_string(active) + "-fallback", r.source.rate, std::nullopt, 0});
            replacement->append(r.verificationPcm.data(), r.verificationPcm.size(), processed);
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto &next = records.at(active);
                next.item = replacement;
                next.pairedFrom = 0;
                next.actual = r.verificationPcm.size();
                next.originMs = next.sourceOriginMs = next.seekPositionMs;
                next.wavOrigin = next.landedFrame.value_or(0);
                next.promised.reset();
                next.publication = "pending";
                next.seekReason = reason;
                next.pairingRejections.emplace(r.pairedFrom, reason);
                next.verificationPcm.clear();
            }
            commit(active, r.source);
            return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (cursor + n - r.attachOffset >= r.verificationFrames) r.verificationPcm.clear();
        records.at(active).verificationPcm = std::move(r.verificationPcm);
    }
    if (n > skip)
        appendStored(r, pcm.data() + skip, n - skip, processed, cursor + n);
    if (n < pcm.size()) {
        // Promise wins; retain the residual at its original rate as a continuation.
        const auto token = std::to_string(active) + "-tail";
        std::shared_ptr<Item> tail;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto &t = records[UINT64_MAX - active];
            tail = t.item;
            if (!tail) {
                t.source = r.source;
                t.expectedIndex = r.expectedIndex;
                t.source.sourceFrames.reset();
                t.source.occurrence = UINT64_MAX - active;
                t.first = r.first + *r.promised;
                t.publication = "sealed-tail";
            }
        }
        if (!tail) {
            tail = store.create({token, r.source.rate, std::nullopt, 0});
            std::lock_guard<std::mutex> lock(mutex);
            records[UINT64_MAX - active].item = tail;
        }
        tail->append(pcm.data() + n, pcm.size() - n, processed);
        {
            std::lock_guard<std::mutex> lock(mutex);
            records[UINT64_MAX - active].actual += pcm.size() - n;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        records[active].actual += n;
    }
}
// Only the storage worker publishes pending overflow. Unpublished PCM remains
// in the quota-accounted compressed store; no HTTP route exposes a mutable header.
void CoreQueueSink::publishEstimated(uint64_t id, bool force) {
    QueueRecord r, parent;
    double lead;
    uint64_t submittedThrough=0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        r=records.at(id);
        if(!r.parent || r.promised || !r.item || !r.incomplete.empty())return;
        parent=records.at(r.parent);
        if(active==r.parent)submittedThrough=submitted;
        lead=double(r.segmentOffset)/r.source.rate;
        if(audibleSource==r.parent && speakerElapsed)lead-=double(*speakerElapsed)/1000;
    }
    const auto produced=r.item->producedFrames();
    const bool resolved=parent.finalFrame && *parent.finalFrame>r.first;
    const double resolvedLead=double(r.segmentOffset)/r.source.rate-double(parent.finalElapsedMs.value_or(0))/1000;
    bool exact=resolved && (resolvedLead>=10 || lead>=10);
    if(!exact && !force && lead>10)return;
    // A resolved end includes submitted PCM still awaiting the storage worker.
    const auto acceptedOverflow=resolved?*parent.finalFrame-r.first:
        submittedThrough>r.first?submittedThrough-r.first:0;
    const auto overflowProduced=std::max(produced,acceptedOverflow);
    auto promised=exact?*parent.finalFrame-r.first:
        std::min(continuationLimit,overflowProduced+*parent.promised);
    if(!promised || promised<produced) {
        std::printf("yeney: pairing decision=re-produced reason=continuation-bound\n");
        // This continuation has not been published yet. Preserve its real
        // PCM under an upper bound, then let normal overflow create a successor.
        promised = std::max<uint64_t>(1, produced);
        exact = false;
    }
    const auto kind=exact?PromiseKind::Exact:PromiseKind::UpperBound;
    auto item=store.publish(r.item,promised,kind);
    const auto decision=r.continuationDecision=="bound-exceeded"?r.continuationDecision:
        exact?"exact":"deadline-forced";
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto &next=records.at(id);
        next.item=item;next.promised=promised;next.continuationDecision=decision;
        next.publication=exact?"exact-continuation":"upper-bound-continuation";
    }
    std::printf("yeney: queue continuation published parent=%llu occurrence=%llu decision=%s kind=%s offset_frames=%llu declared_frames=%llu produced_frames=%llu spooled_frames=%llu remaining_lead_s=%.6f\n",
        (unsigned long long)r.parent,(unsigned long long)id,decision.c_str(),exact?"exact":"upper-bound",
        (unsigned long long)r.segmentOffset,(unsigned long long)promised,(unsigned long long)overflowProduced,
        (unsigned long long)produced,lead);
}
uint64_t CoreQueueSink::continuationAfter(uint64_t predecessor) {
    QueueRecord r;
    {
        std::lock_guard<std::mutex> lock(mutex);
        r=records.at(predecessor);
        const auto parent=r.parent?r.parent:predecessor;
        for(const auto &p:records)
            if(p.second.parent==parent && p.second.segmentOffset==r.segmentOffset+*r.promised)
                return p.first;
    }
    const auto id=predecessor;
        QueueRecord next = r;
        next.parent = r.parent ? r.parent : id;
        next.segmentOffset += *r.promised;
        next.first = r.first + *r.promised;
        next.actual = next.prefixFrames = 0;
        next.incomplete.clear();next.fault.clear();next.promised.reset();
        next.productionComplete = false;
        next.source.occurrence = ++continuationSerial;
        next.publication = "pending-continuation";
        next.continuationDecision=r.parent?"bound-exceeded":"pending";
        next.item = store.create({std::to_string(next.source.occurrence), r.source.rate, std::nullopt,0});
        {
            std::lock_guard<std::mutex> lock(mutex);
            records.emplace(next.source.occurrence, next);
            std::printf("yeney: queue continuation created parent=%llu occurrence=%llu offset_frames=%llu decision=%s\n",
                        (unsigned long long)next.parent, (unsigned long long)next.source.occurrence,
                        (unsigned long long)next.segmentOffset,next.continuationDecision.c_str());
        }
        protectItems();
    return next.source.occurrence;
}
void CoreQueueSink::appendEstimated(const std::vector<yeney::Frame> &pcm, bool processed) {
    size_t offset = 0;
    while (offset < pcm.size()) {
        QueueRecord r;
        uint64_t id;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = producingSegment;
        }
        publishEstimated(id);
        {
            std::lock_guard<std::mutex> lock(mutex);
            r = records.at(id);
        }
        const auto produced = r.item->producedFrames();
        const auto limit=r.promised.value_or(continuationLimit);
        const size_t n = std::min<uint64_t>(pcm.size() - offset, limit - produced);
        if (n) r.item->append(pcm.data() + offset, n, processed);
        offset += n;
        {
            std::lock_guard<std::mutex> lock(mutex);
            records.at(id).actual += n;
        }
        if (offset == pcm.size()) break;
        if(!r.promised) {
            publishEstimated(id,true);
            std::lock_guard<std::mutex> lock(mutex);
            r=records.at(id);
            if (*r.promised > produced + n) continue; // end resolved during the pending append
        }
        std::printf("yeney: queue continuation overflow parent=%llu produced_frames=%llu declared_frames=%llu\n",
                    (unsigned long long)(r.parent ? r.parent : id),
                    (unsigned long long)(*r.promised + pcm.size() - offset), (unsigned long long)*r.promised);
        r.item->finish();
        const auto next=continuationAfter(id);
        {
            std::lock_guard<std::mutex> lock(mutex);
            producingSegment=next;
        }
    }
}
void CoreQueueSink::finish(const yeney::ItemBoundary &b) {
    QueueRecord r, tail;
    {
        std::lock_guard<std::mutex> lock(mutex);
        r = records.at(b.occurrence);
        auto it = records.find(UINT64_MAX - b.occurrence);
        if (it != records.end())
            tail = it->second;
    }
    if (r.estimated) {
        uint64_t pending=0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for(const auto &p:records)if(p.second.parent==b.occurrence && !p.second.promised)pending=p.first;
        }
        if(pending)publishEstimated(pending);
        std::vector<std::shared_ptr<Item>> segments;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto &p : records)
                if (p.first == b.occurrence || p.second.parent == b.occurrence) {
                    p.second.productionComplete = true;
                    segments.push_back(p.second.item);
                }
            lastEnded = b.occurrence;
        }
        for (const auto &item : segments) if (item) item->finish();
        return;
    }
    if (r.completeSeek) {
        // A very short suffix may run out before the measurement window.
        if (r.actual - r.attachOffset < r.verificationFrames)
            std::printf("yeney: queue seek comparison occurrence=%llu equal frames=%llu\n",
                (unsigned long long)b.occurrence, (unsigned long long)(r.actual - r.attachOffset));
        // The speaker ends the row. The restarted stream can end on either side.
        std::printf("yeney: queue seek counted occurrence=%llu decoded=%llu remaining=%llu\n",
            (unsigned long long)b.occurrence, (unsigned long long)(r.actual - r.attachOffset),
            (unsigned long long)(*r.promised - r.attachOffset));
    } else if (r.item && !r.fileOwned) {
        // The restarted file writer seals at STREAMINFO length.
        if (!r.fault.empty() && r.promised && r.item->producedFrames() != *r.promised)
            r.item->cancel(r.fault); // An unfulfillable promise is not a storage-worker failure.
        else
            r.item->finish();
    }
    if (tail.item)
        tail.item->finish();
    {
        std::lock_guard<std::mutex> lock(mutex);
        lastEnded = b.occurrence;
        if (!r.item)
            descriptorOrder.erase(std::remove(descriptorOrder.begin(), descriptorOrder.end(), b.occurrence),
                                  descriptorOrder.end());
        auto &v = records[b.occurrence];
        v.overlap = b.overlap;
        v.transition = b.reason;
        if (v.publication == "pending")
            v.publication = "sealed";
    }
}
void CoreQueueSink::resolvedItemBoundary(const yeney::ItemBoundary &b) {
    {
        // The end is authoritative once all source PCM has been submitted.
        // Publish that fact before queued storage jobs create later segments;
        // an already announced segment always keeps its immutable promise.
        std::lock_guard<std::mutex> lock(mutex);
        records[b.occurrence].finalFrame = b.frame;
        records[b.occurrence].finalElapsedMs = audibleSource == b.occurrence ? speakerElapsed.value_or(0) : 0;
    }
    enqueue([=] { finish(b); });
}
void CoreQueueSink::audibleFrom(uint64_t id, uint64_t frame) {
    std::unique_lock<std::mutex> lock(mutex);
    auto it = records.find(id);
    if (it == records.end() || it->second.first != frame || !it->second.item)
        throw std::invalid_argument("invalid audible occurrence");
    if (audibleId == id)
        return;
    if (audibleId && records[audibleId].end < 0)
        records[audibleId].end = now();
    audibleId = id;
    audibleFrame = frame;
    // A selected item is not audible until at least one of its source frames
    // has actually advanced. This also fences zero-frame fault replacements.
    prefixPending = true;
    lock.unlock();
    enqueue([this] { protectItems(); });
}
void CoreQueueSink::restartCached() {
    std::lock_guard<std::mutex> lock(mutex);
    audibleId = 0;
    cachedReanchor = true;
    speakerElapsed.reset();
    speakerState.reset();
    audibleSignals.clear();
    speakerStates.clear();
}
void CoreQueueSink::beginRender() {
    refetchRequested = true;
    enqueue([this] { freshRender = true; });
}
void CoreQueueSink::onQueueCommand(std::function<bool(char, uint32_t)> handler) {
    commandHandler = std::move(handler);
}
bool CoreQueueSink::queueCommand(char command, uint32_t value) {
    return commandHandler && commandHandler(command, value);
}
void CoreQueueSink::reanchorSpeaker(uint64_t id, uint32_t origin, uint32_t position) {
    std::lock_guard<std::mutex> lock(mutex);
    speakerElapsed.reset();
    // A reanchored LMS producer starts a new relative time coordinate.
    reportedOccurrence = 0;
    records.at(id).sourceOriginMs = origin;
    records.at(id).seekPositionMs = position;
}
void CoreQueueSink::rebindRecoveredClock(uint64_t from, uint64_t to) {
    std::lock_guard<std::mutex> lock(mutex);
    if (recoveredClockOccurrence == from)
        recoveredClockOccurrence = to;
}
void CoreQueueSink::useSpeakerClock() {
    std::lock_guard<std::mutex> lock(mutex);
    speakerClock = true;
}
std::optional<yeney::EncodedSpool> CoreQueueSink::encodedSpool(uint64_t id) {
    bool estimated = false;
    if (id) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = records.find(id);
        estimated = it != records.end() && it->second.estimated;
    }
    return store.reserveEncoded(estimated);
}
bool CoreQueueSink::queueEndRequiresPlayed(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = records.find(id);
    return it != records.end() && it->second.estimated;
}
bool CoreQueueSink::queueItemProduced(uint64_t id) const {
    std::shared_ptr<Item> item;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = records.find(id);
        if (it != records.end() && it->second.estimated) return it->second.productionComplete;
        if (it != records.end())
            item = it->second.item;
    }
    if (!item)
        return false;
    try {
        const auto length = item->contentLength();
        return length && item->producedFrames() >= (*length - 44) / 6;
    } catch (const ItemCancelled &) {
        return false;
    }
}
bool CoreQueueSink::queueItemSealed(uint64_t id) const {
    std::shared_ptr<Item> item;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = records.find(id); it != records.end())
            item = it->second.item;
    }
    try {
        return item && item->finished();
    } catch (const ItemCancelled &) {
        return false;
    }
}
bool CoreQueueSink::queuePrefixProduced(uint64_t id, uint64_t frames) const {
    std::shared_ptr<Item> item;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto i = records.find(id);
        if (i != records.end())
            item = i->second.item;
    }
    return item && item->producedFrames() >= frames;
}
bool CoreQueueSink::speakerDriven() const {
    std::lock_guard<std::mutex> lock(mutex);
    return speakerClock;
}
// A silent final segment still closes the parent at its actual frame count.
bool CoreQueueSink::handleSilentItem(uint64_t id, const QueueRecord &r, uint64_t produced, yeney::PlaybackState state) {
    if (!produced && r.parent && r.productionComplete &&
        state==yeney::PlaybackState::Stopped && audibleSource==r.parent) {
        uint64_t total=0;
        for(const auto &p:records)
            if(p.first==r.parent || p.second.parent==r.parent)total+=p.second.actual;
        audibleId=id;
        audibleFrame=records.at(r.parent).first+total;
        speakerElapsed=uint32_t(std::min<uint64_t>(UINT32_MAX,total*1000/r.source.rate));
        if(speakerState!=state)speakerStates.push_back({r.parent,state});
        speakerState=state;paused=true;
        notifyProgress();
        return true;
    }
    return produced <= r.prefixFrames;
}

// Keep the previous source audible until the speaker has crossed the prefix.
void CoreQueueSink::beginAudibleSource(uint64_t id, QueueRecord &r, bool recovered) {
    prefixPending = false;
    r.audible = now();
    const auto source = r.parent ? r.parent : id < UINT64_MAX / 2 ? id : UINT64_MAX - id;
    if (source != audibleSource) {
        if (audibleSource && records[audibleSource].end < 0)
            records[audibleSource].end = now();
        speakerElapsed = 0;
    }
    audibleSource = source;
    if (recovered) recoveredClockOccurrence = source;
    if (!r.parent && id < UINT64_MAX / 2)
        audibleSignals.push_back({id, r.first + r.prefixFrames, true});
    else if (r.parent && cachedReanchor) {
        const auto &parent = records.at(r.parent);
        audibleSignals.push_back({r.parent, parent.first + parent.prefixFrames, true});
    }
    cachedReanchor = false;
}

// The prefix belongs to the old source even when the speaker has switched items.
void CoreQueueSink::updateSpeakerElapsed(uint64_t id, QueueRecord &r, uint64_t frame, uint64_t produced, bool recovered) {
    frame = std::min(frame, r.promised.value_or(produced));
    speakerItemFrame = frame;
    const auto producerFrame = r.pairedFrom && r.seekPositionMs && (r.landedFrame || r.completeSeek) ?
        (frame > r.attachOffset - r.warmupFrames ? frame - (r.attachOffset - r.warmupFrames) : 0) : frame;
    audibleFrame = std::max(audibleFrame, std::min(r.first + producerFrame, submitted));
    if (frame >= r.prefixFrames) {
        if (prefixPending) {
            beginAudibleSource(id, r, recovered);
        }
        const auto sourceFrames =
            r.estimated ? r.segmentOffset + frame :
            id < UINT64_MAX / 2 ? frame - r.prefixFrames : audibleFrame - records.at(audibleSource).first;
        const auto elapsed = uint32_t(
            std::min<uint64_t>(UINT32_MAX, uint64_t(r.estimated ? 0 : r.sourceOriginMs) + sourceFrames * 1000 / r.source.rate));
        speakerElapsed = elapsed;
    } else if (audibleSource) {
        const auto &old = records.at(audibleSource);
        speakerElapsed =
            uint32_t(std::min<uint64_t>(UINT32_MAX, (audibleFrame - old.first) * 1000 / old.source.rate));
    }
}

// Storage work may reacquire the position lock, so schedule it after unlocking.
void CoreQueueSink::scheduleSpeakerWork(uint64_t id, bool changed, bool estimatedEpisode) {
    if (changed || estimatedEpisode) enqueue([this, changed, id] {
        bool deadline=false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto &playing=records.at(id);
            const auto parent=playing.parent?playing.parent:id;
            deadline=playing.estimated && !playing.parent && playing.promised && !records.at(parent).finalFrame &&
                playing.incomplete.empty() && audibleId==id && audibleSource==parent && speakerElapsed &&
                double(*playing.promised)/playing.source.rate-double(*speakerElapsed)/1000<=10;
        }
        if(deadline)publishEstimated(continuationAfter(id));
        std::vector<uint64_t> pending;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for(const auto &p:records)
                if(p.second.parent && !p.second.promised && p.second.item && p.second.incomplete.empty())pending.push_back(p.first);
        }
        for(auto id:pending)publishEstimated(id);
        if(changed)protectItems();
    });
}

void CoreQueueSink::speakerPosition(uint64_t id, uint64_t frame, yeney::PlaybackState state, bool recovered, bool buffering) {
    std::unique_lock<std::mutex> lock(mutex);
    preciseElapsed = {};
    const auto it = records.find(id);
    if (!speakerClock || it == records.end() || !it->second.item)
        return;
    auto &r = it->second;
    // Publish the confirmed position and end any outage under the same lock.
    pendingRead = std::chrono::steady_clock::time_point{};
    // A confirmed start still needs actual source PCM, not silence-only output.
    const auto produced = r.item->producedFrames();
    if (handleSilentItem(id, r, produced, state))
        return;
    const bool changed = audibleId != id;
    const bool completedContinuation = state == yeney::PlaybackState::Stopped && r.parent &&
        audibleSource == r.parent && r.productionComplete;
    if (changed && state != yeney::PlaybackState::Playing && !completedContinuation)
        return;
    if (changed) {
        audibleId = id;
        audibleFrame = r.first;
        speakerState.reset();
        prefixPending = true;
    }
    const auto previous = audibleSource;
    // Compare observations before applying a report floor. Whole seconds discard
    // the fraction, but a lower second on the same row is a renderer rewind.
    rendererRewound = !changed && frame / r.source.rate < speakerItemFrame / r.source.rate;
    if (changed || rendererRewound || state != yeney::PlaybackState::Playing)
        reportedOccurrence = 0;
    updateSpeakerElapsed(id, r, frame, produced, recovered);
    // Keep an existing mid-track coordinate across a rebuffer. Only a
    // newly audible source can start a zero hold, including a seek restart.
    heldStart = buffering && (previous != audibleSource || heldStart == audibleSource) ? audibleSource : 0;
    if (audibleSource && speakerState != state) {
        speakerState = state;
        speakerStates.push_back({audibleSource, state});
    }
    paused = state != yeney::PlaybackState::Playing;
    const bool estimatedEpisode = r.estimated;
    lock.unlock();
    notifyProgress();
    scheduleSpeakerWork(id, changed, estimatedEpisode);
}
bool CoreQueueSink::takeAudibleState(yeney::AudibleState &state) {
    std::lock_guard<std::mutex> lock(mutex);
    if (speakerStates.empty())
        return false;
    state = speakerStates.front();
    speakerStates.pop_front();
    return true;
}
std::optional<uint32_t> CoreQueueSink::audibleElapsedMs(uint64_t occurrence) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (occurrence != audibleSource) return {};
    if (preciseElapsed && occurrence == preciseOccurrence)
        if (auto value = preciseElapsed()) return value;
    return coarseSpeakerElapsed();
}
std::optional<uint32_t> CoreQueueSink::coarseSpeakerElapsed() const {
    // Count only whole seconds of unanswered time. The age of the last
    // change includes earlier, successful polls and would double-count them.
    const auto pending = pendingRead.load();
    if (pending == std::chrono::steady_clock::time_point{} ||
        speakerState != yeney::PlaybackState::Playing || !speakerElapsed)
        return speakerElapsed;
    const auto record = records.find(audibleId);
    if (record == records.end() || !record->second.source.rate) return speakerElapsed;
    auto elapsed = uint64_t(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - pending).count()) * 1000;
    if (record->second.promised) {
        const auto remaining = *record->second.promised - std::min(*record->second.promised, speakerItemFrame);
        elapsed = std::min(elapsed, remaining * 1000 / record->second.source.rate);
    }
    return uint32_t(std::min<uint64_t>(UINT32_MAX, *speakerElapsed + elapsed));
}
// Only the relative clock is held. Renderer coordinates still drive pairing.
bool CoreQueueSink::holdElapsedZero() const {
    std::lock_guard<std::mutex> lock(mutex);
    return heldStart && heldStart == audibleSource;
}

// A fit can expire inside a pending poll, before the source change is published.
// Never roll the same play back to a stale observation during that interval.
uint32_t CoreQueueSink::elapsedReport(uint64_t occurrence, uint32_t elapsed) const {
    // Pausing latches a new position, independent of the last running fit.
    if (speakerState != yeney::PlaybackState::Playing) return elapsed;
    if (occurrence == reportedOccurrence && elapsed < reportedMs) return reportedMs;
    reportedOccurrence = occurrence;
    reportedMs = elapsed;
    return elapsed;
}

std::optional<uint32_t> CoreQueueSink::relativeElapsedMs(uint64_t occurrence, uint32_t coarseOrigin) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (occurrence != audibleSource) return {};
    const auto fitted = preciseElapsed && occurrence == preciseOccurrence ? preciseElapsed() : std::nullopt;
    const auto value = fitted ? fitted : coarseSpeakerElapsed();
    // An unanswered identity read cannot hold back a running fit or outage estimate.
    if (occurrence == heldStart && value == speakerElapsed) return 0;
    // A timer can run between speakerPosition and positionClock. The fitted
    // source still owns this origin while its callback is being replaced.
    const bool refreshing = !preciseElapsed && occurrence == preciseOccurrence;
    auto origin = coarseOrigin;
    const auto record = records.find(occurrence);
    if (record != records.end() && (record->second.seekPositionMs || fitted || refreshing ||
                                   occurrence == recoveredClockOccurrence))
        origin = record->second.seekPositionMs;
    if (!value) return {};
    return elapsedReport(occurrence, *value >= origin ? *value - origin : 0);
}
void CoreQueueSink::positionClock(uint64_t occurrence, std::function<std::optional<uint32_t>()> clock) {
    std::lock_guard<std::mutex> lock(mutex);
    // The fitted origin belongs to this play, including its coarse continuation.
    if (!occurrence && preciseOccurrence) {
        // A confirmed rewind between fits invalidates the outgoing origin.
        if (rendererRewound) reportedOccurrence = 0;
        else recoveredClockOccurrence = preciseOccurrence;
    }
    preciseOccurrence = occurrence;
    preciseElapsed = std::move(clock);
}
bool CoreQueueSink::isPaused() const {
    std::lock_guard<std::mutex> lock(mutex);
    return paused;
}
void CoreQueueSink::audibleEnd(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex);
    records.at(id).end = now();
}
void CoreQueueSink::recordLms(uint64_t id, QueueRecord::LmsSample sample) {
    std::lock_guard<std::mutex> lock(mutex);
    auto &r = records.at(id);
    if (sample.matches && !*sample.matches) {
        r.mismatchedSeconds += clockSpeed;
        if (mismatchSince < 0)
            mismatchSince = sample.stamp;
        r.mismatchRun = sample.stamp - mismatchSince;
        r.lmsMismatch = r.lmsMismatch || r.mismatchRun > 2;
    } else {
        r.mismatchRun = 0;
        mismatchSince = -1;
    }
    r.lms.push_back(std::move(sample));
}
void CoreQueueSink::advanceAudible(uint64_t frame) {
    std::lock_guard<std::mutex> lock(mutex);
    audibleFrame = std::max(audibleFrame, std::min(frame, submitted));
    if (prefixPending) {
        auto &r = records.at(audibleId);
        if (audibleFrame > r.first + r.prefixFrames) {
            prefixPending = false;
            r.audible = now();
            audibleSource = audibleId < UINT64_MAX / 2 ? audibleId : UINT64_MAX - audibleId;
            if (audibleId < UINT64_MAX / 2)
                audibleSignals.push_back({audibleId, r.first + r.prefixFrames});
        }
    }
    notifyProgress();
}
bool CoreQueueSink::awaitingPublication(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = records.find(id);
    return it != records.end() && !it->second.promised && it->second.publication == "pending";
}
std::optional<uint64_t> CoreQueueSink::committedItemFrames(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = records.find(id);
    if (it == records.end() || !it->second.promised)
        return std::nullopt;
    if (it->second.estimated) {
        uint64_t total = 0;
        for (const auto &p : records)
            if (p.first == id || p.second.parent == id) total += p.second.actual;
        return total;
    }
    const auto &r = it->second;
    return *r.promised - r.prefixFrames - (r.pairedFrom && r.seekPositionMs ? r.attachOffset - r.warmupFrames : 0);
}
bool CoreQueueSink::takeAudibleStart(yeney::AudibleStart &s) {
    std::lock_guard<std::mutex> lock(mutex);
    if (audibleSignals.empty())
        return false;
    s = audibleSignals.front();
    audibleSignals.pop_front();
    return true;
}
uint64_t CoreQueueSink::audibleOccurrence() const {
    std::lock_guard<std::mutex> lock(mutex);
    return audibleSource;
}
uint64_t CoreQueueSink::audibleFrames() const {
    std::lock_guard<std::mutex> lock(mutex);
    return audibleFrame;
}
bool CoreQueueSink::outputEmpty(uint64_t frame) const {
    std::lock_guard<std::mutex> lock(mutex);
    const auto audible = records.find(audibleId);
    if (speakerClock && audible != records.end() && audible->second.item) {
        try {
            // A paired producer may trail an app seek while its immutable WAV
            // already holds the audible audio. A precise playing observation
            // before the promised end also outranks a replacement producer's
            // temporary lag. Producer exhaustion is not renderer starvation.
            if (audible->second.item->contentLength() &&
                (audible->second.item->producedFrames() > speakerItemFrame ||
                 (speakerState == yeney::PlaybackState::Playing && audible->second.promised &&
                  speakerItemFrame < *audible->second.promised))) return false;
        } catch (const std::exception &) {
            // The room worker owns item cancellation and storage-fault handling.
        }
    }
    return audibleFrame >= frame;
}
void CoreQueueSink::pause() {
    std::lock_guard<std::mutex> lock(mutex);
    paused = true;
}
void CoreQueueSink::resume() {
    std::lock_guard<std::mutex> lock(mutex);
    paused = false;
}
void CoreQueueSink::stop() { pause(); }
void CoreQueueSink::flush() {
    const bool retainInterrupted = retainInterruptedFlush.exchange(false);
    const auto through = latestProducer.load();
    uint64_t retainedAudible;
    {
        std::lock_guard<std::mutex> lock(mutex);
        audibleSignals.clear();
        speakerStates.clear();
        speakerElapsed.reset();
        speakerState.reset();
        interruptedAudible = retainInterrupted ? (audibleId ? audibleId : interruptedAudible) : 0;
        retainedAudible = interruptedAudible;
        audibleId = 0;
        cachedReanchor = false;
        audibleSource = 0;
        prefixPending = false;
        mismatchSince = -1;
    }
    enqueue([this, retainInterrupted, through, retainedAudible] {
        std::vector<std::shared_ptr<Item>> items;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto &p : records) {
                const auto owner = p.second.parent ? p.second.parent :
                    p.first >= UINT64_MAX / 2 ? UINT64_MAX - p.first : p.first;
                // Boundary/estimate callbacks may publish future facts before
                // this job runs. A flush only owns producers admitted by q.
                if (owner > through) continue;
                if ((p.second.item || !p.second.estimated) && p.second.end < 0 && p.second.incomplete.empty())
                    p.second.incomplete = "flushed";
                if (p.second.item) items.push_back(p.second.item);
            }
            active = 0;
            freshRender = true;
            nextIndex = 0;
            descriptorOrder.clear();
        }
        for (auto &i : items) {
            if (retainInterrupted && retainedHistory) {
                std::lock_guard<std::mutex> lock(mutex);
                const auto reusable = std::any_of(records.begin(), records.end(), [&](const auto &entry) {
                    return entry.second.item == i && entry.second.sourceToken &&
                        (!entry.second.originMs || entry.first == retainedAudible) &&
                        entry.second.fault.empty() && entry.second.incomplete == "flushed";
                });
                if (reusable) {
                    i->park();
                    continue; // A new same-source producer can continue this immutable WAV.
                }
            }
            try {
                const auto length = i->contentLength();
                if (i->finished() || (length && i->producedFrames() == (*length - 44) / 6))
                    continue;
            } catch (const std::exception &) {
                continue;
            } // Already failed/cancelled.
            if (retainInterrupted && retainedHistory && i->producedFrames()) i->interrupt();
            else i->cancel("queue flushed");
        }
    });
}
} // namespace queue_audio
