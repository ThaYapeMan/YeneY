// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
#include "podcast_title.h"
#include "podcast_settings.h"
namespace bridge {
std::optional<yeney::FlacSourceInfo> QueueRoom::Impl::sourceInfo(uint64_t occurrence,
                                                                 std::optional<yeney::FlacSourceInfo> info) {
    std::string id;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        const auto found = rowOwner.sourceTrack(occurrence);
        if (!found)
            return info;
        id = found->id;
        if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos)
            return info;
        if (info) {
            flacCounts[id] = *info;
            return info;
        }
        auto cached = flacCounts.find(id);
        if (cached != flacCounts.end())
            return cached->second;
    }
    // Metadata only, never PCM/audio from this request. Headerless native
    // seeks retain the original source's frame number, not a Range offset.
    auto result = upnp::httpRequest("GET", {host, "/music/" + id + "/download", 9000},
                                    {{"Range", "bytes=0-8191"}}, {}, 700);
    if ((result.status != 200 && result.status != 206) || !result.error.empty() || result.body.size() < 42)
        return std::nullopt;
    auto p = reinterpret_cast<const unsigned char *>(result.body.data());
    if (std::string(result.body.data(), 4) != "fLaC" || (p[4] & 127) || p[5] || p[6] || p[7] != 34)
        return std::nullopt;
    yeney::FlacSourceInfo fetched;
    fetched.fixedBlockSize = unsigned(p[10]) * 256 + p[11];
    fetched.totalSamples = p[21] & 15;
    for (unsigned n = 22; n < 26; ++n)
        fetched.totalSamples = (fetched.totalSamples << 8) | p[n];
    if (!fetched.totalSamples || fetched.fixedBlockSize < 16)
        return std::nullopt;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        flacCounts[id] = fetched;
    }
    logQueue("native FLAC exact metadata track_id=" + id +
             " source_frames=" + std::to_string(fetched.totalSamples));
    return fetched;
}
void QueueRoom::Impl::relayEvents(bool enabled) {
    // Keep the fence across relay/stream handoffs: a delayed queue edit must
    // not look like a foreign-source takeover to the continuous stream path.
    speaker->queueEvents([dirty = eventDirty, changes = speakerChanges,
                          ws = std::weak_ptr<WebsocketSpeakerPosition>(websocketPosition),
                          controller = speaker.get(), enabled](const upnp::GenaEvent &event) {
        if (event.service == upnp::Service::ZoneGroupTopology) {
            auto source = ws.lock();
            if (source) {
                const auto current = controller->speaker();
                const auto next = std::find_if(event.topology.begin(), event.topology.end(),
                    [&](const auto &candidate) { return candidate.uuid == current.uuid; });
                if (next != event.topology.end() &&
                    (next->ip != current.ip || next->coordinator != current.coordinator ||
                     !std::is_permutation(next->members.begin(), next->members.end(),
                                          current.members.begin(), current.members.end())))
                    source->groupChanged();
            }
        }
        if (event.service == upnp::Service::AVTransport) {
            if (!changes->event(event)) return false;
            if (enabled) *dirty = true;
        }
        return true;
    }, enabled);
}
void QueueRoom::Impl::received(const yeney::Command &c) {
    if (c.letter == 's') {
        if (milliseconds() < resumeEchoUntil && resumeFlush) {
            selectionDeferred = false;
            return;
        }
        if (!selectionDeferred.exchange(true)) {
            std::lock_guard<std::mutex> lock(mutex);
            if (backup.enabled && (backupRest.load() & 1)) ++backupRest;
            requestedCommand = c;
            commands.push_back({'I', rowOwner.nextRequest()});
            changed.notify_all();
        }
    } else {
        if (backup.enabled && c.letter == 'u') {
            std::lock_guard<std::mutex> lock(mutex);
            if (backupRest.load() & 1) ++backupRest;
        }
        if (c.letter == 'q') {
            exactPosition.supersede();
            bool unopened = false;
            const auto latest = queue.latestOccurrence();
            rowOwner.cancelSourceThrough(latest);
            if (paths.isRelay() && latest && nativeInputOccurrence != latest) {
                const auto records = queue.snapshot();
                const auto producer = std::find_if(records.begin(), records.end(), [latest](const auto &record) {
                    return record.source.occurrence == latest;
                });
                unopened = producer == records.end() ||
                    (!producer->item && producer->fault.empty() && producer->incomplete.empty());
            }
            std::lock_guard<std::mutex> lock(mutex);
            if (unopened) {
                // Preserve the legacy shared-source cancellation guard. Native
                // immutable input has no dependency on this retirement window.
                cancelledHeaderUntil = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(queue_audio::QueueWindow::settleMs);
                logQueue("producer cancellation occurrence=" + std::to_string(latest) +
                         " admission_delay_ms=" + std::to_string(queue_audio::QueueWindow::settleMs));
            }
            rowOwner.cancelRequest();
            paths.cancelSelection();
            selectionDeferred = false;
            if (!paths.isRelay()) {
                commands.push_back({'Q', 0});
                changed.notify_all();
            }
        }
        shadow.streamControl(c.letter, paths.isRelay());
        paths.command(c);
    }
}
void QueueRoom::Impl::beginSelection(uint64_t request) {
    std::lock_guard<std::mutex> lock(mutex);
    if (request != rowOwner.currentRequest())
        return;
    if (roomStopped && !stopAcknowledged && fault == "speaker-unreachable") {
        selectionDeferred = false;
        return;
    }
    if (stoppedPlay && stopAcknowledged) roomStopped = false;
    selectedRequest = request;
    selectedCommand = requestedCommand;
    navigationSelecting = navigationDeadline != std::chrono::steady_clock::time_point{};
    navigationDeadline = {}; // A paired start now owns the pending navigation.
    selecting = true;
    selectionKnown = false;
    // A handoff temporarily releases transport before its new renderer is
    // confirmed. A fast source may already deliver its successor then; that
    // remains a track boundary, rather than a fresh play of the current index.
    selectedNewPlay = !remoteNaturalSuccessor && (stoppedPlay ||
        (state == "STOPPED" && (handoffAt == std::chrono::steady_clock::time_point{} || externalReleased || faulted)));
    remoteNaturalSuccessor = false;
}
// Streams with more than one row per track and capped playlists keep the
// existing editor because its segment and ownership rules still apply.
bool QueueRoom::Impl::localShuffle(const queue_audio::PlaylistSnapshot &snapshot) const {
    return snapshot.entries.size() <= window.cap() &&
        std::all_of(snapshot.entries.begin(), snapshot.entries.end(), [](const auto &track) {
            return track.finiteRemote() && !remotePlaybackSource(track.id, track.remote, track.url);
        });
}

// A shuffle replaces decode-ahead while LMS still names the audible row.
// Only a permutation of the same playlist can bypass the controller-move fence.
bool QueueRoom::Impl::shuffledAhead(const queue_audio::PlaylistSnapshot &snapshot) const {
    const auto &tracks = snapshot.entries;
    if (snapshot.shuffle == playlist.shuffle || tracks.size() != playlist.entries.size() ||
        !localShuffle(snapshot) || snapshot.index >= tracks.size()) return false;
    const auto &items = rowOwner.layout();
    const auto heard = std::find_if(items.begin(), items.end(), [this](const auto &row) {
        return row.stream == current;
    });
    if (heard == items.end() || heard->sourceUrl != tracks[snapshot.index].url) return false;
    return std::is_permutation(tracks.begin(), tracks.end(), playlist.entries.begin(),
        [](const auto &a, const auto &b) { return a.id == b.id && a.url == b.url; });
}

// A different controller target must still wait for its own q+s (I1).
bool QueueRoom::Impl::supersededProducer(const queue_audio::PlaylistSnapshot &snapshot) const {
    if (selectedNewPlay || navigationSelecting || selectedSourceIndex < 0 ||
        snapshot.index == unsigned(selectedSourceIndex) || shuffledAhead(snapshot)) return false;
    logQueue("admission superseded reason=controller-index producer_index=" +
        std::to_string(selectedSourceIndex) + " snapshot_index=" + std::to_string(snapshot.index));
    return true;
}

void QueueRoom::Impl::selectPath() {
    const auto &items = rowOwner.layout();
    if (!selecting || selectedRequest != rowOwner.currentRequest())
        return;
    if (!selectionKnown && snapshotRetryExpired()) return;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (std::chrono::steady_clock::now() < cancelledHeaderUntil) return;
    }
    if (!selectionKnown) {
        if (externalReleased && (ownership.active() || retainedRows)) release();
        if (!ownership.active()) {
            const auto live = coordinator.currentRoom();
            if (live.coordinator != room.name) {
                if (!roomStopped) {
                    std::printf("yeney: room is group member room=%s coordinator=%s; not playing\n",
                                room.name.c_str(), live.coordinator.c_str());
                    roomFault("group-member", true);
                }
                selecting = false;
                return;
            }
        }
        coordinator.reuseOwnershipIdentity();
        roomStopped = false;

        queue_audio::PlaylistEntry track;
        selectedIndex = -1;
        try {
            auto snapshot = readPlaylist(true);
            if (!acceptSnapshot(snapshot, true) || selectedRequest != rowOwner.currentRequest()) return;
            for (const auto &pending : rowOwner.selectionSnapshot()) {
                if (pending.second.phase != Selection::Producing ||
                    !pending.second.commandRequest || pending.second.commandRequest->load() != selectedRequest) continue;
                const auto slot = window.find(pending.second.token);
                if (snapshot.index != pending.first || !slot || pending.first >= snapshot.entries.size() ||
                    snapshot.entries[pending.first].url != slot->track.url) {
                    // This is the q+s response to our command, but LMS already
                    // exposes a newer controller selection. Keep its HTTP
                    // request unopened until that controller's own q+s arrives.
                    logQueue("admission superseded reason=selection-source lms_index=" +
                        std::to_string(pending.first) + " snapshot_index=" + std::to_string(snapshot.index) +
                        " request=" + std::to_string(selectedRequest));
                    return;
                }
            }
            if (selectedNewPlay && snapshot.waitingToPlay && snapshot.index < snapshot.entries.size()) {
                const auto &entry = snapshot.entries[snapshot.index];
                if (entry.url.compare(0, 10, "podcast://") == 0 && !entry.finiteRemote()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (metadataWaitRequest != selectedRequest) {
                        metadataWaitRequest = selectedRequest;
                        metadataWaitUntil = now + std::chrono::seconds(1);
                        logQueue("source metadata pending reason=podcast-startup");
                    }
                    if (now < metadataWaitUntil) return;
                }
            }
            const bool generationChange = started && (selectedNewPlay || navigationSelecting) && !playlist.entries.empty() &&
                (snapshot.entries.size() != playlist.entries.size() ||
                 !std::equal(snapshot.entries.begin(), snapshot.entries.end(), playlist.entries.begin(),
                    [](const auto &a, const auto &b) { return a.id == b.id && a.url == b.url; }));
            if (generationChange) {
                const auto edits = queueEdits;
                release(true);
                firstStream = queue.latestOccurrence() + 1;
                navigationSelecting = false;
                selectedNewPlay = true;
                generationRebuildEdits = edits;
            }
            if (lmsNavigation) {
                for (const auto &[index, pending] : rowOwner.selectionSnapshot()) {
                    bool supplied = false;
                    if (index != snapshot.index && pending.phase == Selection::Producing) {
                        // The controller selected a different index before
                        // this app command's producer arrived. Retain its live
                        // declaration, but it cannot authorize treating a later
                        // controller return as the old app command's echo.
                        if (rowOwner.retireAppEcho(pending.token))
                            logQueue("selection echo retired reason=controller-index lms_index=" +
                                std::to_string(index) + " target_index=" + std::to_string(snapshot.index));
                        const auto lazy = rowOwner.lazyRow(pending.token);
                        const auto item = !lazy ? nullptr : lazy->ready();
                        if (item) {
                            try {
                                const auto length = item->contentLength();
                                supplied = length && (item->descriptor().kind == queue_audio::PromiseKind::UpperBound ?
                                    item->finished() : item->producedFrames() >= (*length - 44) / 6);
                            } catch (const std::exception &) { /* Admission observes source faults separately. */ }
                        }
                    }
                    if (supplied) rowOwner.retireSelection(index);
                }
            }
            if (supersededProducer(snapshot)) return;
            playlist = std::move(snapshot);
            window.reconcile(playlist);
            // Reject a controller start here. Decode-ahead has a different
            // boundary below because the last mirrored track is still audible.
            if (playlist.index >= window.cap()) {
                selecting = false;
                speakerCommand("stop", "playlist-limit");
                return;
            }
            const auto selection = rowOwner.selectionAt(playlist.index);
            const auto pairing = selection && selection->phase == Selection::Producing;
            auto index = playlist.index;
            if (!navigationSelecting && !pairing && !selectedNewPlay) {
                // Status still names the audible row during decode-ahead.
                // Repeat-one and repeat-all determine the incoming producer,
                // including the wrap before the speaker reaches the boundary.
                if (playlist.entries.size() > window.cap() && index + 1 == window.cap()) {
                    // Leave the successor unopened. The speaker owns the end.
                    selecting = false;
                    return;
                }
                index = playlist.successor(index);
            }
            if (navigationSelecting && pairing && playlist.mode != "stop" &&
                rowOwner.appCommands(selection->token)) {
                std::lock_guard<std::mutex> sourceLock(sourceMutex);
                const auto pending = std::find_if(items.begin(), items.end(), [&](const auto &entry) {
                    const auto identity = rowOwner.sourceToken(entry.owner ? entry.owner : entry.stream);
                    return !entry.item && identity && *identity == selection->token;
                });
                if (pending != items.end()) lmsNavigation = navigationSelecting = false;
            }
            if (index < playlist.entries.size()) {
                track = playlist.entries[index];
                selectedIndex = int(index);
            }
        } catch (const std::exception &e) {
            if (snapshotRefusal && snapshotRefusal->request == selectedRequest) {
                snapshotRetryExpired();
                return;
            }
            logQueue("source metadata unavailable; using stream: " + std::string(e.what()));
        }
        if (selectedRequest != rowOwner.currentRequest()) {
            selecting = false;
            return;
        }
        if (remotePlaybackSource(track.id, track.remote, track.url) && !track.url.empty()) {
            if (track.finiteRemote() && selectedIndex == int(playlist.index) &&
                std::isfinite(playlist.duration) && playlist.duration > track.duration) {
                logQueue("duration inconsistent entry_s=" + std::to_string(track.duration) +
                         " status_s=" + std::to_string(playlist.duration) + " decision=larger-status-bound");
                track.duration = playlist.duration;
            }
            if (track.finiteRemote()) {
                auto identity = track.url;
                const auto marker = identity.rfind("{from=");
                if (marker != std::string::npos && identity.back() == '}') identity.resize(marker);
                auto known = plainRemoteTitles.find(identity);
                if (known == plainRemoteTitles.end() || !known->second.complete) {
                    if (known != plainRemoteTitles.end()) logQueue("podcast metadata step=cache reason=cache hit without podcast fields; fresh lookup");
                    PodcastFields fields{roomPodcastSettings()[0].enabled ? track.plainTitle() : track.title,{}, {},
                        track.url.compare(0,10,"podcast://") != 0};
                    if (track.url.compare(0,10,"podcast://") == 0) {
                        try {
                            std::string diagnostic;
                            if (auto metadata = queue_audio::podcastMetadata(host,mac,track.title,&diagnostic)) {
                                fields={metadata->title,metadata->podcast,metadata->publisher,
                                    !metadata->podcast.empty() && !metadata->publisher.empty()};
                                logQueue("title source=podcast-menu");
                                if (!diagnostic.empty()) logQueue("podcast metadata step=" + diagnostic);
                            } else logQueue("podcast metadata step=" + diagnostic);
                        } catch (const std::exception &) { logQueue("podcast metadata step=lookup reason=exception"); }
                    }
                    plainRemoteTitles[identity]=std::move(fields);
                    known = plainRemoteTitles.find(identity);
                }
                if (roomPodcastSettings()[0].enabled) track.title = known->second.title;
                if (track.artist.empty() && roomPodcastSettings()[1].enabled) track.artist = known->second.artist;
                if (track.album.empty() && roomPodcastSettings()[2].enabled) track.album = known->second.album;
            }
        }
        if (selectedRequest != rowOwner.currentRequest()) { selecting = false;return; }
        selectedLocal = !remotePlaybackSource(track.id, track.remote, track.url) || track.finiteRemote();
        // Retain the status clock for diagnostics only. Remote promises never
        // subtract this possibly previous-run value.
        const auto selection = selectedIndex < 0 ? std::nullopt : rowOwner.selectionAt(unsigned(selectedIndex));
        if (selection && selection->phase == Selection::Producing &&
            selection->rewindMs)
            track.startOffsetMs = uint32_t(*selection->rewindMs);
        else if (selection && selection->phase == Selection::Producing &&
                 selection->commandRequest && selection->commandRequest->load() == selectedRequest)
            track.startOffsetMs = 0; // Our playlist-index response starts its selected row.
        else if (selectedNewPlay) {
            bool sameAudible = false;
            {
                std::lock_guard<std::mutex> lock(sourceMutex);
                for (const auto &entry : items) if (entry.stream == current && entry.sourceUrl == track.url) {
                    const auto index = rowOwner.sourceIndex(entry.owner ? entry.owner : entry.stream);
                    sameAudible = navigationSelecting ? selectedIndex == int(navigationFrom) :
                        index && selectedIndex == int(*index);
                }
            }
            // Decode-ahead can already describe a different producer. Seek
            // authority belongs to the audible row, never that future source.
            if (selectedSourceIndex < 0 || sameAudible) track.startOffsetMs = playlist.timeMs;
            if (playlist.timeMs)
                logQueue("selection clock lms_index=" + std::to_string(selectedIndex) +
                    " decision=" + (sameAudible ? "audible-seek" : "new-row") +
                    " source_offset_ms=" + std::to_string(track.startOffsetMs));
        }
        {
            std::lock_guard<std::mutex> lock(sourceMutex);
            selectedTrack = track;
            selectedSourceIndex = selectedIndex;
            const auto slot = selectedIndex < 0 ? std::nullopt : window.atIndex(unsigned(selectedIndex));
            selectedToken = slot ? slot->token : 0;
        }
        shadow.start(selectedIndex, track.startOffsetMs);
        selectionKnown = true;
        if (!selectedNewPlay && selectedLocal != paths.isRelay()) {
            paths.waitBoundary(state == "STOPPED" && started && expectedState == "STOPPED");
            logQueue("path-pending path=" + std::string(selectedLocal ? "relay" : "stream") +
                     " waiting=audible-end");
        }
    }
    const bool switching = selectedLocal != paths.isRelay();
    if (switching && !selectedNewPlay && !paths.atBoundary())
        return;
    if (switching) {
        if (!selectedNewPlay)
            handoffAt = std::chrono::steady_clock::now();
        if (paths.isRelay()) {
            release(ownership.active());
            queue.flush();
            queue.waitIdle();
        } else {
            yeney_queue_stream_handoff();
            shadow.stop();
            speaker->stop();
        }
        relayEvents(selectedLocal);
    }
    bool continues = false;
    if (selectedIndex >= 0 && unsigned(selectedIndex + 1) < window.cap() &&
        size_t(selectedIndex + 1) < playlist.entries.size()) {
        const auto &next = playlist.entries[size_t(selectedIndex + 1)];
        continues = (!remotePlaybackSource(next.id, next.remote, next.url) || next.finiteRemote()) == selectedLocal;
    }
    // Continuous streams have no owned track boundary to repeat.
    if (!selectedLocal && playlist.repeat && repeatExclusion != "stream") {
        repeatExclusion = "stream";
        logQueue("repeat unsupported reason=stream");
    }
    paths.mayContinue(continues);
    metadataIndex = !selectedLocal && !selectedNewPlay ? selectedIndex : -1;
    pathReason = selectedLocal ? (remotePlaybackSource(selectedTrack.id, selectedTrack.remote, selectedTrack.url)
                                     ? "remote-finite" : "local-source") : "remote-source";
    logQueue("path=" + std::string(selectedLocal ? "relay" : "stream") + " reason=" + pathReason +
             " boundary=" + (selectedNewPlay ? "new-play" : "track-end"));
    const auto first = selectedLocal ? queue.latestOccurrence() + 1 : 0;
    if (selectedLocal) command('s', first);
    // Core resets only at a class boundary, without HELO or an LMS command.
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!rowOwner.commitSource({selectedTrack, selectedSourceIndex, selectedToken, selectedCommand.value},
                                   selectedRequest, first, navigationSelecting)) {
            selecting = false;
            return;
        }
        const auto selection = selectedIndex < 0 ? std::nullopt : rowOwner.selectionAt(unsigned(selectedIndex));
        if (selectedLocal && !switching && lmsNavigation && navigationSelecting &&
            selectedIndex == int(navigationFrom) && selectedTrack.startOffsetMs &&
            (!selection || (selection->phase != Selection::Producing && !selection->rewindMs)))
            exactPosition.arm(selectedRequest, selectedIndex, selectedTrack.id, selectedTrack.url,
                              queue_audio::QueueWindow::settleMs);
        paths.select(selectedLocal, switching, selectedCommand);
        selectionDeferred = false;
    }
    stoppedPlay = false;
    selecting = selectionKnown = false;
    publish();
}
void QueueRoom::Impl::handoffComplete() {
    const auto gap =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - handoffAt)
            .count();
    logQueue("path-handoff path=" + std::string(paths.isRelay() ? "relay" : "stream") +
             " gap_ms=" + std::to_string(gap));
    handoffAt = {};
}
} // namespace bridge
