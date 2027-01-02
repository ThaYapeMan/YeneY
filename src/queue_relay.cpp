// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
#include "wav_writer.h"
namespace bridge {
namespace {
struct TransportChanged {};
// Allow a speaker to recover from a short radio interruption. End the room
// only after 20 s without any evidence that it can still communicate.
constexpr auto speakerUnreachableAfter = std::chrono::seconds(20);
}
std::chrono::milliseconds QueueRoom::Impl::speakerSilence() const {
    auto last = Clock::time_point(Clock::duration(lastSpeakerLife->load()));
    last = std::max(last, speaker->lastRoomAnswer());
    if (last == Clock::time_point{}) last = firstUnanswered;
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - last);
}
unsigned QueueRoom::Impl::speakerReadDeadline(unsigned timeout) {
    readStarted = Clock::now();
    // A lost poll after Pause must not add its waiting time to the latched position.
    if (!releasing && started) queue.extrapolateSpeakerClock(expectedState != "PAUSED");
    if (!unansweredReads) return timeout;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(speakerUnreachableAfter) - speakerSilence();
    return unsigned(std::clamp<int64_t>(remaining.count(), 1, timeout));
}
void QueueRoom::Impl::waitForSpeakerRead(const upnp::QueueReadUnanswered &error) {
    // Release needs the same evidence even when shutdown initiated it.
    if (++unansweredReads == 1) {
        firstUnanswered = readStarted;
        logQueue("speaker silent action=" + error.action + " error=" + error.what());
    }
    if (speakerSilence() >= speakerUnreachableAfter) throw SpeakerUnreachable{};
    publish();
    const auto backoff = std::chrono::milliseconds(250 * (1u << std::min(unansweredReads - 1, 2u)));
    const auto timeLeft = speakerUnreachableAfter - speakerSilence();
    std::unique_lock<std::mutex> lock(mutex);
    if (changed.wait_for(lock, std::min(Clock::duration(backoff), Clock::duration(timeLeft)), [this] { return closing && !releasing; }))
        throw QueueRoomClosing{};
    if (speakerSilence() >= speakerUnreachableAfter) throw SpeakerUnreachable{};
}
void QueueRoom::Impl::speakerAnswered() {
    const auto now = Clock::now();
    speakerActivity()();
    // A transport reply alone cannot correct an extrapolated position.
    queue.speakerReadAnswered();
    if (!unansweredReads) return;
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - firstUnanswered).count();
    logQueue("speaker answering silent_ms=" + std::to_string(duration) + " unanswered=" + std::to_string(unansweredReads));
    unansweredReads = 0;
    recoveredSpeakerPosition = true;
    publish();
}
void QueueRoom::Impl::fastPoll() {
    fastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    nextPoll = {};
}
// Both edits and transport require positive evidence before another attempt.
bool QueueRoom::Impl::confirmed(const std::string &kind, const std::string &action, unsigned misses, Outcome outcome) {
    const auto detail = " action=" + action + " count=" + std::to_string(misses);
    logQueue(kind + " unanswered" + detail + " applied=" + (outcome == Outcome::Applied ? "yes" : "unconfirmed"));
    if (outcome == Outcome::Applied) return true;
    if (kind == "transport" && outcome == Outcome::Changed) throw TransportChanged{};
    if (misses == 3) throw std::runtime_error("queue-" + kind + "-unanswered" + detail);
    if (outcome == Outcome::Changed) throw std::runtime_error("queue changed during unanswered edit" + detail);
    return false;
}

// REL_TIME is a whole-second position, possibly already advancing at readback.
static int64_t secondsAt(const std::string &text) {
    unsigned h, m, s;
    char extra;
    if (std::sscanf(text.c_str(), "%u:%u:%u%c", &h, &m, &s, &extra) != 3 || m >= 60 || s >= 60)
        return -1;
    return h * 3600LL + m * 60 + s;
}

// Read position and source for edit echoes, plus playback state for transport.
// Release uses the same ordinary queries. Its allowlist applies to cleanup writes.
QueueRoom::Impl::Transport QueueRoom::Impl::readTransport(bool includeState) {
    const auto stamp = Clock::now();
    const auto position = coordinator.transport("GetPositionInfo", {{"InstanceID", "0"}}).response;
    const auto media = coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response;
    auto playback = state == "PAUSED" ? std::string("PAUSED_PLAYBACK") : state;
    if (includeState)
        playback = coordinator.transport("GetTransportInfo", {{"InstanceID", "0"}}).response.value("CurrentTransportState");
    return {media.value("CurrentURI"), playback, position.value("Track"), position.value("TrackURI"),
            position.value("RelTime"), media.value("NrTracks"), stamp};
}

// A first Seek follows the verified insertion into the empty room queue.
// For live moves use the last observed position on the owned layout. Read
// afresh if a preceding seek invalidated it or an edit moved the current row.
QueueRoom::Impl::Transport QueueRoom::Impl::selectionPosition() {
    const auto source = "x-rincon-queue:" + room.uuid + "#0";
    const auto &rows = rowOwner.layout();
    const auto count = std::to_string(rows.size());
    if (!started)
        return {source, "STOPPED", "0", "", "00:00:00", count, Clock::now()};
    if (!cachedPosition.empty() && cachedMedia.at("AVTransportURI") == source &&
        cachedTransport.at("TransportState") == "PLAYING" && state == "PLAYING") {
        const auto &uri = cachedPosition.at("CurrentTrackURI");
        const auto &track = cachedPosition.at("CurrentTrack");
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto &entry) { return entry.uri == uri; });
        if (row != rows.end() && track == std::to_string(row - rows.begin() + 1))
            return {source, state, track, uri, cachedPosition.at("RelativeTimePosition"), count, cachedPositionAt};
    }
    return readTransport(true);
}

// Compare transport goals separately from the old state. Never repeat a seek
// just because the renderer clock advanced during the missing response.
QueueRoom::Impl::Outcome QueueRoom::Impl::transportOutcome(const std::string &name, const upnp::SoapArguments &args,
                                          const Transport &before, const Transport &now, Clock::time_point sent) const {
    std::string unit, target;
    for (const auto &arg : args) {
        if (arg.first == "Unit") unit = arg.second;
        if (arg.first == "Target" || arg.first == "CurrentURI") target = arg.second;
    }
    if (name == "SetAVTransportURI" && now.source == target) return Outcome::Applied;
    if (now.source != before.source || now.count != before.count) return Outcome::Changed;
    if (unit == "TRACK_NR" && now.track == target) return Outcome::Applied;
    if (before.uri != now.uri || before.track != now.track) return Outcome::Changed;
    if ((name == "Play" && now.state == "PLAYING") ||
        (name == "Pause" && now.state == "PAUSED_PLAYBACK")) return Outcome::Applied;
    if (name != "SetAVTransportURI" && (before.state != now.state || now.state.empty()))
        return Outcome::Changed;
    if (unit == "REL_TIME" || before.time != now.time) {
        const auto position = secondsAt(now.time);
        const auto matches = [&](int64_t start, Clock::time_point stamp) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now.stamp - stamp).count();
            return start >= 0 && position >= start &&
                position <= start + (now.state == "PLAYING" ? elapsed + 1 : 0);
        };
        if (unit == "REL_TIME" && matches(secondsAt(target), sent)) return Outcome::Applied;
        if (!matches(secondsAt(before.time), before.stamp)) return Outcome::Changed;
    }
    return Outcome::Unchanged;
}

// Read back only these transport commands. Keep the usual coordinator fence
// on every attempt, and isolate read recovery from the preceding write.
upnp::SoapResult QueueRoom::Impl::confirmTransport(const std::string &name, const upnp::SoapArguments &args,
                                                   Transport before) {
    for (unsigned misses = 1; ; ++misses) {
        const auto sent = Clock::now();
        try {
            return coordinator.patientRead([&] { return coordinator.transport(name, args); });
        } catch (const upnp::QueueWriteUnanswered &) {
            const auto now = coordinator.patientRead([&] { return readTransport(true); });
            if (confirmed("transport", name, misses, transportOutcome(name, args, before, now, sent))) {
                upnp::SoapResult result;
                result.ok = true;
                return result;
            }
            if (speaker->speaker().coordinator != room.name ||
                (started && !speakerChanges->foreignTransport("x-rincon-queue:" + room.uuid + "#0").empty()))
                throw TransportChanged{};
            before = now;
        }
    }
}

// Re-enter the fenced edit only when a patient Browse still proves its precondition.
// A different queue belongs to neither outcome and must never receive the old ordinal.
void QueueRoom::Impl::confirmEdit(const upnp::QueueSnapshot &before, unsigned first, unsigned removed,
                                  const std::vector<std::string> &added, const std::function<void()> &write) {
    for (unsigned misses = 1; ; ++misses) {
        try {
            write();
            return;
        } catch (const upnp::QueueWriteUnanswered &e) {
            const auto fresh = coordinator.browse();
            const auto offset = first ? first - 1 : before.uris.size();
            auto expected = before.uris;
            if (offset > expected.size() || removed > expected.size() - offset)
                throw std::logic_error("queue edit outside snapshot");
            expected.erase(expected.begin() + offset, expected.begin() + offset + removed);
            expected.insert(expected.begin() + offset, added.begin(), added.end());
            const bool applied = fresh.uris == expected && fresh.update != before.update;
            const bool same = fresh.uris == before.uris && fresh.update == before.update;
            // Accept a confirmed edit even on the last allowed attempt.
            if (confirmed("edit", e.what(), misses, applied ? Outcome::Applied :
                          same ? Outcome::Unchanged : Outcome::Changed)) {
                ++queueEdits;
                return;
            }
        }
    }
}

// Single adds return no revision. Verify the prefix before planning the next fallback add.
void QueueRoom::Impl::advancePrefix(upnp::QueueSnapshot &before, unsigned ordinal, const std::string &uri) {
    before.uris.insert(before.uris.begin() + ordinal - 1, uri);
    auto fresh = coordinator.browse();
    if (fresh.uris != before.uris || fresh.update == before.update)
        throw std::runtime_error("queue window insertion unconfirmed");
    before = std::move(fresh);
}

// Single appends, window inserts and continuations share the same acknowledgement check.
void QueueRoom::Impl::enqueue(const upnp::QueueSnapshot &before, unsigned first, const std::string &uri,
                              const std::string &didl, const char *failure) {
    confirmEdit(before, first, 0, {uri}, [&] {
        if (actions.add(uri, didl, first).response.value("NumTracksAdded") != "1")
            throw std::runtime_error(failure);
    });
}

// The pre-switch refusal exception applies only to initial admission.
void QueueRoom::Impl::setCrossfade(bool value) {
    try {
        actions.crossfade(value);
    } catch (const std::exception &e) {
        const std::string error = e.what();
        if (queueSelectedForAdmission || error.find("fault=7") == std::string::npos)
            throw;
        // A setting was refused before our first switch, possibly after a source race.
        actions.selectQueue(room.uuid);
        if (coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response.value("CurrentURI") !=
            "x-rincon-queue:" + room.uuid + "#0")
            throw std::runtime_error("queue-transport-switch-unconfirmed");
        queueSelectedForAdmission = true;
        logQueue("admission retry after confirmed queue switch: " + error);
        actions.crossfade(value); // Exactly one retry; a post-switch failure faults the room.
    }
    if (actions.crossfade().response.value("CrossfadeMode") != (value ? "1" : "0"))
        throw std::runtime_error("queue-crossfade-unconfirmed");
}

// A binary setting permits a repeat only after observing the opposite value.
void QueueRoom::Impl::restoreCrossfade(bool value) {
    for (unsigned misses = 1; ; ++misses) {
        bool missing = false;
        try { actions.crossfade(value); }
        catch (const upnp::QueueWriteUnanswered &) { missing = true; }
        const auto mode = actions.crossfade().response.value("CrossfadeMode");
        if (mode == (value ? "1" : "0")) return;
        if (!missing || mode != (value ? "0" : "1"))
            throw std::runtime_error("queue-crossfade-unconfirmed");
        confirmed("transport", "SetCrossfadeMode", misses, Outcome::Unchanged);
    }
}

// A different controller can select a foreign item even within the same transport.
bool QueueRoom::Impl::stillPlayingOurs() {
    const auto now = coordinator.patientRead([&] { return readTransport(true); });
    if (now.source != "x-rincon-queue:" + room.uuid + "#0" ||
        (!now.uri.empty() && !stopRows.count(now.uri))) {
        sourceAway = true;
        throw upnp::CleanupSourceChanged("cleanup skipped: speaker source changed");
    }
    return stopRows.count(now.uri) && (now.state == "PLAYING" || now.state == "TRANSITIONING" ||
                                      now.state == "PAUSED_PLAYBACK");
}

// Every repeat passes both the old-row check and the ordinary live source fence.
void QueueRoom::Impl::confirmStop() {
    for (;;) {
        try {
            actions.stop();
            if (sourceAway) throw upnp::CleanupSourceChanged("cleanup skipped: speaker source changed");
            return;
        } catch (const upnp::QueueWriteUnanswered &) {
            ++stopMisses;
            if (confirmed("transport", "Stop", stopMisses,
                          stillPlayingOurs() ? Outcome::Unchanged : Outcome::Applied)) return;
        }
    }
}

upnp::QueueOwnershipIO QueueRoom::Impl::ownershipIO() {
    upnp::QueueOwnershipIO io;
    // Acquisition and release also remove ranges against a specific revision.
    io.browse = [this] { return ownershipQueue = coordinator.browse(); };
    io.owned = [this](const auto &uri) { return owned.count(uri) != 0; };
    io.playlists = [this] { return coordinator.playlists(); };
    io.save = [this](const auto &title) { return actions.save(title).response.value("AssignedObjectID"); };
    io.prepareTransport = [this] {
        const auto ownQueue = "x-rincon-queue:" + room.uuid + "#0";
        const bool switched = coordinator.read([&] {
            const auto uri = coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response.value("CurrentURI");
            if (uri == ownQueue) return false;
            actions.selectQueue(room.uuid);
            return true;
        });
        if (!switched) return;
        if (coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response.value("CurrentURI") != ownQueue)
            throw std::runtime_error("queue-transport-switch-unconfirmed");
        queueSelectedForAdmission = true;
        logQueue("admission transport switched and confirmed before transport settings");
    };
    // A lost transport setting reply needs its own readback before another write.
    io.playMode = [this] { return actions.playMode().response.value("PlayMode"); };
    io.setPlayMode = [this](const std::string &before, const std::string &target) {
        for (unsigned misses = 1; ; ++misses) {
            try {
                actions.playMode(target);
                return;
            } catch (const upnp::QueueWriteUnanswered &) {
                const auto mode = coordinator.patientRead([&] { return actions.playMode(); });
                if (!mode.ok) return;
                const auto actual = mode.response.value("PlayMode");
                if (actual != before && actual != target) return; // A different controller chose another mode.
                if (confirmed("transport", "SetPlayMode", misses,
                              actual == target ? Outcome::Applied : Outcome::Unchanged)) return;
            }
        }
    };
    io.crossfade = [this] { return actions.crossfade().response.value("CrossfadeMode") == "1"; };
    io.setCrossfade = [this](bool value) {
        if (releasing) restoreCrossfade(value);
        else setCrossfade(value);
    };
    io.remove = [this](auto update, auto first, auto count) {
        confirmEdit(ownershipQueue, first, count, {}, [&] { actions.remove(update, first, count); });
    };
    io.stop = [this] {
        try { confirmStop(); }
        catch (const SpeakerUnreachable &) {
            openStopAfter = Clock::now();
            throw;
        }
    };
    io.log = logQueue;
    return io;
}
void QueueRoom::Impl::releaseWindowParent(uint64_t token, uint64_t before) {
    if (before == UINT64_MAX) rowOwner.retireAppSelection(token);
    std::lock_guard<std::mutex> lock(sourceMutex);
    for (const auto source : rowOwner.earlierSources(token, before))
        queue.releaseParent(source);
}
bool QueueRoom::Impl::retainDeclarations() {
    const auto &rows = rowOwner.layout();
    if (rows.empty() || playlist.entries.empty()) return false;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        const auto token = rowOwner.sourceToken(row.owner ? row.owner : row.stream);
        const auto slot = token ? window.find(*token) : std::nullopt;
        if (!slot || row.segmentOffset) return false;
        // Exact conversion can inherit filter history from another track.
        const bool inherited = convertedJoin.exact && paths.conversionRate() &&
            slot->track.sampleRate > paths.conversionRate();
        route.retain(row.uri, row.originMs || inherited);
        if (!rowOwner.invalidateAudio(*token, i)) return false;
    }
    return true;
}
// A takeover retains playable declarations and never creates an open Stop.
void QueueRoom::Impl::releaseSpeaker(bool stop, bool cleanup, std::set<std::string> rows) {
    stopRows = std::move(rows);
    stopMisses = 0;
    openStopAfter = stop && !cleanup && !sourceAway ? Clock::now() : Clock::time_point{};
    releasing = true;
    ownership.release(cleanup && !sourceAway, [this](const auto &uri) { return stopRows.count(uri); }, stop);
    releasing = false;
    coordinator.invalidateIdentity();
    if (openStopAfter == Clock::time_point{}) stopRows.clear();
    else {
        unansweredReads = 0;
        logQueue("open Stop awaiting speaker rows=" + std::to_string(stopRows.size()));
    }
}

// Require new speaker activity and fresh LMS evidence after an unreachable release.
void QueueRoom::Impl::finishOpenStop() {
    if (stopRows.empty() || openStopAfter == Clock::time_point{}) return;
    if (started || selecting || retainedRows || sourceAway) {
        stopRows.clear();
        return;
    }
    const auto life = std::max(Clock::time_point(Clock::duration(lastSpeakerLife->load())), speaker->lastRoomAnswer());
    if (life <= openStopAfter) return;
    openStopAfter = Clock::now();
    releasing = true;
    try {
        const bool playing = stillPlayingOurs();
        if (readPlaylist().mode == "stop") {
            if (playing && stopMisses < 3) {
                logQueue("open Stop confirmed playing retired row");
                confirmStop();
            }
            // Finish interrupted cleanup with the original settings and a fresh revision.
            ownership.adopt();
            ownership.release(true, [this](const auto &uri) { return stopRows.count(uri); });
        }
        stopRows.clear();
    } catch (const SpeakerUnreachable &) {
        unansweredReads = 0;
        openStopAfter = Clock::now();
    } catch (const std::exception &error) {
        logQueue("open Stop ended reason=" + std::string(error.what()));
        stopRows.clear();
    }
    releasing = false;
}

void QueueRoom::Impl::release(bool stop, bool cleanupSpeaker, bool retain) {
    shadow.release();
    exactPosition.supersede();
    finishSnapshotRefusal("released");
    queue.extrapolateSpeakerClock(false);
    const auto &items = rowOwner.layout();
    generationRebuildEdits.reset();
    refreshUpcoming = false;
    lmsNavigation = false;
    navigationDeadline = {};
    rowOwner.clearNavigationTarget();
    publishedWindowIndex.reset();
    decltype(owned) cleanupOwned;
    std::set<uint64_t> parents;
    for (const auto &item : items) {
        parents.insert(item.owner ? item.owner : item.stream);
        if (item.owner && !item.segmentOffset) parents.insert(item.stream);
    }
    for (auto parent : parents) queue.releaseParent(parent);
    std::set<uint64_t> tokens;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        for (auto parent : parents) {
            const auto token = rowOwner.sourceToken(parent);
            if (token) tokens.insert(*token);
        }
    }
    for (auto token : tokens) releaseWindowParent(token);
    retainedRows = retain && retainDeclarations();
    if (!retainedRows) {
        for (const auto &uri : owned) route.retire(uri);
        cleanupOwned.swap(owned);
        rowOwner.retireLazyRows();
    }
    rowOwner.clearSelections();
    {
        std::lock_guard<std::mutex> lock(mutex);
        rowOwner.retireCommandStart();
    }
    rowOwner.clearAdmissions();
    rowOwner.clearTransitionNotes();
    if (!retainedRows) rowOwner.commitLayout({});
    releaseSpeaker(stop, cleanupSpeaker, std::move(cleanupOwned));
    started = false;
    recoveredSpeakerPosition = false;
    waitingForPlay = false;
    current = 0;
    lastElapsed = 0;
    lastPositionAt = {};
    state = "STOPPED";
    publish();
}
// A paired q+s can arrive inside Play. The old STOPPED sample predates
// the owned selection and gives no authority to release its queue.
bool QueueRoom::Impl::movingDuringStart() const {
    return lmsNavigation && waitingForPlay && ownership.active() && !publishedWindowIndex;
}

void QueueRoom::Impl::command(char c, uint64_t next) {
    const auto &items = rowOwner.layout();
    const bool navigationTimeout = c == 'Z';
    if (navigationTimeout) c = 'q';
    if (c == 'H') {
        const auto snapshot = readPlaylist();
        const auto audible = std::find_if(items.begin(), items.end(), [&](const auto &i) { return i.stream == current; });
        if (snapshot.mode == "pause" && audible != items.end() &&
            snapshot.index < snapshot.entries.size() && snapshot.entries[snapshot.index].url == audible->sourceUrl) {
            pausedFlushRetained = true;
            logQueue("pause flush retained: LMS mode=pause same source, queue and spool kept");
            return;
        }
        finitePause = false;
        queue.flush();
        command('q', next);
        return;
    }
    if (c == 'M' || c == 'R') {
        if (!roomStopped) {
            if (c == 'M') {
                const auto live = speaker->speaker();
                std::printf("yeney: room is group member room=%s coordinator=%s; not playing\n",
                            room.name.c_str(), live.coordinator.c_str());
            }
            roomFault(c == 'M' ? "group-member" : "topology-unavailable", c == 'M');
        }
        return;
    }
    if (c == 'f') {
        ownUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        return;
    }
    if (c == 'F') {
        deferredNext = next;
        deferredStop = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        return;
    }
    if (c == 'C') {
        deferredStop = {};
        queue_audio::PlaylistSnapshot snapshot;
        bool known = false;
        try {
            snapshot = readPlaylist();
            known = true;
        } catch (const std::exception &e) {
            logQueue("resume echo verification unavailable: " + std::string(e.what()));
        }
        const auto audible =
            std::find_if(items.begin(), items.end(), [&](const auto &i) { return i.stream == current; });
        const auto source = audible != items.end() && audible->owner ? audible->owner : current;
        const auto oldRunElapsed = queue.audibleElapsedMs(source).value_or(0);
        const bool sameClock = std::abs(int64_t(snapshot.timeMs) - int64_t(resumeSnapshot.timeMs)) <= 500;
        // Native LMS can expose the new seek offset plus the preceding run's
        // STAT clock until our cached STMs reanchors that same source. Verify
        // that exact clock equation, rather than widening the seek tolerance.
        const bool pendingNativeClock = pausedFlushRetained && pathReason == "remote-finite" &&
            std::abs(int64_t(snapshot.timeMs) - int64_t(oldRunElapsed) - int64_t(resumeSnapshot.timeMs)) <= 500;
        const bool same =
            known && audible != items.end() && snapshot.index == resumeSnapshot.index &&
            snapshot.index < snapshot.entries.size() && snapshot.index < resumeSnapshot.entries.size() &&
            snapshot.entries[snapshot.index].url == audible->sourceUrl &&
            snapshot.entries[snapshot.index].url == resumeSnapshot.entries[snapshot.index].url &&
            (sameClock || pendingNativeClock);
        logQueue("resume echo decision=" + std::string(same ? "adopt" : "replace") +
                 " lms_time_ms=" + std::to_string(snapshot.timeMs) +
                 " saved_time_ms=" + std::to_string(resumeSnapshot.timeMs) +
                 " old_run_elapsed_ms=" + std::to_string(oldRunElapsed) +
                 " pending_native_clock=" + std::to_string(pendingNativeClock));
        pausedFlushRetained = false;
        if (same) {
            queue.restartCached();
            queue.confirmCachedStart();
            fastPoll();
            logQueue("resume echo adopted: same LMS item/time, retained audio, no renderer restart");
        } else {
            queue.flush();
            command('Z', next); // Existing cached-resume mismatch replacement.
            queue.resumeReceivedStart();
            logQueue("resume echo changed item/time: honour LMS selection");
        }
        return;
    }
    if (c == 'q') {
        rowOwner.clearAdmissions();
        if (!navigationTimeout && started && !externalReleased && !sourceAway) {
            if (backup.enabled) {
                std::lock_guard<std::mutex> lock(mutex);
                if (backupRest.load() & 1) ++backupRest;
            }
            // A controller navigation starts a fresh producer (q+s), unlike
            // decode-ahead's natural s. Wait for the paired start; its status
            // read verifies the target before any speaker edit.
            {
                std::lock_guard<std::mutex> lock(sourceMutex);
                navigationFrom = publishedWindowIndex.value_or(playlist.index);
                for (const auto &entry : items) if (entry.stream == current) {
                    const auto owner = entry.owner ? entry.owner : entry.stream;
                    const auto index = rowOwner.sourceIndex(owner);
                    if (index) {
                        const auto selection = rowOwner.selectionAt(*index);
                        if (!selection || selection->phase != Selection::Producing)
                            navigationFrom = *index;
                    }
                }
                navigationEdits = queueEdits;
                lmsNavigation = true;
                remoteNaturalSuccessor = false;
                finitePause = false;
                pausedFlushRetained = false;
                handoffAt = {};
                rowOwner.beginNavigation(next);
                navigationDeadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(queue_audio::QueueWindow::settleMs);
                stoppedPlay = true; // The next s describes snapshot.index itself.
                ownUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                return;
            }
        }
        shadow.control('Z');
        remoteNaturalSuccessor = false;
        finitePause = false;
        pausedFlushRetained = false;
        handoffAt = {};
        if (externalReleased)
            stopAcknowledged = true;
        expectedState = "STOPPED";
        selecting = selectionKnown = false;
        stoppedPlay = true;
        firstStream = next;
        if (!roomStopped && !retainedRows) release(ownership.active() && !externalReleased);
        faulted = false;
        fault.clear();
        if (!retainedRows) playlist = {};
        publish();
    } else if (c == 's' && externalReleased) {
        if (retainedRows) release();
        externalReleased = false;
        sourceAway = false;
        faulted = false;
        fault.clear();
        firstStream = next;
        playlist = {};
    } else if (c == 's' && state == "STOPPED" && (started || faulted) && !movingDuringStart()) {
        release();
        firstStream = next;
        playlist = {};
        faulted = false;
        fault.clear();
        publish();
    } else if (started) {
        transportControl(c);
    }
}

// A delayed acknowledgement of the same pause must not send it twice.
void QueueRoom::Impl::transportControl(char c) {
    if (c == 'p') {
        // A pause before the first observation would suppress the audible STMs.
        if (startPause.requested && (startPause.opening || startPause.sent)) return;
        startPause.sent = startPause.requested;
        waitingForPlay = false; // A pause supersedes any pending resume.
        expectedState = "PAUSED";
        if (state != "PAUSED")
            actions.pause();
    } else if (c == 'u') {
        if (startPause.requested) {
            startPause.resumePending = startPause.sent;
            return; // Pair a late u with an explicit Play, never with automatic start.
        }
        expectedState = "PLAYING";

        // LMS may repeat resume while a missing reply keeps the next poll pending.
        if (state == "PAUSED" && !sourceAway && !waitingForPlay) {
            actions.play();
            playAt = std::chrono::steady_clock::now();
            waitingForPlay = true;
            fastPoll();
        }
    }
}
// A speaker cycle must cover exactly the same material as the LMS cycle.
std::string QueueRoom::Impl::rendererMode(const queue_audio::PlaylistSnapshot &snapshot, bool partial) {
    std::string reason;
    if (snapshot.repeat) {
        if (snapshot.entries.size() > window.cap()) reason = "window";
        else if (partial) reason = "partial";
        else for (const auto &track : snapshot.entries) {
            if (!track.finiteRemote() || remotePlaybackSource(track.id, track.remote, track.url)) {
                reason = "remote-or-unknown";
                break;
            }
        }
        if (reason.empty()) for (const auto &row : rowOwner.layout()) {
            if (row.segmentOffset) reason = "continuation";
            else if (row.originMs) reason = "partial";
            // Eviction preserves the lazy URI. The new frame-zero producer
            // repopulates it in append, including the first row at a wrap.
            else if (row.item && row.item->descriptor().kind != queue_audio::PromiseKind::Exact)
                reason = "uncertain";
            if (!reason.empty()) break;
        }
    }
    if (!reason.empty() && reason != repeatExclusion)
        logQueue("repeat unsupported reason=" + reason + " mode=NORMAL");
    // STMu alone advances LMS to a repeat it already prepared before switch-off.
    if (!snapshot.repeat && repeatMode != "NORMAL" && queue.latestOccurrence() > current)
        cancelledRepeat = current;
    if (snapshot.repeat) cancelledRepeat = 0;
    repeatExclusion = reason;
    repeatMode = !reason.empty() ? "NORMAL" : snapshot.repeat == 1 ? "REPEAT_ONE" :
        snapshot.repeat == 2 ? "REPEAT_ALL" : "NORMAL";
    return repeatMode;
}

// Separate active producers from cancelled, pending or failed records (I1, I6).
bool QueueRoom::Impl::producerReady(const queue_audio::QueueRecord &record, uint64_t owner) {
    if (owner < firstStream || (record.source.occurrence > UINT64_MAX / 2 && !record.parent))
        return false;
    using Production = queue_audio::QueueRowOwner::Production;
    switch (rowOwner.producerOutcome(record)) {
    case Production::Pending:
    case Production::Cancelled:
    case Production::Evicted:
        return false;
    case Production::Faulted:
        if (record.storageFault) throw std::runtime_error(record.fault);
        throw TrackFault(record.fault);
    case Production::Writing:
    case Production::Complete:
        break;
    }
    return true;
}

// Exclude stale producers and duplicates before allowing publication (I1, I3).
bool QueueRoom::Impl::producerCurrent(const queue_audio::QueueRecord &record, uint64_t owner) {
    const auto &items = rowOwner.layout();
    if (!record.parent) {
        std::lock_guard<std::mutex> lock(sourceMutex);
        const auto token = rowOwner.sourceToken(owner);
        if (token) {
            if (rowOwner.predatesAppSelection(*token, owner))
                return false; // Our selection cancels decode-ahead; only its paired producer may bind.
        }
        if (token && !window.find(*token)) {
            queue.releaseParent(owner);
            return false; // An LMS edit removed this producer before publication.
        }
    }
    if (std::any_of(items.begin(), items.end(),
                    [&](const auto &i) { return i.stream == record.source.occurrence || i.owner == record.source.occurrence; }))
        return false;
    if (lmsNavigation && owner < rowOwner.navigationFirst())
        return false; // A superseded producer cannot enlarge the controller's navigation window.
    if (record.source.rate > queue.maxSampleRate())
        throw TrackFault("queue-rate-unsupported rate=" + std::to_string(record.source.rate) +
                                 " cap=" + std::to_string(queue.maxSampleRate()));
    return true;
}

// Wait for the immutable item if storage superseded this snapshot (I1, I6).
bool QueueRoom::Impl::readRowLength(const queue_audio::QueueRecord &record, std::optional<uint64_t> &length) {
    try {
        length = record.item->contentLength();
    } catch (const queue_audio::PublicationSuperseded &) {
        return false; // Storage published this pending item after snapshot(); retry the new immutable item.
    } catch (const queue_audio::ItemCancelled &) {
        return false;
    }
    if (!length)
        return false;
    return true;
}

// Bind the new clock to the retained URI and release the lock before publishing (I3).
void QueueRoom::Impl::bindRetainedClock(
    const queue_audio::QueueRecord &record,
    Row cached,
    const std::optional<uint64_t> &token,
    unsigned index,
    bool speakerSelection,
    std::unique_lock<std::mutex> &lock) {
    const auto &items = rowOwner.layout();
    const bool clockChanged = cached->stream != record.source.occurrence;
    // After LMS Previous, natural decode-ahead may revisit
    // a retained upcoming parent. Bind its new producer
    // clock to the existing URI instead of appending it.
    if (lmsNavigation && *token == rowOwner.navigationToken() && speakerSelection) {
        lmsNavigation = navigationSelecting = false;
        navigationDeadline = {};
        rowOwner.clearNavigationTarget();
        logQueue("window pairing lms_index=" + std::to_string(index) +
            " decision=paired lms_commands=1");
    }
    if (current == cached->stream) current = record.source.occurrence;
    rowOwner.rebindClock(size_t(cached - items.begin()), record.source.occurrence);
    selectionPublished(index);
    windowDirty = true;
    if (clockChanged) {
        lock.unlock();
        publish();
    }
}

// Retain full audio and avoid announcing a repeat producer before its boundary (I1, I3).
bool QueueRoom::Impl::useRetainedRow(
    const queue_audio::QueueRecord &record,
    const std::optional<uint64_t> &token,
    unsigned index,
    bool speakerSelection,
    std::unique_lock<std::mutex> &lock) {
    const auto &items = rowOwner.layout();
    auto cached = std::find_if(items.begin(), items.end(), [&](const auto &i) {
        const auto identity = rowOwner.sourceToken(i.owner ? i.owner : i.stream);
        return i.item && !i.segmentOffset && identity &&
               *identity == *token;
    });
    if (cached != items.end() && cached->item->evicted()) {
        // Eviction can follow the last HTTP response before
        // periodic cleanup. A repeat-wrap producer must bind
        // this existing lazy row, never append a duplicate.
        lock.unlock();
        discardEvicted(size_t(cached - items.begin()));
        lock.lock();
        cached = items.end();
    }
    if (cached != items.end() && record.source.occurrence < cached->stream)
        return true; // A newer producer already owns this retained URI's clock.
    if (cached != items.end() && cached->item == record.item && !cached->originMs) {
        // Repeat-one decode-ahead shares this WAV. It is not a new
        // audible start while the speaker still plays the same row.
        if (current == cached->stream && !lmsNavigation && record.pairedFrom)
            return true;
        bindRetainedClock(record, cached, token, index, speakerSelection, lock);
        return true;
    }
    return false;
}

// Publish the reason for reuse or reproduction before retiring the selection (I1, I3).
void QueueRoom::Impl::reportLazyBinding(
    const queue_audio::QueueRecord &record,
    Row entry,
    const std::optional<uint64_t> &token,
    unsigned index,
    bool speakerSelection) {
    const auto &items = rowOwner.layout();
    {
        const auto reason = rowOwner.replacementReason(*token);
        if (reason) {
            const auto commands = std::to_string(rowOwner.appCommands(*token));
            if (*reason != "evicted")
                logQueue("window target re-produced lms_index=" + std::to_string(index) +
                    " origin_ms=" + std::to_string(record.originMs) + " lms_commands=" + commands + " reason=" + *reason);
            logWindowRejection(index, unsigned(entry - items.begin()) + 1, *token,
                               *entry, rowOwner.rejectedRow(*token), *reason, speakerSelection, false);
            logQueue("window pairing lms_index=" + std::to_string(index) +
                " decision=re-produced reason=" + *reason + " lms_commands=" + commands);
            rowOwner.clearReplacement(*token);
        } else if (speakerSelection) logQueue("window pairing lms_index=" + std::to_string(index) +
            " decision=paired lms_commands=1");
    }
    logQueue("lazy bound lms_index=" + std::to_string(index) +
        " lms_commands=" + std::to_string(rowOwner.appCommands(*token)));
    selectionPublished(index);
    windowDirty = true;
}

struct QueueRoom::Impl::DeclaredSelection {
    const std::shared_ptr<queue_audio::LazyItem> &lazy;
    const std::optional<uint64_t> &token;
    unsigned index;
    bool speakerSelection;
};

// Bind the existing lazy route or retire a failed reproduction (I1, I3).
bool QueueRoom::Impl::useDeclaredRow(
    const queue_audio::QueueRecord &record,
    uint64_t owner,
    const DeclaredSelection &choice,
    const std::optional<uint64_t> &length) {
    const auto &items = rowOwner.layout();
    auto &lazy = choice.lazy;
    auto &token = choice.token;
    auto &index = choice.index;
    auto &speakerSelection = choice.speakerSelection;
    auto entry = std::find_if(items.begin(), items.end(), [&](const auto &i) {
        return !i.item && rowOwner.sourceToken(i.stream).value_or(0) == *token;
    });
    if (!lmsNavigation && lazy && entry != items.end()) {
        if (!rowOwner.reproduce(size_t(entry - items.begin()), *token, record, (*length - 44) / 6)) {
            queue.releaseParent(owner);
            rowOwner.retireSelection(index);
            return true;
        }
        reportLazyBinding(record, entry, token, index, speakerSelection);
        return true;
    }
    return false;
}

// Resolve cached or lazy ownership before appending a new row (I1, I3).
bool QueueRoom::Impl::useExistingRow(const queue_audio::QueueRecord &record, uint64_t owner, const std::optional<uint64_t> &length) {
    if (!record.parent) {
        std::unique_lock<std::mutex> lock(sourceMutex);
        const auto token = rowOwner.sourceToken(owner);
        if (token) {
            const auto lazy = rowOwner.lazyRow(*token);
            const auto index = rowOwner.sourceIndex(owner).value();
            const auto selection = rowOwner.selectionAt(index);
            const auto speakerSelection = selection && selection->token == *token &&
                selection->phase == Selection::Producing && rowOwner.appCommands(*token);
            if (!lmsNavigation || owner < rowOwner.navigationFirst() || *token != rowOwner.navigationToken() || speakerSelection) {
                if (useRetainedRow(record, token, index, speakerSelection, lock)) return true;
            }
            if (useDeclaredRow(record, owner, {lazy, token, index, speakerSelection}, length)) return true;
        }
    }
    return false;
}

struct QueueRoom::Impl::AppendPlan {
    queue_audio::PlaylistEntry track;
    std::vector<std::string> expected;
    upnp::QueueSnapshot before;
    upnp::QueueMetadata metadata;
    size_t insertion = 0;
    std::string didl;
};

// Read the producer metadata under its ownership lock (I1, I6).
void QueueRoom::Impl::loadAppendTrack(const queue_audio::QueueRecord &record, AppendPlan &plan) {
    auto &track = plan.track;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        const auto found = rowOwner.sourceTrack(record.parent ? record.parent : record.source.occurrence);
        if (!found)
            throw std::runtime_error("queue-stream-metadata-missing");
        track = *found;
        remote[record.source.occurrence] = false;
    }
}

// Acquire with the requested mode and optional dated backup on the first row.
void QueueRoom::Impl::acquireAppendQueue(const queue_audio::QueueRecord &record) {
    if (!ownership.active()) {
        std::string title;
        if (backup.enabled) {
            auto now = std::time(nullptr);
            std::tm tm{};
            char timestamp[32];
            if (!localtime_r(&now, &tm) ||
                !std::strftime(timestamp, sizeof timestamp, "%Y-%m-%d %H:%M", &tm))
                throw std::runtime_error("queue-backup-time-unavailable");
            title = "Before YeneY (" + room.name + ") " + timestamp;
        }
        queueSelectedForAdmission = false;
        // Apply the target directly, without an intermediate NORMAL.
        repeatExclusion.clear();
        ownership.acquire(title, rendererMode(playlist, record.originMs != 0));
        logQueue("ownership acquired");
        publish();
    }
}

// Verify the existing URI vector unless owned navigation already fences the edit (I1).
void QueueRoom::Impl::checkAppendQueue(const queue_audio::QueueRecord &record, uint64_t owner, AppendPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &expected = plan.expected;
    auto &before = plan.before;
    for (const auto &i : items) expected.push_back(i.uri);
    const auto selection = rowOwner.selectionAt(navigationFrom);
    const bool retainedRewind = lmsNavigation && owner >= rowOwner.navigationFirst() && !record.parent &&
        record.sourceToken == rowOwner.navigationToken() &&
        selection && selection->token == rowOwner.navigationToken() && selection->rewindMs &&
        std::any_of(items.begin(), items.end(), [&](const auto &entry) { return entry.item == record.item; });
    const bool ownedNavigation = lmsNavigation && owner >= rowOwner.navigationFirst() && !record.parent &&
        record.sourceToken == rowOwner.navigationToken() && ownership.active();
    if (!retainedRewind && !ownedNavigation) {
        before = coordinator.browse();
        if (before.uris != expected) throw std::runtime_error("queue-changed-while-owned");
    }
}

// Publish the immutable item and its playlist declaration with matching duration and format (I1, I6).
bool QueueRoom::Impl::describeAppend(
    const queue_audio::QueueRecord &record,
    uint64_t owner,
    const std::optional<uint64_t> &length,
    AppendPlan &plan) {
    auto &track = plan.track;
    auto &metadata = plan.metadata;
    // Fixed legacy route namespace, not a playback epoch. Stream
    // occurrence IDs are unique for the lifetime of this connection.
    const auto controller = speaker->controllerUri();
    try {
        metadata.url = controller + route.publish(room.name, 1, 1, record.item);
    } catch (const queue_audio::ItemCancelled &) {
        return false;
    }
    metadata.session = session;
    metadata.title = track.title;
    metadata.artist = track.artist;
    metadata.album = track.album;
    metadata.artwork = track.artwork(host, controller + upnp::iconUri);
    const auto &descriptor = record.item->descriptor();
    metadata.frames = (*length - 44) / 6;
    metadata.rate = descriptor.rate;
    metadata.bits = route.bitsFor(descriptor);
    const auto rowFormat = route.formatFor(descriptor.kind, descriptor.rate);
    metadata.size = queue_audio::rowLength(rowFormat, metadata.frames, metadata.rate, metadata.bits);
    metadata.omitSize = route.canPack(rowFormat);
    metadata.preciseDuration = record.estimated;
    const auto changes = upnp::sanitizeXmlFields({{"title", &metadata.title},
                                                  {"artist", &metadata.artist},
                                                  {"album", &metadata.album},
                                                  {"artwork", &metadata.artwork}});
    if (!changes.empty())
        logQueue("metadata sanitized mode=queue occurrence=" + std::to_string(record.source.occurrence) +
                 " " + changes);
    if (!record.parent && !lmsNavigation) {
        std::optional<queue_audio::QueueWindow::Slot> slot;
        { std::lock_guard<std::mutex> lock(sourceMutex); slot = window.find(rowOwner.sourceToken(owner).value()); }
        if (slot) {
            auto row = makeRow(*slot, nullptr, metadata.bits, descriptor.rate);
            rowOwner.declaredLazyRow(slot->token).publish(record.item, record.source.occurrence);
            metadata.url = row.uri;
            metadata.session = session + "-" + std::to_string(slot->token);
            if (!record.estimated && std::isfinite(slot->track.duration) && slot->track.duration > 0)
                metadata.playlistDuration = uint64_t(slot->track.duration);
        }
    }
    owned.insert(metadata.url); // include an enqueue whose reply is lost
    return true;
}

// Place a continuation after the final segment of its parent (I1, I6).
void QueueRoom::Impl::locateInsertion(const queue_audio::QueueRecord &record, AppendPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &metadata = plan.metadata;
    auto &insertion = plan.insertion;
    plan.insertion = items.size();
    if (record.parent) {
        auto previous = std::find_if(items.rbegin(), items.rend(), [&](const auto &i) {
            return i.stream == record.parent || i.owner == record.parent;
        });
        if (previous == items.rend()) throw std::runtime_error("continuation predecessor missing");
        insertion = size_t(std::distance(items.begin(), previous.base()));
    }
    if (record.parent) logQueue("continuation insertion attempted parent=" + std::to_string(record.parent) +
                                " occurrence=" + std::to_string(record.source.occurrence));
    plan.didl = upnp::queueDidl(metadata);
}

// Give paired navigation or a newer command priority over publication (I1, I2).
bool QueueRoom::Impl::appendStillCurrent(const queue_audio::QueueRecord &record, uint64_t owner, AppendPlan &plan) {
    auto &track = plan.track;
    auto &metadata = plan.metadata;
    auto &didl = plan.didl;
    if (lmsNavigation && owner >= rowOwner.navigationFirst() && !record.parent) {
        std::lock_guard<std::mutex> lock(sourceMutex);
        const auto identity = rowOwner.sourceToken(owner);
        if (identity && rowOwner.prepareNavigation(*identity,
            {record.source.occurrence, metadata.url, record.item, track.url,
             metadata.frames, metadata.title, 0, 0, didl, record.originMs})) {
            windowDirty = true;
            nextWindowPoll = {};
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!commands.empty()) return false; // A controller move supersedes this prepared append.
    }
    return true;
}

// Send the verified ordinal and measure continuation headroom (I1, I6).
void QueueRoom::Impl::enqueueAppend(const queue_audio::QueueRecord &record, AppendPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &before = plan.before;
    auto &metadata = plan.metadata;
    auto &insertion = plan.insertion;
    auto &didl = plan.didl;
    try {
        // Preserve the append precondition for a lost reply.
        enqueue(before, insertion == items.size() ? 0 : unsigned(insertion + 1),
                metadata.url, didl, "queue-enqueue-unconfirmed");
    } catch (const std::exception &e) {
        if (record.parent) logQueue("continuation insertion failed parent=" + std::to_string(record.parent) +
                                   " reason=" + e.what());
        throw;
    }
    if (record.parent) {
        double remaining = double(record.segmentOffset) / metadata.rate;
        const auto playing = std::find_if(items.begin(), items.end(), [&](const auto &i) { return i.stream == current; });
        if (playing != items.end() && (playing->stream == record.parent || playing->owner == record.parent))
            remaining -= double(playing->segmentOffset) / metadata.rate + lastElapsed;
        const auto margin = remaining - 10;
        logQueue(std::string(margin < 0 ? "WARNING " : "") + "continuation inserted parent=" +
                 std::to_string(record.parent) + " decision=" + record.continuationDecision + " prefetch_margin_s=" + std::to_string(margin));
    }
    logQueue("item occurrence=" + std::to_string(record.source.occurrence) +
             " title=" + RoomStatus::quote(metadata.title));
}

// Commit only the expected URI order with a new revision (I1, I6).
void QueueRoom::Impl::confirmAppend(const queue_audio::QueueRecord &record, AppendPlan &plan) {
    auto &track = plan.track;
    auto &expected = plan.expected;
    auto &before = plan.before;
    auto &metadata = plan.metadata;
    auto &insertion = plan.insertion;
    auto &didl = plan.didl;
    expected.insert(expected.begin() + insertion, metadata.url);
    const auto after = coordinator.browse();
    if (after.uris != expected ||
        after.update == before.update)
        {
            if (record.parent) logQueue("continuation insertion failed reason=queue-enqueue-unconfirmed parent=" + std::to_string(record.parent));
            throw std::runtime_error("queue-enqueue-unconfirmed");
        }
    if (record.parent) logQueue("continuation insertion confirmed parent=" + std::to_string(record.parent) +
                               " occurrence=" + std::to_string(record.source.occurrence));
    rowOwner.insertRow(insertion, {record.source.occurrence, metadata.url, record.item, track.url,
                                            metadata.frames, metadata.title, record.parent, record.segmentOffset, didl, record.originMs});
    windowDirty = true;
    publish();
}

// Select the queue once and wait for evidence of the first playing row (I1).
void QueueRoom::Impl::startAppendedQueue() {
    if (!started) {
        if (!queueSelectedForAdmission) actions.selectQueue(room.uuid);
        actions.seekTrack(1);
        expectedState = "PLAYING";

        actions.play();
        playAt = std::chrono::steady_clock::now();
        waitingForPlay = true;
        fastPoll();
        started = true;
    }
}

// Admit only current producers, try retained and lazy rows first, then
// prepare the declaration, fence the insertion and start the first row.
void QueueRoom::Impl::append() {
    if (!paths.isRelay() || faulted || externalReleased || (started && sourceAway))
        return;
    for (const auto &record : queue.snapshot()) {
        const auto owner = record.parent ? record.parent : record.source.occurrence;
        if (!producerReady(record, owner)) continue;
        if (!producerCurrent(record, owner)) continue;
        std::optional<uint64_t> length;
        if (!readRowLength(record, length)) continue;
        if (useExistingRow(record, owner, length)) continue;
        AppendPlan plan;
        loadAppendTrack(record, plan);
        acquireAppendQueue(record);
        checkAppendQueue(record, owner, plan);
        if (!describeAppend(record, owner, length, plan)) continue;
        locateInsertion(record, plan);
        if (!appendStillCurrent(record, owner, plan)) return;
        enqueueAppend(record, plan);
        confirmAppend(record, plan);
        startAppendedQueue();
    }
}
void QueueRoom::Impl::roomFault(const std::string &reason, bool member) {
    if (roomStopped) return;
    roomStopped = true;
    const bool unreachable = reason == "speaker-unreachable";
    logQueue("end decision=fault occurrence=" + std::to_string(current) + " reason=" + reason +
             (unreachable ? " silent_ms=" + std::to_string(speakerSilence().count()) : ""));
    fault = reason;
    faulted = true;
    selecting = selectionKnown = false;
    if (unreachable) {
        std::lock_guard<std::mutex> lock(mutex);
        // A natural decode-ahead start can arrive during the unanswered
        // read. Retire it before the LMS stop acknowledgement is queued.
        rowOwner.cancelRequest();
        selectionDeferred = false;
    }
    paths.cancelSelection();
    if (!member) {
        try { release(!externalReleased, !unreachable); }
        catch (const std::exception &e) { logQueue("release failed=" + std::string(e.what())); }
    }
    if (member) {
        externalReleased = true;
        sourceAway = true;
        release();
    }
    // A member must never write to either its old queue or the new coordinator.
    expectedState = state = "STOPPED";
    started = waitingForPlay = false;
    externalReleased = true;
    stopAcknowledged = false;
    publish();
    speakerCommand("stop", member ? "group-member" : reason == "track-fault-limit" ? reason : "room-fault");
}
bool QueueRoom::Impl::discardEvicted(size_t row) {
    const auto &entry = rowOwner.layout().at(row);
    if (!entry.item || !entry.item->evicted()) return false;
    std::lock_guard<std::mutex> lock(sourceMutex);
    const auto owner = entry.owner ? entry.owner : entry.stream;
    const auto identity = rowOwner.sourceToken(owner);
    if (!identity) return false;
    const auto token = *identity;
    if (!rowOwner.invalidateAudio(token, row)) return false;
    rowOwner.noteReplacement(token, "evicted");
    logQueue("cache evicted lms_index=" + std::to_string(rowOwner.sourceIndex(owner).value()));
    return true;
}
void QueueRoom::Impl::trimHistory() {
    const auto &items = rowOwner.layout();
    // Rows survive navigation; the item store evicts unprotected played audio.
    if (!started || lmsNavigation) return;
    for (size_t row = 0; row < items.size(); ++row) discardEvicted(row);
}
void QueueRoom::Impl::updateBackupRest() {
    if (!backup.enabled) return;
    const auto atRest = [this] {
        const auto info = speaker->transportInfo();
        return info.available && (info.state == "STOPPED" || info.state == "PAUSED_PLAYBACK") &&
            speaker->speaker().coordinator == room.name;
    };
    std::unique_lock<std::mutex> lock(mutex);
    // Path selection can finish while the first producer is still opening.
    // Until the first Play, both stoppedPlay and started are false.
    const bool idle = !closing && !roomStopped && !faulted && !selecting && !selectionDeferred &&
        (stoppedPlay || started || externalReleased) &&
        !waitingForPlay && handoffAt == Clock::time_point{} &&
        !lmsNavigation && !navigationSelecting && navigationDeadline == Clock::time_point{} &&
        deferredStop == Clock::time_point{} && !rowOwner.waitingForSelectionPublication() &&
        state != "PLAYING" && expectedState != "PLAYING" && atRest();
    if (idle != bool(backupRest.load() & 1)) ++backupRest;
    const auto rest = backupRest.load();
    if (!idle || cleanedRest == rest || !commands.empty() ||
        (backupCleanup.valid() && backupCleanup.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
        return;
    cleanedRest = rest;
    lock.unlock();
    try {
        // The room worker never waits on playlist I/O, including a lost reply.
        backupCleanup = std::async(std::launch::async, [this, atRest, rest] {
            try {
                upnp::QueueCoordinator cleanup(room, logQueue);
                cleanup.prunePlaylists([&] {
                    return backupRest == rest && !selectionDeferred && atRest();
                });
            } catch (const std::exception &e) {
                logQueue("queue backup cleanup deferred: " + std::string(e.what()));
            }
        });
    } catch (const std::exception &e) {
        logQueue("queue backup cleanup unavailable: " + std::string(e.what()));
    }
}

// Once the first row is audible, restore the requested mode on each LMS
// start notification. The speaker needs just one Pause across both starts.
void QueueRoom::Impl::reconcileStartPause() {
    if (!started || !paths.isRelay() || sourceAway || externalReleased) return;
    if (state != "PLAYING" && state != "PAUSED") return;
    if (std::exchange(startPause.resume, false)) transportControl('u');
    startPause.opening = false;
    if (!startPause.requested) return;
    if (!startPause.sent) transportControl('p');
    if (!std::exchange(startPause.reported, false)) return;
    std::string reply;
    if (queue_audio::controlLms(host, mac, "mode ?", 9090, &reply, 400) &&
        queue_audio::decodeLms(reply) == mac + " mode play")
        speakerCommand("pause 1", "speaker-pause");
}

// Deliver new selections before considering a Stop from a previous play.
void QueueRoom::Impl::applyControls(const std::deque<std::pair<char, uint64_t>> &pending) {
    // Read through any Play acknowledgement before interpreting automatic resume.
    events.read(host, mac, [this](const auto &line) {
        startPause.event(line);
        // Even a rapid on/off pair can leave LMS primed for the intermediate order.
        if (current && line.rfind("playlist shuffle ", 0) == 0 && localShuffle(playlist))
            shuffledAt = current;
    });
    for (const auto &c : pending) {
        shadow.control(c.first);
        if (c.first == 'L') activateLazy(c.second);
        else if (c.first == 'M') replaceMismatchedPack(c.second);
        else if (c.first == 'I')
            beginSelection(c.second);
        else if (c.first == 'Q') {
            if (externalReleased) stopAcknowledged = true;
            selecting = selectionKnown = false;
            handoffAt = {};
            stoppedPlay = true;
            state = "STOPPED";
            publish();
        } else
            command(c.first, c.second);
    }
    reconcileStartPause();
}

void QueueRoom::Impl::run() {
    for (;;) {
        shadow.endTurn();
        std::deque<std::pair<char, uint64_t>> pending;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait_for(lock, std::chrono::milliseconds(activePositionSource == "websocket" ? 20 : 100),
                             [&] { return closing || !commands.empty(); });
            if (closing)
                break;
            pending.swap(commands);
        }
        try {
            if (started && paths.isRelay() && speakerSilence() >= speakerUnreachableAfter)
                throw SpeakerUnreachable{};
            shadow.drain();
            applyControls(pending);
            finishOpenStop();
            selectPath();
            if (navigationDeadline != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= navigationDeadline) {
                navigationDeadline = {};
                if (selecting || selectionDeferred.load() || rowOwner.waitingForSelectionPublication()) {
                    navigationDeadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(queue_audio::QueueWindow::settleMs);
                    try {
                        const auto snapshot = readPlaylist();
                        if (snapshot.mode == "stop") {
                            const auto fresh = readPlaylist();
                            if (fresh.mode == "stop") {
                                command('Z', rowOwner.navigationFirst()); // Confirmed user stop cancels owned requests.
                                if (snapshot.entries.empty() && fresh.entries.empty())
                                    logQueue("window rebuild reason=clear lms_commands=0");
                            }
                        }
                    } catch (const std::exception &) { logQueue("window snapshot unavailable reason=cli-read"); }
                } else {
                    // A standalone q is explicit LMS stop authority. Status can
                    // lag it, but an empty status alone is never clear authority.
                    try {
                        const auto snapshot = readPlaylist();
                        if (snapshot.entries.empty()) {
                            const auto fresh = readPlaylist();
                            if (fresh.entries.empty()) {
                                lmsNavigation = navigationSelecting = false;
                                logQueue("window rebuild reason=clear lms_commands=0");
                                logQueue("window lms-nav from_index=" + std::to_string(navigationFrom) +
                                    " to_index=0 action=rebuild history=0 lms_commands=0 kind=clear");
                            } else logQueue("window snapshot rejected reason=unconfirmed-clear");
                        }
                    } catch (const std::exception &) { logQueue("window snapshot unavailable reason=cli-read"); }
                    command('Z', rowOwner.navigationFirst());
                }
            }
            if (deferredStop != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= deferredStop) {
                deferredStop = {};
                resumeEchoUntil = 0;
                resumeFlush = false;
                queue.flush();
                command('Z', deferredNext); // Resume echo expired without a start.
            }
            if (const auto error = queue.workerError(); !error.empty()) {
                roomFault("queue-worker: " + error);
                continue;
            }
            append();
            advanceSelections();
            observe();
            append();
            advanceSelections();
            trimHistory();
            reconcileWindow();
            updateBackupRest();
        } catch (const TransportChanged &) {
            // Abandon stale navigation and give the ordinary observer the next decision.
            lmsNavigation = navigationSelecting = waitingForPlay = false;
            rowOwner.clearNavigationTarget();
            ownUntil = {};
            cachedPosition.clear();
            fastPoll();
            // Observe even during admission. Block another acquisition until
            // the live source has been checked by the normal poll.
            if (!started) {
                sourceAway = !ownership.active();
                started = true;
                expectedState = "PLAYING";
            }
        } catch (const QueueRoomClosing &) {
            break;
        } catch (const SpeakerUnreachable &) {
            roomFault("speaker-unreachable");
            unansweredReads = 0;
            *lastSpeakerLife = 0;
        } catch (const queue_audio::ItemCancelled &) {
            // Producer cancellation raced a snapshot; observe the next run.
        } catch (const std::exception &e) {
            if (sourceAway && started && !externalReleased) {
                externalStop("speaker-source-change");
                continue;
            }
            if (roomStopped) continue;
            fault = e.what();
            logQueue("relay fault=" + fault);
            const bool trackFault = dynamic_cast<const TrackFault *>(&e) != nullptr;
            if (!trackFault) {
                roomFault(fault, fault.compare(0, 17, "room-group-member") == 0);
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            while (!trackFaults.empty() && now - trackFaults.front() > std::chrono::seconds(10))
                trackFaults.pop_front();
            trackFaults.push_back(now);
            if (trackFaults.size() >= 2) {
                logQueue("track-fault-limit: two track faults within 10 s; stopping room");
                roomFault("track-fault-limit");
                continue;
            }
            faulted = true;
            try { release(!externalReleased); }
            catch (const std::exception &cleanup) { logQueue(cleanup.what()); }
            queue.failQueueTrack();
            publish();
        }
    }
    shadow.closeIfStopped(roomStopped);
    if (roomStopped) return;
    try {
        release(ownership.active() && !externalReleased);
    } catch (const std::exception &e) {
        logQueue("release failed=" + std::string(e.what()));
    }
    shadow.endTurn(true);
}
} // namespace bridge
