// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <stdexcept>
#include <vector>
namespace upnp {
// A confirmed takeover cancels every remaining cleanup write.
struct CleanupSourceChanged : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct QueueSnapshot {
    uint32_t update = 0;
    std::vector<std::string> uris;
};
struct SavedQueue {
    std::string id, title;
    uint64_t created = 0;
};
struct QueueOwnershipIO {
    std::function<QueueSnapshot()> browse;
    std::function<bool(const std::string &)> owned; // optional exact room-controller identity
    std::function<std::vector<SavedQueue>()> playlists;
    std::function<std::string(const std::string &)> save;
    std::function<void()> prepareTransport;
    // Save and restore the active queue's policy with its crossfade setting.
    std::function<std::string()> playMode;
    std::function<void(const std::string &, const std::string &)> setPlayMode;
    std::function<bool()> crossfade;
    std::function<void(bool)> setCrossfade;
    std::function<void()> stop;
    std::function<void(uint32_t, unsigned, unsigned)> remove;
    std::function<void(const std::string &)> log;
};
// The serialized room controller supplies coordinator-fenced I/O. Exceptions
// stop acquisition. Release clears local state before independent cleanup steps.
class QueueOwnership {
    QueueOwnershipIO io;
    std::string session, savedPlayMode, requestedMode;
    bool held = false, restoring = false, savedCrossfade = false;
    bool cleanupStep(const std::function<void()> &step);
    void removeOwnedRows(const std::function<bool(const std::string &)> &cleanupOwns);
    bool owns(const std::string &) const;

public:
    QueueOwnership(QueueOwnershipIO, std::string session);
    // An empty title disables playlist backup.
    void acquire(const std::string &backupTitle, const std::string &mode = "NORMAL");
    // Follow LMS changes without polling or fighting the speaker app.
    void requestMode(const std::string &mode);
    void release(bool cleanup = true, std::function<bool(const std::string &)> cleanupOwns = {}, bool stop = false) noexcept;
    // A renderer returning to its existing queue requires no preparation or edits.
    void adopt() { held = restoring = true; }
    bool active() const { return held; }
};
} // namespace upnp
