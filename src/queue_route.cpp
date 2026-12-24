// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_route.h"
#include "wav_writer.h"
#include "flac_writer.h"
#include <set>
#include <cstdio>
#include <utility>
namespace queue_audio {
namespace {
bool token(const std::string &s) {
    return !s.empty() &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
               std::string::npos;
}
} // namespace
struct Route::State {
    const std::string room, session;
    const Pacing pacing = Pacing::environment();
    const Format format;
    std::mutex mutex;
    struct Wire {
        std::mutex mutex;
        bool decided = false, retained = false, uncertain = false;
        uint64_t length = 0;
        uint32_t gain = 0;
        std::shared_ptr<PackedSlot> packed;
        std::optional<PackedIdentity> promise;
        std::optional<size_t> distance;
        bool rejected = false, plain = false;
        std::atomic<bool> retired{false};
    };
    struct Entry {
        uint64_t epoch, revision;
        Format format;
        unsigned bits;
        std::shared_ptr<Item> item;
        Resolver resolve;
        Ready ready;
        PackedMismatch mismatch;
        std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    };
    std::map<std::string, Entry> entries;
    std::set<uint64_t> revoked;
    std::string speakerAddress;
    std::function<void()> activity;
    State(std::string room, std::string session, Format format)
        : room(std::move(room)), session(std::move(session)), format(format) {}
};
Route::Route(std::string r, std::string s, Format format) {
    if (r.empty() || !token(s))
        throw std::invalid_argument("invalid queue route owner");
    state = std::make_shared<State>(std::move(r), std::move(s), format);
    state->pacing.log();
}
bool Route::flacEnabled() const { return state->format != Format::Wav; }
bool Route::canPack(Format rowFormat) const {
    return state->format == Format::FlacPacked && rowFormat == Format::Flac;
}
Format Route::formatFor(PromiseKind kind, unsigned rate) const {
    return flacEnabled() && kind == PromiseKind::Exact && FlacLayout::supportsRate(rate) ? Format::Flac : Format::Wav;
}
unsigned Route::bitsFor(const Descriptor &description) const {
    return formatFor(description.kind, description.rate) == Format::Flac ? description.bits : 24;
}
void Route::registerWith(upnp::StreamServer &server, std::string address, std::function<void()> activity) {
    state->speakerAddress = std::move(address);
    state->activity = std::move(activity);
    // Each connection retains room state, even if the controller is released.
    // Revocation fences new readers while existing readers retain their asset.
    server.registerStream("queue", "/yeney/q/", "YeneY queue", "audio/wav", "",
                          [held = state](upnp::StreamRequest &r) { return serve(held, r); });
}
std::string Route::publish(const std::string &owner, uint64_t epoch, uint64_t revision,
                           const std::shared_ptr<Item> &item, Resolver resolve) {
    if (owner != state->room || !item || item->room() != state->room || !item->contentLength() ||
        !token(item->descriptor().occurrence))
        throw std::invalid_argument("queue route ownership or unpublished item");
    const auto id = item->descriptor().occurrence;
    const auto key = std::to_string(epoch) + "/" + std::to_string(revision) + "/" + id;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->revoked.count(epoch))
        throw std::logic_error("queue epoch revoked");
    const bool lazy = bool(resolve);
    const auto format = formatFor(item->descriptor().kind, item->descriptor().rate);
    auto inserted = state->entries.emplace(key, State::Entry{epoch, revision, format, bitsFor(item->descriptor()), item, std::move(resolve), {}, {}});
    if (!inserted.second && (inserted.first->second.item != item || lazy || inserted.first->second.resolve))
        throw std::logic_error("immutable queue URL reused");
    return "/yeney/q/" + state->session + "/" + std::to_string(epoch) + "/" +
           std::to_string(revision) + "/" + id + formatExtension(format);
}
std::string Route::publishDeferred(uint64_t epoch, const std::string &identity, Resolver resolve, Ready ready, PromiseKind kind, unsigned bits, unsigned rate, PackedMismatch mismatch) {
    if (!token(identity) || !resolve) throw std::invalid_argument("invalid deferred route");
    const auto key = std::to_string(epoch) + "/1/" + identity;
    const auto format = formatFor(kind, rate);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->revoked.count(epoch) || !state->entries.emplace(key, State::Entry{epoch, 1, format, format == Format::Flac ? bits : 24, {}, std::move(resolve), std::move(ready), std::move(mismatch)}).second)
        throw std::logic_error("deferred route reused");
    return "/yeney/q/" + state->session + "/" + std::to_string(epoch) + "/1/" + identity + formatExtension(format);
}
void Route::revoke(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->revoked.insert(epoch);
    for (auto i = state->entries.begin(); i != state->entries.end();) {
        if (i->second.epoch == epoch) {
            i->second.wire->retired = true;
            i = state->entries.erase(i);
        }
        else
            ++i;
    }
}
void Route::retain(const std::string &uri, bool uncertainOrigin) {
    const auto prefix = "/yeney/q/" + state->session + "/";
    const auto first = uri.find(prefix);
    const auto last = uri.rfind('.');
    if (first == std::string::npos || last == std::string::npos || last <= first + prefix.size()) return;
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto entry = state->entries.find(uri.substr(first + prefix.size(), last - first - prefix.size()));
    if (entry == state->entries.end()) return;
    auto &wire = *entry->second.wire;
    std::lock_guard<std::mutex> guard(wire.mutex);
    wire.retained = wire.decided;
    wire.uncertain |= uncertainOrigin && wire.decided;
}
void Route::retire(const std::string &uri) {
    const auto prefix = "/yeney/q/" + state->session + "/";
    const auto first = uri.find(prefix);
    const auto last = uri.rfind('.');
    if (first == std::string::npos || last == std::string::npos || last <= first + prefix.size()) return;
    std::lock_guard<std::mutex> lock(state->mutex);
    auto entry = state->entries.find(uri.substr(first + prefix.size(), last - first - prefix.size()));
    if (entry != state->entries.end()) {
        entry->second.wire->retired = true;
        state->entries.erase(entry);
    }
}
void Route::setPackedDistance(const std::string &uri, const std::shared_ptr<Item> &item,
                              std::optional<size_t> distance) {
    if (state->format != Format::FlacPacked) return;
    if (item) item->setPackedDistance(distance);
    const auto prefix = "/yeney/q/" + state->session + "/";
    const auto first = uri.find(prefix);
    const auto last = uri.rfind('.');
    if (first == std::string::npos || last == std::string::npos || last <= first + prefix.size()) return;
    std::shared_ptr<State::Wire> wire;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        const auto i = state->entries.find(uri.substr(first + prefix.size(), last - first - prefix.size()));
        if (i == state->entries.end()) return;
        wire = i->second.wire;
    }
    std::lock_guard<std::mutex> lock(wire->mutex);
    wire->distance = distance;
    if (wire->packed) wire->packed->setDistance(distance);
}

bool Route::serve(upnp::StreamRequest &r) { return serve(state, r); }
bool Route::serve(const std::shared_ptr<State> &state, upnp::StreamRequest &r) {
    if (r.path().compare(0, 9, "/yeney/q/") != 0)
        return false;
    std::shared_ptr<Item> item;
    Resolver resolve;
    PackedMismatch mismatch;
    bool audioPinned = false;
    bool rowManaged = false;
    const auto path = r.path();
    const auto prefix = "/yeney/q/" + state->session + "/";
    std::string key;
    Format format = Format::Wav;
    unsigned bits = 24;
    std::shared_ptr<State::Wire> wire;
    const auto dot = path.rfind('.');
    if (path.compare(0, prefix.size(), prefix) == 0 && dot != std::string::npos && dot >= prefix.size())
        key = path.substr(prefix.size(), dot - prefix.size());
    if (!key.empty()) {
        std::lock_guard<std::mutex> lock(state->mutex);
        auto i = state->entries.find(key);
        if (i != state->entries.end() && path.compare(dot, std::string::npos, formatExtension(i->second.format)) == 0) {
            format = i->second.format;
            bits = i->second.bits;
            wire = i->second.wire;
            if (state->activity && r.peerAddress() == state->speakerAddress &&
                (r.method() == upnp::StreamRequest::Method::Get || r.method() == upnp::StreamRequest::Method::Head))
                state->activity();
            item = i->second.item;
            resolve = i->second.resolve;
            mismatch = i->second.mismatch;
            rowManaged = bool(i->second.ready);
            if (!item && i->second.ready) {
                const bool audio = r.method() == upnp::StreamRequest::Method::Get;
                item = i->second.ready(audio);
                audioPinned = item && audio;
                if (audioPinned) resolve = {};
            }
        }
    }
    const auto began = std::chrono::steady_clock::now();
    if (wire && r.method() == upnp::StreamRequest::Method::Head) {
        std::optional<PackedIdentity> promise;
        {
            std::lock_guard<std::mutex> lock(wire->mutex);
            if (wire->promise && (!item || !wire->packed->open())) promise = wire->promise;
        }
        if (promise) {
            try {
                const auto range = wavRange(r.header("Range"), promise->size);
                auto headers = std::string(range.partial ? "HTTP/1.1 206 Partial Content" : "HTTP/1.1 200 OK") +
                    "\r\nContent-Type: audio/flac\r\nContent-Length: " +
                    std::to_string(range.last - range.first + 1) +
                    "\r\nAccept-Ranges: bytes\r\nConnection: close";
                if (range.partial)
                    headers += "\r\nContent-Range: bytes " + std::to_string(range.first) + "-" +
                        std::to_string(range.last) + "/" + std::to_string(promise->size);
                headers += "\r\n\r\n";
                r.send(headers.data(), headers.size());
            } catch (const std::exception &) {
                const auto headers = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" +
                    std::to_string(promise->size) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                r.send(headers.data(), headers.size());
            }
            return true;
        }
    }
    if (!item && resolve) {
        // Validate probes before enrolling a PCM reader. Bounds are checked
        // against the natural declaration once it is available.
        if (r.method() != upnp::StreamRequest::Method::Get) { r.reply(503); return true; }
        try {
            std::lock_guard<std::mutex> lock(wire->mutex);
            const auto range = wavRange(r.header("Range"), wire->retained ? wire->length : UINT64_MAX);
            if (range.last < (format == Format::Flac ? FlacLayout::headerSize : 44) ||
                (range.first && !wire->retained)) { r.reply(503); return true; }
        } catch (const std::exception &) { r.reply(416); return true; }
        try { item = resolve(r); } catch (const std::exception &) { }
        if (!item || r.aborted() || r.peerClosed()) { r.disconnect(); return true; }
        resolve = {};
        audioPinned = rowManaged;
    }
    if (!item) {
        std::printf("yeney: queue HTTP method=%s item=unknown range=unavailable status=404 content_length=0 produced_bytes=0 served_bytes=0 end=complete\n",
                    r.method() == upnp::StreamRequest::Method::Get ? "GET" :
                    r.method() == upnp::StreamRequest::Method::Head ? "HEAD" : "OTHER");
        r.reply(404);
        return true;
    }
    if ((format == Format::Flac && (item->descriptor().kind != PromiseKind::Exact || !FlacLayout::supportsRate(item->descriptor().rate))) ||
        (bits == 16 && item->descriptor().bits != 16)) {
        r.disconnect();
        return true;
    }
    std::shared_ptr<const PackedFlac> packed;
    const std::atomic<bool> *retired = nullptr;
    const bool head = r.method() == upnp::StreamRequest::Method::Head;
    if (wire && (head || r.method() == upnp::StreamRequest::Method::Get) &&
        !r.aborted() && !r.peerClosed() && item->contentLength()) {
        std::unique_lock<std::mutex> lock(wire->mutex);
        if (!wire->decided) {
            const auto ready = item->wireState(bits, true);
            const auto &description = item->descriptor();
            const char *reason;
            if (description.kind != PromiseKind::Exact) reason = "uncertain";
            else if (state->format == Format::Wav || state->format == Format::Flac) reason = "setting";
            else if (format != Format::Flac) reason = "rate";
            else if (!ready.produced) reason = "not-produced";
            else if (ready.status == Item::PackStatus::Refused) reason = packFailureReason(ready.failure);
            else if (ready.status == Item::PackStatus::Waiting || ready.status == Item::PackStatus::Running)
                reason = "packing";
            else if (!ready.copy) reason = "released";
            else {
                reason = "ready";
                packed = ready.copy;
                wire->packed = ready.slot;
                wire->promise = packed->identity();
            }
            wire->length = packed ? packed->size() : rowLength(format, (*item->contentLength() - 44) / 6, description.rate, bits);
            wire->gain = description.gain;
            wire->uncertain = description.mixed;
            wire->decided = true;
            // Bind eligibility to the same decision that fixes the wire form.
            const char *second = packed ? "packed" : format != Format::Flac ? "wav" :
                description.kind != PromiseKind::Exact ? "uncertain" : description.secondReason;
            wire->plain = !packed && format == Format::Flac && description.second;
            // Only a published fixed wire can seek beyond stored PCM.
            if (wire->plain) description.second->fixed = true;
            std::printf("yeney: queue second eligibility occurrence=%s reason=%s\n",
                        description.occurrence.c_str(), second);
            std::printf("yeney: queue row form occurrence=%s pack=%s reason=%s produced_ms=%lld packed_ms=%lld request=%s\n",
                description.occurrence.c_str(), wire->packed ? "packed" : "fixed", reason,
                static_cast<long long>(ready.producedMs), static_cast<long long>(ready.packedMs), head ? "HEAD" : "GET");
        }
        if (wire->plain) retired = &wire->retired;
        if (wire->retained && !wire->promise &&
            (wire->uncertain || item->descriptor().mixed || wire->gain != item->descriptor().gain)) {
            std::printf("yeney: queue return refused reason=fixed-render-changed\n");
            r.reply(404);
            return true;
        }
        if (wire->promise && !packed) {
            if (!wire->rejected) packed = wire->packed->open();
            if (!packed && !wire->rejected) {
                // No response bytes are sent until the entire file matches.
                const auto promise = *wire->promise;
                lock.unlock();
                const auto remade = item->waitForPacked(bits, began + std::chrono::seconds(15),
                    [&] { return r.aborted() || r.peerClosed(); });
                lock.lock();
                if (remade && !wire->rejected && !wire->packed->open()) {
                    const bool same = promise == remade->identity();
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - began).count();
                    const auto result = same ? "same" : remade->size() == promise.size ? "checksum" : "length";
                    std::printf("yeney: queue packed remade occurrence=%s bits=%u result=%s wait_ms=%lld\n",
                        item->descriptor().occurrence.c_str(), bits, result, static_cast<long long>(ms));
                    if (same) {
                        const auto ready = item->wireState(bits, true);
                        wire->packed = ready.slot;
                        wire->packed->setDistance(wire->distance);
                    } else {
                        wire->rejected = true;
                        lock.unlock();
                        if (mismatch) {
                            std::lock_guard<std::mutex> routeLock(state->mutex);
                            auto registered = state->entries.find(key);
                            if (registered != state->entries.end() && registered->second.wire == wire)
                                mismatch();
                        }
                        r.disconnect();
                        return true;
                    }
                }
                if (!wire->rejected) packed = wire->packed->open();
            }
            if (!packed) {
                r.disconnect();
                return true;
            }
        }
    }
    return serveRow(r, item, format, std::chrono::seconds(15), std::move(resolve), audioPinned,
                    state->pacing, bits, std::move(packed), retired, began);
}
} // namespace queue_audio
