// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_ownership.h"
#include <algorithm>
#include <chrono>
#include <exception>
#include <stdexcept>
namespace upnp {
QueueOwnership::QueueOwnership(QueueOwnershipIO callbacks, std::string token)
    : io(std::move(callbacks)), session(std::move(token)) {
    if (session.empty() ||
        session.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
            std::string::npos)
        throw std::invalid_argument("invalid queue ownership session");
}
bool QueueOwnership::owns(const std::string &uri) const {
    if (io.owned)
        return io.owned(uri);
    const auto scheme = uri.find("://");
    const auto path = scheme == std::string::npos ? 0 : uri.find('/', scheme + 3);
    return path != std::string::npos && uri.compare(path, 10 + session.size(), "/yeney/q/" + session + "/") == 0;
}
// Keep the initial mode for release across all subsequent LMS changes.
void QueueOwnership::requestMode(const std::string &mode) {
    if (savedPlayMode.empty() || requestedMode == mode) return;
    io.setPlayMode(requestedMode, mode);
    requestedMode = mode;
}
void QueueOwnership::acquire(const std::string &title, const std::string &mode) {
    if (held || restoring)
        throw std::logic_error("queue ownership already held");
    auto queue = io.browse();
    const bool foreign =
        std::any_of(queue.uris.begin(), queue.uris.end(), [&](const auto &u) { return !owns(u); });
    if (foreign && title.empty()) {
        io.log("queue backup skipped reason=setting-off rows=" + std::to_string(queue.uris.size()));
    } else if (foreign) {
        const auto started = std::chrono::steady_clock::now();
        const auto id = io.save(title);
        const auto answer = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        const auto saved = io.playlists();
        if (id.empty() || std::none_of(saved.begin(), saved.end(), [&](const auto &p) {
                return p.id == id && p.title == title;
            }))
            throw std::runtime_error("queue-backup-unverified");
        auto fresh = io.browse();
        if (fresh.update != queue.update || fresh.uris != queue.uris)
            throw std::runtime_error("queue-changed-during-backup");
        io.log("queue backup saved id=" + id + " title=" + title + " answer_ms=" + std::to_string(answer));
    }
    if (io.prepareTransport) io.prepareTransport();
    savedCrossfade = io.crossfade();
    restoring = true;
    savedPlayMode.clear();
    io.setCrossfade(false);
    // LMS already orders the rows. Leave an unreadable setting alone.
    if (io.playMode) {
        savedPlayMode = io.playMode();
        requestedMode = savedPlayMode;
        requestMode(mode);
    }
    // A single fenced removal preserves the verified backup. The callback must
    // reject stale UpdateID, and must never substitute RemoveAll on conflict.
    if (!queue.uris.empty())
        io.remove(queue.update, 1, queue.uris.size());
    held = true;
}
void QueueOwnership::release(bool cleanup, std::function<bool(const std::string &)> cleanupOwns, bool stop) noexcept {
    const bool removeOwned = held, restore = restoring, crossfade = savedCrossfade;
    // Local ownership ends before any fallible speaker I/O, including partial acquisition.
    held = restoring = false;
    if (!cleanup) return;
    try {
        if (stop && io.stop) io.stop();
        if (removeOwned) {
            auto queue = io.browse();
            auto remaining = queue.uris.size();
            const auto owned = [&](const auto &uri) { return cleanupOwns ? cleanupOwns(uri) : owns(uri); };
            for (;;) {
                size_t last = queue.uris.size();
                while (last && !owned(queue.uris[last - 1])) --last;
                if (!last) break;
                size_t first = last - 1;
                while (first && owned(queue.uris[first - 1])) --first;
                if (!remaining--) throw std::runtime_error("queue-release-did-not-converge");
                io.remove(queue.update, first + 1, last - first);
                queue = io.browse();
            }
        }
        if (restore) io.setCrossfade(crossfade);
        // Read at release only. Another controller may have changed the setting.
        if (restore && !savedPlayMode.empty()) {
            const auto mode = io.playMode();
            if (!mode.empty() && mode != savedPlayMode) io.setPlayMode(mode, savedPlayMode);
        }
    } catch (const std::exception &e) {
        // A refusal also terminates the cleanup plan: never try another write.
        const std::string error = e.what();
        const bool refusal = error.find("fault=7") != std::string::npos;
        try { io.log(error.rfind("crossfade restore skipped: ", 0) == 0 ? error : std::string("cleanup ") + (refusal ? "transport no longer ours: " : "failed: ") + error); }
        catch (...) {}
    } catch (...) {
        try { io.log("cleanup failed: unknown error"); } catch (...) {}
    }
}
} // namespace upnp
