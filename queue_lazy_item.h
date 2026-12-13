// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_item_store.h"
#include "upnp/stream_server.h"
#include <condition_variable>
#include <algorithm>
#include <functional>
#include <mutex>

namespace queue_audio {
// A lazy route has an optional immutable WAV declaration and a separate
// producer. Deferred routes publish the natural declaration only after binding. Selection is queued exactly once; neither HTTP nor HEAD executes
// an LMS command. The room callback must only enqueue work and return promptly.
class LazyItem {
    struct WavDeclaration {
        std::string room;
        uint32_t rate;
        PromiseKind kind;
        std::optional<uint64_t> length;
    };
    std::optional<WavDeclaration> declaration;
    std::shared_ptr<Item> produced;
    uint64_t publishedOccurrence = 0;
    std::function<void()> activate;
    const std::shared_ptr<std::mutex> mutex;
    std::condition_variable changed;
    bool requested = false, cancelled = false, activationClaimed = false;
    unsigned refusals = 0;
    unsigned issuedCommands = 0;
    unsigned packedDepth = 0;
    std::vector<upnp::StreamRequest *> readers;

    void checkDeclaration(const std::shared_ptr<Item> &item, const char *error) const {
        if (!item || (declaration && (item->room() != declaration->room ||
            item->descriptor().rate != declaration->rate ||
            item->descriptor().kind != declaration->kind ||
            item->contentLength() != declaration->length)))
            throw DeclarationMismatch(error);
    }

    void sealDeclaration(const Item &item) {
        if (!declaration)
            declaration.emplace(WavDeclaration{item.room(), item.descriptor().rate,
                item.descriptor().kind, item.contentLength()});
    }

    void discardBinding() {
        produced.reset();
        publishedOccurrence = 0;
        requested = cancelled = activationClaimed = false;
        issuedCommands = 0;
    }
public:
    class DeclarationMismatch : public std::invalid_argument {
    public:
        using std::invalid_argument::invalid_argument;
    };

    LazyItem(std::shared_ptr<Item> declared, std::function<void()> enqueue, bool deferred = false,
             std::shared_ptr<std::mutex> ownerMutex = std::make_shared<std::mutex>())
        : activate(std::move(enqueue)), mutex(std::move(ownerMutex)) {
        if (declared) sealDeclaration(*declared);
        if ((!deferred && (!declaration || !declaration->length)) || !activate)
            throw std::invalid_argument("lazy item needs an immutable declaration and selector");
    }
    // The room worker must claim immediately before an LMS mutation. Enqueueing
    // from HTTP alone is not authority: the request may have left meanwhile.
    bool claimActivation() {
        std::lock_guard<std::mutex> lock(*mutex);
        if (cancelled || produced || !requested || readers.empty() || activationClaimed) return false;
        const bool connected = std::any_of(readers.begin(), readers.end(), [](auto *request) {
            return !request->aborted() && !request->peerClosed();
        });
        if (!connected) {
            cancelled = true;
            changed.notify_all();
            return false;
        }
        activationClaimed = true;
        return true;
    }
    void setPackedDepth(unsigned depth) {
        std::lock_guard<std::mutex> lock(*mutex);
        packedDepth = depth;
    }
    bool publish(std::shared_ptr<Item> item, uint64_t occurrence = 0) {
        std::lock_guard<std::mutex> lock(*mutex);
        checkDeclaration(item, "lazy producer differs from declared WAV");
        if (cancelled) return false; // late producer cannot resurrect an abandoned window
        if (produced && produced != item) throw std::logic_error("lazy producer already bound");
        sealDeclaration(*item);
        if (packedDepth) item->setPackedDepth(packedDepth);
        produced = std::move(item);
        publishedOccurrence = occurrence;
        changed.notify_all();
        return true;
    }
    void reset(const std::shared_ptr<Item> &expected, std::optional<uint64_t> occurrence = {}) {
        std::lock_guard<std::mutex> lock(*mutex);
        // HTTP may already have observed eviction and queued a new activation.
        // Retire only the binding the room observed, never that newer request.
        if (produced != expected || (occurrence && publishedOccurrence != *occurrence)) return;
        discardBinding();
        changed.notify_all();
    }
    bool replace(const std::shared_ptr<Item> &expected, uint64_t expectedOccurrence,
                 std::shared_ptr<Item> item, uint64_t occurrence) {
        std::lock_guard<std::mutex> lock(*mutex);
        if (produced && (produced != expected || publishedOccurrence != expectedOccurrence)) return false;
        checkDeclaration(item, "replacement differs from immutable WAV");
        sealDeclaration(*item);
        if (packedDepth) item->setPackedDepth(packedDepth);
        produced = std::move(item);
        publishedOccurrence = occurrence;
        cancelled = false;
        changed.notify_all();
        return true;
    }

    void alias(const std::shared_ptr<Item> &expected, uint64_t prior, uint64_t occurrence) {
        std::lock_guard<std::mutex> lock(*mutex);
        if (produced == expected && publishedOccurrence == prior)
            publishedOccurrence = occurrence;
    }
    std::shared_ptr<Item> ready() {
        std::lock_guard<std::mutex> lock(*mutex);
        return cancelled || (produced && produced->evicted()) ? nullptr : produced;
    }
    std::shared_ptr<Item> readyAudio() {
        std::lock_guard<std::mutex> lock(*mutex);
        return cancelled ? nullptr : Item::retainAudio(produced);
    }
    bool abandoned() {
        std::lock_guard<std::mutex> lock(*mutex);
        return cancelled;
    }
    bool waiting() {
        std::lock_guard<std::mutex> lock(*mutex);
        return !cancelled && !produced && !readers.empty();
    }
    unsigned commandCount() {
        std::lock_guard<std::mutex> lock(*mutex);
        return issuedCommands;
    }
    void commandIssued() {
        std::lock_guard<std::mutex> lock(*mutex);
        ++issuedCommands;
    }
    void refuse() {
        std::lock_guard<std::mutex> lock(*mutex);
        ++refusals;
        discardBinding();
        changed.notify_all();
    }
    void cancel() {
        std::lock_guard<std::mutex> lock(*mutex);
        cancelled = true;
        changed.notify_all();
    }
    std::shared_ptr<Item> resolve(upnp::StreamRequest &request,
                                 std::chrono::milliseconds budget = std::chrono::seconds(15)) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        std::unique_lock<std::mutex> lock(*mutex);
        if (produced && produced->evicted()) discardBinding();
        if (cancelled || request.aborted() || request.peerClosed()) return {};
        const auto attempt = refusals;
        readers.push_back(&request);
        // Every exit, including an exception from enqueue, releases its claim.
        // A surviving concurrent range reader keeps the same activation alive.
        struct ReaderLease {
            LazyItem &owner;
            std::unique_lock<std::mutex> &lock;
            upnp::StreamRequest *request;
            unsigned attempt;
            ~ReaderLease() {
                if (!lock.owns_lock()) lock.lock();
                owner.readers.erase(std::find(owner.readers.begin(), owner.readers.end(), request));
                if (attempt == owner.refusals && owner.readers.empty() && !owner.produced) {
                    owner.cancelled = true;
                    owner.changed.notify_all();
                }
            }
        } lease{*this, lock, &request, attempt};
        while (!cancelled && !request.aborted() && !request.peerClosed()) {
            if (attempt != refusals) {
                lock.unlock();
                request.reply(404);
                return {};
            }
            if (produced) {
                // Acquire under the store's eviction lock before returning an
                // admitted HTTP entity. A plain shared_ptr only keeps metadata.
                if (auto retained = Item::retainAudio(produced)) return retained;
                discardBinding();
            }
            if (std::chrono::steady_clock::now() >= deadline) return {};
            if (!requested) {
                requested = true;
                lock.unlock();
                try { activate(); }
                catch (...) { cancel(); throw; }
                lock.lock();
                continue;
            }
            changed.wait_until(lock, std::min(deadline,
                std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
        }
        return {};
    }
};
} // namespace queue_audio
