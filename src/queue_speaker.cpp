// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
namespace bridge {
void QueueRoom::Impl::externalStop(const std::string &reason) {
    if (externalReleased) return;
    logQueue("end decision=external-stop reason=" + reason + " occurrence=" + std::to_string(current) +
             " source_class=" + takeoverSource + " elapsed_s=" + std::to_string(lastElapsed));
    expectedState = "STOPPED";
    finitePause = false;
    pausedFlushRetained = false;
    remoteNaturalSuccessor = false;
    resumeEchoUntil = 0;
    resumeFlush = false;
    deferredStop = {};

    coordinator.invalidateIdentity();
    externalReleased = true;
    stopAcknowledged = false;
    firstStream = queue.latestOccurrence() + 1;
    sourceAway = sourceAway || reason == "speaker-source-change";
    if (sourceAway) {
        logQueue("external takeover: source=" + takeoverSource);
        logQueue("crossfade restore skipped: transport owned by " + takeoverSource);
    }

    release(false, true, sourceAway && paths.isRelay() && ownership.active());
    speakerCommand("stop", reason);
}
// Bound playback by the last audible segment and all produced episode audio.
QueueRoom::Impl::EndEvidence QueueRoom::Impl::endEvidence(
    Row it, Row previousItem, bool finalItem, bool cancelledCurrent,
    uint64_t reportedElapsed, const std::string &transport) {
    const auto &items = rowOwner.layout();
    const auto elapsed = it == previousItem ? std::max(lastElapsed, reportedElapsed) : lastElapsed;
    uint64_t realEnd = finalItem ? previousItem->frames : 0;
    if (finalItem && !cancelledCurrent && previousItem->item->descriptor().kind == queue_audio::PromiseKind::UpperBound &&
        previousItem->item->finished()) realEnd = previousItem->item->producedFrames();
    bool episodeComplete = true;
    uint64_t episodeProduced = 0, episodePlayed = 0;
    bool estimatedEpisode = false;
    if (previousItem != items.end()) {
        const auto owner = previousItem->owner ? previousItem->owner : previousItem->stream;
        for (const auto &record : queue.snapshot()) {
            if (record.source.occurrence != owner && record.parent != owner) continue;
            if (!record.estimated) continue;
            estimatedEpisode = true;
            episodeComplete = episodeComplete && record.productionComplete;
            episodeProduced += record.actual;
        }
        episodePlayed = previousItem->segmentOffset +
            std::min(realEnd, (elapsed + 1) * previousItem->item->descriptor().rate);
    }
    if (estimatedEpisode && episodeComplete && finalItem && previousItem->owner && realEnd==0)
        episodePlayed=episodeProduced; // empty deadline fallback: preceding real EOF already played
    const bool nearEnd = finalItem &&
        (!estimatedEpisode || (episodeComplete && episodePlayed >= episodeProduced)) &&
        realEnd <= (elapsed + (estimatedEpisode ? 1 : 2)) * previousItem->item->descriptor().rate;
    const bool naturalEnd = nearEnd && transport == "STOPPED";
    return {elapsed, realEnd, episodeProduced, episodePlayed, episodeComplete, estimatedEpisode, nearEnd, naturalEnd};
}

// Ignore an already completed end and distinguish unplayed episode audio from a normal stop.
bool QueueRoom::Impl::reportStop(const EndEvidence &end, Row previousItem, bool finalItem, const std::string &transport) {
    const auto &items = rowOwner.layout();
    if (end.naturalEnd && state == "STOPPED") return false;
    if (transport == "STOPPED" && state != "STOPPED") {
        logQueue("end decision=" + std::string(end.nearEnd ? "natural" : end.estimated && end.produced > end.played ? "fault-unplayed-audio" : "external-stop") +
                 " occurrence=" + std::to_string(current) + " final=" + std::to_string(finalItem) +
                 " producer_complete=" + std::to_string(end.complete) + " produced_frames=" + std::to_string(end.produced) +
                 " played_bound_frames=" + std::to_string(end.played) + " elapsed_s=" + std::to_string(end.elapsed) +
                 " segment_end_frames=" + std::to_string(end.realEnd));
        if (end.estimated && !end.nearEnd && end.produced > end.played &&
            previousItem != items.end() && previousItem->frames <= (end.elapsed + 1) * previousItem->item->descriptor().rate)
            throw TrackFault("declared boundary stopped with unplayed episode audio");
    }
    return true;
}

// Resolve external transport changes and choose the owned row for the position report.
bool QueueRoom::Impl::resolveObservation(Row &it, Row previousItem, const EndEvidence &end, bool cancelledCurrent,
                                         const std::string &transport, const std::string &avUri, Clock::time_point now,
                                         std::string &mutation) {
    const auto &items = rowOwner.layout();
    const auto transportSource = avUri;
    const bool sourceChanged = cachedMediaUri && transportSource != "x-rincon-queue:" + room.uuid + "#0" &&
                               (!transportSource.empty() || !end.nearEnd);
    const bool missingItem = it == items.end();
    const bool unsolicited = now >= ownUntil && !waitingForPlay;
    if (unsolicited && expectedState != "STOPPED" &&
        (sourceChanged || (!end.nearEnd && (transport == "STOPPED" || missingItem)))) {
        if (cancelledCurrent && !sourceChanged)
            throw TrackFault("queue cancelled item stopped after LMS flush");
        externalStop(sourceChanged ? "speaker-source-change" : "speaker-stop");
        return false;
    }
    if (unsolicited && expectedState == "PLAYING" && transport == "PAUSED_PLAYBACK") {
        expectedState = "PAUSED";
        mutation = "pause 1";
    } else if (unsolicited && expectedState == "PAUSED" && transport == "PLAYING" && !missingItem) {
        expectedState = "PLAYING";
        mutation = "pause 0";
    }
    // A stopped queue may already show its first URI. Finish the last audible row.
    if (end.naturalEnd)
        it = previousItem;
    if (it == items.end())
        return false;
    return true;
}

// A prepared repeat shares the immutable row. Adopt its producer only on
// the playing clock reset, so decode-ahead alone cannot generate STMs.
bool QueueRoom::Impl::repeatClock(size_t row, uint64_t positionMs) {
    const auto &entry = rowOwner.layout()[row];
    if (repeatMode != "REPEAT_ONE" && !(repeatMode == "REPEAT_ALL" && rowOwner.layout().size() == 1))
        return false;
    if (positionMs >= 1500 || lastElapsed <= positionMs / 1000 ||
        entry.frames > (lastElapsed + 2) * entry.item->descriptor().rate) return false;
    for (const auto &record : queue.snapshot()) {
        if (record.source.occurrence <= current || !record.pairedFrom || record.item != entry.item ||
            record.parent || record.seekPositionMs || record.originMs) continue;
        using Production = queue_audio::QueueRowOwner::Production;
        const auto result = rowOwner.producerOutcome(record);
        if (result != Production::Writing && result != Production::Complete) continue;
        std::lock_guard<std::mutex> lock(sourceMutex);
        rowOwner.rebindClock(row, record.source.occurrence);
        logQueue("natural repeat occurrence=" + std::to_string(entry.stream));
        return true;
    }
    // A late switch can leave LMS without the repeated producer. Report
    // the observed rewind via the same owned selection as an app rewind.
    const auto owner = entry.owner ? entry.owner : entry.stream;
    const auto index = rowOwner.sourceIndex(owner);
    const auto token = rowOwner.sourceToken(owner);
    if (!index || !token) return false;
    rowOwner.enqueueSelection(*index, *token, 0);
    advanceSelections();
    return true;
}

// Confirm the continuous URI before acknowledging the stream handoff.
void QueueRoom::Impl::observeStream() {
    auto info = speaker->transportInfo();
    std::string uri;
    if (handoffAt != std::chrono::steady_clock::time_point{}) {
        if (!speaker->readTransportInfo(info) || !speaker->currentUri(uri))
            return;
        if (uri != streamUrl())
            return;
    }
    const auto next = info.state == "PLAYING"           ? "PLAYING"
                      : info.state == "PAUSED_PLAYBACK" ? "PAUSED"
                                                        : "STOPPED";
    shadow.state(next);
    if (state != next) {
        state = next;
        publish();
    }
    if (state == "PLAYING" && handoffAt != std::chrono::steady_clock::time_point{})
        handoffComplete();
}

// Observe only an owned relay after stream handoff and producer admission (I1).
bool QueueRoom::Impl::canObserveQueue() {
    const auto live = speaker->speaker();
    if (live.coordinator != room.name && (!stoppedPlay || started || state == "PLAYING" || state == "PAUSED") && !externalReleased) {
        takeoverSource = "other-group member";
        externalStop("speaker-source-change");
        return false;
    }
    if (!paths.isRelay()) {
        observeStream();
        return false;
    }
    if (!started || faulted)
        return false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (selecting && std::chrono::steady_clock::now() < cancelledHeaderUntil) return false;
    }
    // Producer admission and live lazy requests take priority over routine
    // SOAP polling. Writes still retain their topology/ownership fences.
    if (!selecting && (lmsNavigation || rowOwner.waitingForSelectionPublication())) return false;
    return true;
}

// Let a new control supersede a speaker read before committing it (I1).
bool QueueRoom::Impl::observationPending() {
    std::lock_guard<std::mutex> lock(mutex);
    return !commands.empty();
}

struct QueueRoom::Impl::ClockReading {
    Clock::time_point now;
    std::pair<std::shared_ptr<SpeakerPosition>, std::optional<SpeakerPositionSample>> selectedPosition;
    std::optional<SpeakerPositionSample> precise;
    bool waitingForPosition, rendererObservationConfirmed, positionSourceChanged, websocketEvent, event;
};

// Wait for a sample at or after the renderer seek before changing the clock (I4, I5).
bool QueueRoom::Impl::selectPosition(ClockReading &clock) {
    clock.now = std::chrono::steady_clock::now();
    clock.selectedPosition = positionSources.select(positionMonotonic());
    clock.precise = clock.selectedPosition.first && std::string(clock.selectedPosition.first->precision()) == "ms" ?
        clock.selectedPosition.second : std::nullopt;
    clock.waitingForPosition = clock.precise && clock.precise->held && mapSpeakerState(clock.precise->rawState) != "STOPPED";
    if (clock.precise && clock.precise->held && !clock.waitingForPosition) clock.precise.reset();
    if (clock.precise && rendererObservationAfter && clock.precise->observedAt < rendererObservationAfter)
        return false;
    clock.rendererObservationConfirmed = clock.precise && rendererObservationAfter;
    if (clock.rendererObservationConfirmed) rendererObservationAfter = 0;
    return true;
}

// Reset fitted time only when the position source changes (I5).
void QueueRoom::Impl::publishPositionSource(ClockReading &clock) {
    const std::string source = clock.selectedPosition.first ? clock.selectedPosition.first->name() : "upnp";
    clock.positionSourceChanged = activePositionSource != source;
    const std::string reason = clock.precise ? (websocketPosition ? websocketPosition->connectionState() : "local-api-ready") : websocketPosition ? websocketPosition->failure() : "configured";
    const bool reasonChanged = activePositionReason != reason;
    activePositionReason = reason;
    const double reasonNow = positionMonotonic();
    if (!clock.precise && websocketPosition && positionFailureLog.due(reasonNow, websocketPosition->failureCount()) && !clock.positionSourceChanged) {
        logQueue("position source=" + source + " reason=" + reason);
    }
    if (reasonChanged && !clock.positionSourceChanged) publish();
    if (clock.positionSourceChanged) {
        activePositionSource = source;
        activePositionPrecision = clock.selectedPosition.first ? clock.selectedPosition.first->precision() : "second";
        queue.positionClock(0, {});
        previousPrecisePosition.reset();
        logQueue("position source=" + source + " reason=" + reason);
        publish();
    }
}

// Publish changed diagnostics and remember which speaker events need a poll.
void QueueRoom::Impl::consumeSpeakerEvents(ClockReading &clock) {
    clock.websocketEvent = false;
    if (websocketPosition) {
        for (const auto &sample : websocketPosition->takeEvents()) {
            logQueue("speaker event itemId=" + sample.item + " position_ms=" + std::to_string(sample.positionMs) +
                " previousItemId=" + sample.previousItem + " previousPositionMillis=" +
                (sample.previousPositionMs ? std::to_string(*sample.previousPositionMs) : "unavailable"));
            // The identity read may finish after buffering. Keep the time of
            // the actual landing even if the next fit already shows playback.
            if (fractionalSeek && rendererSeekPosition && clock.precise && sample.item == clock.precise->item &&
                sample.sampleTime >= rendererSeekPosition->issued && sample.positionMs == rendererSeekPosition->targetMs)
                fractionalSeek->landedAt = sample.sampleTime;
            const auto length = websocketExactLengths.find(sample.previousItem);
            if (sample.previousPositionMs && length != websocketExactLengths.end() &&
                (sample.item != sample.previousItem || sample.state == "STOPPED") &&
                *sample.previousPositionMs >= length->second - 1000)
                logQueue("speaker finished itemId=" + sample.previousItem + " last_position_ms=" +
                    std::to_string(*sample.previousPositionMs) + " exact_promised_ms=" + std::to_string(length->second));
        }
        const auto diagnosticRevision = websocketPosition->diagnosticRevision();
        if (diagnosticRevision != websocketDiagnosticRevision) {
            websocketDiagnosticRevision = diagnosticRevision;
            publish();
        }
        const auto revision = websocketPosition->revision();
        clock.websocketEvent = revision != websocketRevision;
        websocketRevision = revision;
        if (clock.websocketEvent || clock.now >= nextPositionStatus) {
            nextPositionStatus = clock.now + std::chrono::seconds(1);
            publish();
        }
    }
}

// Keep the held position fresh while buffering and throttle routine polls (I5).
bool QueueRoom::Impl::pollDue(ClockReading &clock) {
    if (clock.waitingForPosition) {
        requestStatus();
        return false;
    }
    // LMS keeps extrapolating while the room is playing. Refresh the held
    // BUFFERING coordinate without reporting a pause; the core coalesces
    // requested reports at its existing 50 ms limit.
    if (clock.precise && speakerTransitioning(clock.precise->state)) requestStatus();
    clock.event = eventDirty->exchange(false) || clock.websocketEvent;
    if (!clock.event && clock.now < nextPoll)
        return false;
    nextPoll = clock.now + std::chrono::milliseconds(clock.precise && state != "STOPPED" ? 20 : clock.now < fastUntil ? 100 : pollMs);
    return true;
}

// Cache position, transport and media from one uninterrupted read (I1).
bool QueueRoom::Impl::readIdentity(const ClockReading &clock) {
    const bool observed = coordinator.read([&] {
        nextIdentityPoll = clock.now + std::chrono::seconds(1);
        const auto positionStarted = std::chrono::steady_clock::now();
        const auto p = actions.position().response;
        auto position = speakerChanges->poll(positionStarted,
            {{"CurrentTrack", p.value("Track")}, {"CurrentTrackURI", p.value("TrackURI")},
             {"RelativeTimePosition", p.value("RelTime")}});
        if (observationPending()) return false;
        const auto transportStarted = std::chrono::steady_clock::now();
        const auto transportRevision = speaker->transportRevision();
        const auto info = coordinator.transport("GetTransportInfo", {{"InstanceID", "0"}}).response;
        speaker->observeTransportPoll(transportRevision, info);
        const auto transportFields = speakerChanges->poll(transportStarted,
            {{"TransportState", info.value("CurrentTransportState")},
             {"TransportStatus", info.value("CurrentTransportStatus")}});
        if (observationPending()) return false;
        const auto mediaStarted = std::chrono::steady_clock::now();
        const auto media = coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response;
        const auto mediaFields = speakerChanges->poll(mediaStarted,
            {{"NumberOfTracks", media.value("NrTracks")}, {"AVTransportURI", media.value("CurrentURI")}});
        cachedPositionAt = positionStarted; // Preserve the age of this SOAP sample across precise clock updates.
        cachedPosition = std::move(position);
        cachedTransport = transportFields;
        cachedMedia = mediaFields;
        cachedMediaUri = media.child("CurrentURI");
        return true;
    });
    if (!observed) return false;
    return true;
}

// Refresh stale identity and accept a newer clock only for the same item (I1, I5).
bool QueueRoom::Impl::refreshIdentity(ClockReading &clock) {
    const bool identityPoll = !clock.precise || clock.event || cachedPosition.empty() || clock.now >= nextIdentityPoll ||
        clock.precise->item != lastWebsocketItem ||
        (clock.precise && previousPrecisePosition && clock.precise->state != previousPrecisePosition->state);
    if (!identityPoll) return true;
    if (!readIdentity(clock)) return false;
    clock.now = std::chrono::steady_clock::now();
    if (clock.precise) {
        // The serialized identity requests can span a buffering release.
        // Use the newer clock only for the item whose identity was observed.
        auto fresh = clock.selectedPosition.first->position(positionMonotonic());
        if (fresh && !fresh->held && fresh->item == clock.precise->item) clock.precise = std::move(fresh);
    }
    return true;
}

struct QueueRoom::Impl::TransportReading {
    std::map<std::string, std::string> position;
    std::string uri, avUri, transport, reportedStatus;
};

// Use the owned URI across row renumbering and reject superseded observations (I1).
bool QueueRoom::Impl::identifySource(const ClockReading &clock, TransportReading &reading) {
    const auto &items = rowOwner.layout();
    reading.position = cachedPosition;
    const auto &mediaFields = cachedMedia;
    if (clock.precise) lastWebsocketItem = clock.precise->item;
    // Only this exact owned URI identifies the audible item. CurrentTrack and
    // NumberOfTracks may renumber during our edits without a playback boundary.
    reading.uri = reading.position.at("CurrentTrackURI");
    if (clock.precise && !clock.precise->item.empty() && clock.precise->item.find_first_not_of("0123456789") == std::string::npos &&
        clock.precise->item != reading.position.at("CurrentTrack") && !itemDisagreementLogged) {
        logQueue("speaker itemId disagrees with UPnP row; owned URI wins itemId=" + clock.precise->item + " row=" + reading.position.at("CurrentTrack"));
        itemDisagreementLogged = true;
    }
    if (clock.precise && clock.precise->item == reading.position.at("CurrentTrack")) {
        const auto owned = std::find_if(items.begin(), items.end(), [&](const auto &entry) { return entry.uri == reading.uri; });
        if (owned != items.end() && owned->item) {
            const auto &descriptor = owned->item->descriptor();
            if (descriptor.kind == queue_audio::PromiseKind::Exact && descriptor.promisedFrames && descriptor.rate)
                websocketExactLengths[clock.precise->item] = double(*descriptor.promisedFrames) * 1000 / descriptor.rate;
        }
    }
    reading.avUri = mediaFields.at("AVTransportURI");
    if (cachedMediaUri) {
        sourceAway = !reading.avUri.empty() && reading.avUri != "x-rincon-queue:" + room.uuid + "#0";
        takeoverSource = transportSourceClass(reading.avUri);
    }
    if (!reading.uri.empty() && std::none_of(items.begin(), items.end(), [&](const auto &i) { return i.uri == reading.uri; }))
        sourceAway = true;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!commands.empty())
            return false; // SlimProto arrived while SOAP was in flight.
    }
    return true;
}

// Resolve buffering and playing announcements against the polled state (I5).
void QueueRoom::Impl::resolveBuffering(const ClockReading &clock, TransportReading &reading) {
    const auto &transportFields = cachedTransport;
    const bool buffering = clock.precise && speakerTransitioning(clock.precise->state);
    const auto &polledTransport = transportFields.at("TransportState");
    const bool announcedPlaying = clock.precise && clock.precise->event && speakerPlaying(clock.precise->state) &&
        clock.precise->item == reading.position.at("CurrentTrack") && polledTransport == "TRANSITIONING";
    reading.transport = buffering ? (state == "PAUSED" ? std::string("PAUSED_PLAYBACK") : std::string("PLAYING"))
                                     : announcedPlaying ? "PLAYING" : polledTransport;
    reading.reportedStatus = transportFields.at("TransportStatus");
}

// Release foreign transport before deciding whether a failed Play is a fault (I6).
bool QueueRoom::Impl::acceptTransport(const TransportReading &reading) {
    if (sourceAway) {
        externalStop("speaker-source-change");
        return false; // Neither an error nor the echo guard authorises stopping a foreign source.
    }
    if (!reading.reportedStatus.empty() && reading.reportedStatus != "OK")
        throw std::runtime_error("playback-fault action=Play uri=" + reading.uri +
                                 " TransportStatus=" + reading.reportedStatus);
    if (reading.transport == "TRANSITIONING") return false;
    shadow.state(reading.transport);
    if (waitingForPlay && reading.transport == "STOPPED" &&
        std::chrono::steady_clock::now() - playAt > std::chrono::seconds(3))
        throw std::runtime_error("playback-fault action=Play uri=" + reading.uri +
                                 " TransportStatus=" + reading.reportedStatus + " stopped-after-play");
    return true;
}

struct QueueRoom::Impl::AudibleRows {
    Row it, previousItem, checked;
    bool finalItem, cancelledCurrent, limitStop;
};

// Keep the last audible segment when a stopped queue already shows its first row (I1).
void QueueRoom::Impl::locateAudibleRow(const TransportReading &reading, AudibleRows &rows) {
    const auto &items = rowOwner.layout();
    rows.previousItem =
        std::find_if(items.begin(), items.end(), [&](const auto &i) { return i.stream == current; });
    // A sub-second final continuation may start and finish between polls.
    // Its owned stopped URI is end evidence for the already-audible parent,
    // not a fabricated new LMS track start.
    const bool stoppedContinuation = reading.transport == "STOPPED" && rows.it != items.end() &&
        rows.previousItem != items.end() && rows.it == std::prev(items.end()) && rows.it->owner &&
        rows.it->owner == (rows.previousItem->owner ? rows.previousItem->owner : rows.previousItem->stream);
    if (stoppedContinuation && rows.it != rows.previousItem) {
        rows.previousItem = rows.it;
        lastElapsed = 0; // the previous segment's clock is not this segment's position
    }
    rows.finalItem = rows.previousItem != items.end() && rows.previousItem == std::prev(items.end());
    rows.cancelledCurrent = false;
    // At the limit STOPPED can already show a lazy first row. Check the
    // final audible item so the ordinary end decision still runs.
    rows.limitStop = rows.finalItem && reading.transport == "STOPPED" && playlist.entries.size() > window.cap() &&
        rowOwner.sourceIndex(rows.previousItem->owner ? rows.previousItem->owner : rows.previousItem->stream) == window.cap() - 1;
    rows.checked = rows.it != items.end() && !rows.limitStop ? rows.it : rows.previousItem;
}

// Defer a lazy or evicted row and carry cancellation into the end decision (I1, I6).
bool QueueRoom::Impl::inspectRow(AudibleRows &rows) {
    const auto &items = rowOwner.layout();
    if (rows.checked != items.end() && !rows.checked->item) return false;
    if (rows.checked != items.end()) {
        if (discardEvicted(size_t(rows.checked - items.begin()))) return false;
        try {
            (void)rows.checked->item->contentLength();
        } catch (const queue_audio::ItemCancelled &) {
            if (discardEvicted(size_t(rows.checked - items.begin()))) return false;
            rows.cancelledCurrent = true;
        }
    }
    return true;
}

struct QueueRoom::Impl::SeekReading {
    bool positionValid, rendererPositionConfirmed, preciseSeek, pausedMove;
    uint64_t reportedMs, reportedElapsed;
};

// On return from UPnP the previous fit is gone. A lower whole second on
// the same row still proves a rewind. I5 then compares it to the LMS origin.
static bool movedOnClock(const SpeakerPositionSample &now,
                         const std::optional<SpeakerPositionSample> &previous, uint64_t lastSecond) {
    if (!speakerPlaying(now.state) && !speakerTransitioning(now.state)) return false;
    if (!previous) return now.positionMs >= 0 && now.positionMs < lastSecond * 1000.0;
    return now.item == previous->item && speakerPlaying(previous->state) &&
        std::abs(now.positionMs - previous->positionMs - (now.sampleTime - previous->sampleTime) * 1000) > 150;
}

// A held clock cannot advance naturally. Compare like sources on the same row.
bool QueueRoom::Impl::pausedClockMoved(const ClockReading &clock, const SeekReading &seek) const {
    if (seek.rendererPositionConfirmed || clock.positionSourceChanged) return false;
    if (!clock.precise) return seek.positionValid && seek.reportedElapsed != lastElapsed;
    const auto &now = *clock.precise;
    if (!previousPrecisePosition || previousPrecisePosition->item != now.item || now.state != "PAUSED")
        return false;
    const auto &previous = *previousPrecisePosition;
    if (previous.state == "PAUSED") return uint64_t(previous.positionMs) != seek.reportedMs;
    // UPnP can establish pause before the position feed. Its first paused sample
    // may already contain the drag. Ignore ordinary clock settling as for playing seeks.
    const bool explicitMove = now.event && now.previousItem == now.item && now.previousPositionMs &&
        std::abs(*now.previousPositionMs - now.positionMs) > .5;
    return explicitMove || std::abs(now.positionMs - previous.positionMs) > 150;
}

// Reject an old renderer echo before measuring a speaker seek (I4, I5).
bool QueueRoom::Impl::verifySeek(const ClockReading &clock, const TransportReading &reading, SeekReading &seek) {
    unsigned ph = 0, pm = 0, ps = 0;
    seek.positionValid = sscanf(reading.position.at("RelativeTimePosition").c_str(), "%u:%u:%u", &ph, &pm, &ps) == 3;
    seek.reportedMs = clock.precise ? uint64_t(clock.precise->positionMs) :
        seek.positionValid ? uint64_t(ph * 3600 + pm * 60 + ps) * 1000 : 0;
    if (!clock.precise && seek.positionValid)
        upnpPosition.update({reading.uri, reading.transport, double(seek.reportedMs), positionMonotonic(), 0});
    seek.reportedElapsed = seek.reportedMs / 1000;
    shadow.position(seek.reportedElapsed, seek.positionValid || bool(clock.precise));
    const bool rendererEcho = clock.precise && rendererSeekPosition &&
        clock.precise->sampleTime - rendererSeekPosition->issued < 3;
    seek.rendererPositionConfirmed = clock.rendererObservationConfirmed;
    if (clock.precise && rendererSeekPosition) {
        // Playback cannot advance before the observed landing. Keep the
        // original issue time for the echo deadline and the same 500 ms test.
        const double start = fractionalSeek && fractionalSeek->landedAt ?
            fractionalSeek->landedAt : rendererSeekPosition->issued;
        const auto error = clock.precise->positionMs - rendererSeekPosition->targetMs -
            (speakerPlaying(clock.precise->state) ? std::max(0.0, clock.precise->sampleTime - start) * 1000 : 0);
        if (std::abs(error) <= 500) {
            logQueue("seek verification source=" + activePositionSource + " error_ms=" + std::to_string(error) + " tolerance_ms=500");
            rendererSeekPosition.reset();
            seek.rendererPositionConfirmed = true;
        } else if (rendererEcho) {
            // The fitted clock still describes playback before our renderer
            // seek. Do not announce this producer with that old coordinate.
            return false;
        } else rendererSeekPosition.reset();
    }
    seek.preciseSeek = clock.precise && !rendererEcho &&
        movedOnClock(*clock.precise, previousPrecisePosition, lastElapsed);
    seek.pausedMove = !rendererEcho && pausedClockMoved(clock, seek);
    previousPrecisePosition = clock.precise;
    return true;
}

// Ask LMS to rewind only below the source start offset (I4, I5).
void QueueRoom::Impl::followSpeakerSeek(const AudibleRows &rows, const SeekReading &seek) {
    const auto owner = rows.it->owner ? rows.it->owner : rows.it->stream;
    const auto index = rowOwner.sourceIndex(owner);
    const auto token = rowOwner.sourceToken(owner);
    const auto records = queue.snapshot();
    const auto producer = std::find_if(records.begin(), records.end(), [&](const auto &r) {
        return r.source.occurrence == rows.it->stream;
    });
    if (index && token && producer != records.end()) {
        const auto offset = producer->seekPositionMs;
        // A finite remote WAV starts at its saved source origin even
        // though its informational duration still describes the full item.
        const auto originMs = producer->estimated ? producer->sourceOriginMs : producer->originMs;
        const auto positionMs = uint64_t(originMs) +
            rows.it->segmentOffset * 1000 / rows.it->item->descriptor().rate + seek.reportedMs;
        const bool rewind = positionMs < offset;
        logQueue("speaker-seek lms_index=" + std::to_string(*index) +
            " position_ms=" + std::to_string(positionMs) + " lms_offset_ms=" + std::to_string(offset) +
            " decision=" + (rewind ? "time-command" : "stat") + " lms_commands=" + (rewind ? "1" : "0"));
        if (rewind) {
            // A returning fit can still describe the row before the app drag.
            // Fence it just like a renderer seek, without sending a second Seek.
            rendererObservationAfter = positionMonotonic();
            rowOwner.enqueueSelection(*index, *token, positionMs / 1000 * 1000);
            advanceSelections();
        }
    }
}

// Distinguish a same-row seek from normal progress and a prepared repeat (I3, I4).
void QueueRoom::Impl::detectSpeakerSeek(const ClockReading &clock, const TransportReading &reading, const AudibleRows &rows, const SeekReading &seek) {
    const auto &items = rowOwner.layout();
    const auto playbackAdvance = lastPositionAt == std::chrono::steady_clock::time_point{} ? 0 :
        std::chrono::duration_cast<std::chrono::seconds>(clock.now - lastPositionAt).count();
    if ((seek.positionValid || clock.precise) && rows.it != items.end() && rows.it == rows.previousItem &&
        (reading.transport == "PLAYING" || (clock.precise && speakerTransitioning(clock.precise->state))) && !lmsNavigation && !navigationSelecting &&
        (clock.precise ? seek.preciseSeek : (seek.reportedElapsed < lastElapsed || seek.reportedElapsed > lastElapsed + 2 + uint64_t(playbackAdvance))) &&
        // A natural repeat already has its own frame-zero LMS clock.
        !repeatClock(size_t(rows.it - items.begin()), seek.reportedMs)) {
        followSpeakerSeek(rows, seek);
    }
    if (seek.positionValid || clock.precise) lastPositionAt = clock.now;
}

struct QueueRoom::Impl::PlaybackUpdate {
    yeney::PlaybackState playback;
    uint64_t elapsedMs, previous;
    unsigned rate;
    std::string old;
};

// Map the resolved transport to a playback state and end coordinate (I5).
bool QueueRoom::Impl::choosePlayback(const ClockReading &clock, const TransportReading &reading, const AudibleRows &rows, const SeekReading &seek, const EndEvidence &end, PlaybackUpdate &update) {
    const auto &items = rowOwner.layout();
    update.playback = clock.precise && speakerTransitioning(clock.precise->state) ? (state == "PAUSED" ? yeney::PlaybackState::Paused : yeney::PlaybackState::Playing)
                          : reading.transport == "PLAYING"           ? yeney::PlaybackState::Playing
                          : reading.transport == "PAUSED_PLAYBACK" ? yeney::PlaybackState::Paused
                                                           : yeney::PlaybackState::Stopped;
    if (update.playback == yeney::PlaybackState::Stopped && rows.it != std::prev(items.end()))
        return false;
    update.elapsedMs = reading.transport == "STOPPED" && end.nearEnd ? end.elapsed * 1000 : seek.reportedMs;
    return true;
}

// Poll faster when a row changes or approaches its final frame.
void QueueRoom::Impl::pollNearBoundary(const TransportReading &reading, const AudibleRows &rows, PlaybackUpdate &update) {
    const auto elapsed = update.elapsedMs / 1000;
    if (reading.transport != "STOPPED")
        lastElapsed = elapsed;
    const auto frames = rows.it->frames;
    update.rate = rows.it->item->descriptor().rate;
    if (reading.transport == "PLAYING" && frames <= (elapsed + 3) * update.rate)
        fastPoll();
    if (rows.it->stream != current) {
        fastPoll();
        if (current && reading.transport == "PLAYING" && queue.queueItemProduced(current)) trackFaults.clear();
    }
}

// Restore ordinary polling and remember a possible remote successor.
void QueueRoom::Impl::finishBoundaryPoll(const EndEvidence &end) {
    const bool naturalEnd = end.naturalEnd;
    if (naturalEnd) {
        // The boundary has arrived. Resume ordinary status reads immediately.
        fastUntil = {};
        expectedState = "STOPPED";
        remoteNaturalSuccessor = end.estimated && selectedIndex >= 0 &&
            size_t(selectedIndex+1) < playlist.entries.size();
    }
}

// Bind the selection acknowledgement to the occurrence actually heard (I1).
void QueueRoom::Impl::acknowledgePlayback(const AudibleRows &rows, PlaybackUpdate &update) {
    update.previous = current;
    update.old = state;
    current = rows.it->stream;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        const auto owner = rows.it->owner ? rows.it->owner : rows.it->stream;
        const auto index = rowOwner.sourceIndex(owner);
        const auto token = rowOwner.sourceToken(owner);
        if (index && token) rowOwner.acknowledgeObservation(*index, *token, current);
    }
    if (current != update.previous) windowDirty = true; // Refill lookahead on the audible boundary itself.
    state = update.playback == yeney::PlaybackState::Playing  ? "PLAYING"
            : update.playback == yeney::PlaybackState::Paused ? "PAUSED"
                                                       : "STOPPED";
}

// Derive the remote resume coordinate from the same LMS source (I5).
std::optional<int64_t> QueueRoom::Impl::remotePauseTime(const AudibleRows &rows, const PlaybackUpdate &update, const std::string &mutation) {
    std::optional<int64_t> pauseTime;
    if (mutation == "pause 1" && pathReason == "remote-finite") {
        try {
            const auto snapshot = readPlaylist();
            const auto owner = rows.it->owner ? rows.it->owner : rows.it->stream;
            const auto before = queue.audibleElapsedMs(owner);
            if (before && snapshot.index < snapshot.entries.size() &&
                snapshot.entries[snapshot.index].url == rows.it->sourceUrl)
                pauseTime = int64_t(snapshot.timeMs) + int64_t(rows.it->segmentOffset * 1000 / update.rate + update.elapsedMs) - *before;
        } catch (const std::exception &) { logQueue("pause position baseline unavailable"); }
    }
    return pauseTime;
}

// Confirm the selected row even while its clock is held for buffering (I5).
bool QueueRoom::Impl::reportPlayback(const ClockReading &clock, const AudibleRows &rows, const EndEvidence &end, const PlaybackUpdate &update) {
    const bool naturalEnd = end.naturalEnd;
    if (naturalEnd && rows.limitStop) {
        // LMS has queued another stream. STMu alone leaves it playing, so
        // send one explicit stop in place of the ordinary drained signal.
        remoteNaturalSuccessor = false;
        publish();
        if (!observationPending()) speakerCommand("stop", "playlist-limit");
        return false;
    }
    const auto frame = naturalEnd ? end.realEnd : update.elapsedMs * update.rate / 1000;
    queue.speakerPosition(current, frame, update.playback, std::exchange(recoveredSpeakerPosition, false),
                          clock.precise && (!speakerPlaying(clock.precise->state) || !update.elapsedMs));
    if (clock.precise && !naturalEnd) {
        const auto owner = queue.audibleOccurrence();
        const auto baseline = queue.audibleElapsedMs(owner);
        if (baseline) {
            const auto offset = int64_t(*baseline) - int64_t(clock.precise->positionMs);
            const auto item = clock.precise->item;
            const auto fittedSource = clock.selectedPosition.first;
            queue.positionClock(owner, [fittedSource, item, offset]() -> std::optional<uint32_t> {
                auto value = fittedSource->position(positionMonotonic());
                if (!value || value->item != item) return {};
                return uint32_t(std::clamp<int64_t>(int64_t(value->positionMs) + offset, 0, UINT32_MAX));
            });
        }
    }
    return true;
}

// Use the STAT coordinate, including any partial WAV origin, only for a settled row.
void QueueRoom::Impl::reportPausedMove() {
    if (!yeneyLink.available() || lmsNavigation || navigationSelecting || observationPending()) return;
    if (auto ms = queue.audibleElapsedMs(queue.audibleOccurrence()))
        yeneyLink.moved(host, *ms);
}

bool QueueRoom::Impl::crossedSeekOrigin(const ClockReading &clock, const SeekReading &seek) {
    // A timer can report 1 ms or a header zero until the seek origin.
    // Refresh LMS once the installed playing clock has positive elapsed time.
    const bool crossed = fractionalSeek && fractionalSeek->occurrence == current &&
        clock.precise && speakerPlaying(clock.precise->state) && seek.reportedMs > fractionalSeek->rendererMs;
    if (crossed) {
        fractionalSeek.reset();
        logQueue("fractional seek occurrence=" + std::to_string(current) +
                 " position_ms=" + std::to_string(seek.reportedMs));
    }
    return crossed;
}

bool QueueRoom::Impl::firstClockReply(const ClockReading &clock) {
    // A delayed playing event seeds both LMS and the exported clock at
    // receipt. Refresh both once the first timed fit replaces that seed.
    const bool playing = clock.precise && speakerPlaying(clock.precise->state);
    const bool confirmed = playing && awaitingClockReply && !clock.precise->event;
    awaitingClockReply = playing && clock.precise->event;
    return confirmed;
}

// Report clock corrections and finish handoff on confirmed playback (I5).
void QueueRoom::Impl::publishPlayback(const ClockReading &clock, const SeekReading &seek, const PlaybackUpdate &update) {
    const bool crossed = crossedSeekOrigin(clock, seek);
    const bool confirmed = firstClockReply(clock);
    const bool changed = current != update.previous || state != update.old;
    if (confirmed && !changed) publish();
    if (confirmed || crossed || clock.positionSourceChanged || clock.websocketEvent || seek.preciseSeek || seek.rendererPositionConfirmed || changed)
        requestStatus();
    if (!changed && state == "PAUSED" && seek.pausedMove) reportPausedMove();
    if (changed) {
        publish();
        logQueue("state=" + state + (state == "PLAYING" ? " audible occurrence=" : " occurrence=") +
                 std::to_string(current));
    }
    if (state == "PLAYING" && handoffAt != std::chrono::steady_clock::time_point{})
        handoffComplete();
}

// Wait for the local clock before saving a pause and reject a superseded pause (I5).
bool QueueRoom::Impl::confirmLocalPause(const ClockReading &clock, const std::string &mutation) {
    if (mutation == "pause 1" && clock.precise && clock.precise->state == "PAUSED" && pathReason == "local-source") {
        // LMS snapshots its playing clock when it handles pause. Wait for
        // the held coordinate to cross SlimProto before saving that clock.
        const auto target = queue.audibleElapsedMs(queue.audibleOccurrence());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        bool acknowledged = false;
        while (target && !observationPending() && std::chrono::steady_clock::now() < deadline) {
            requestStatus();
            std::string reply;
            if (!queue_audio::controlLms(host, mac, "time ?", 9090, &reply, 40)) break;
            const auto value = queue_audio::decodeLms(reply);
            try {
                const auto observed = std::stod(value.substr(value.find_last_of(' ') + 1)) * 1000;
                if (std::abs(observed - *target) <= 12) {
                    acknowledged = true;
                    break;
                }
            } catch (const std::exception &) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        logQueue(std::string("precise pause clock=") + (acknowledged ? "acknowledged" : "unconfirmed"));
        if (observationPending()) return false;
        const auto latest = clock.selectedPosition.first->position(positionMonotonic());
        if (latest && (latest->item != clock.precise->item || speakerPlaying(latest->state))) {
            expectedState = "PLAYING";
            return false;
        }
    }
    return true;
}

// Wait for the remote clock acknowledgement before LMS saves resume time (I5).
bool QueueRoom::Impl::confirmRemotePause(const std::optional<int64_t> &pauseTime) {
    if (pauseTime) {
        // The CLI uses a different connection from SlimProto. Wait for the
        // server's read-only clock acknowledgement before it saves resumeTime.
        // This is a state barrier, not an audio delay or a CLI seek.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        bool acknowledged = false;
        int64_t observedTime = -1;
        do {
            try {
                auto snapshot = readPlaylist();
                observedTime = snapshot.timeMs;
                acknowledged = std::abs(observedTime - *pauseTime) <= 1250;
                if (acknowledged) break;
            } catch (const std::exception &) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        } while (std::chrono::steady_clock::now() < deadline);
        logQueue(std::string("pause position ") + (acknowledged ? "acknowledged" : "unconfirmed") +
                 " expected_lms_ms=" + std::to_string(*pauseTime) + " observed_lms_ms=" + std::to_string(observedTime));
    }
    if (pauseTime) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!commands.empty()) return false; // New LMS control wins over an app echo.
    }
    return true;
}

// LMS can keep the previously prepared successor when shuffle is switched
// off. Its cached audio is valid, but the new boundary needs its own clock (I1).
bool QueueRoom::Impl::selectBoundary(uint64_t stream, const queue_audio::QueueWindow::Slot &slot) {
    if (stream >= current && (shuffledAt != current || selectedToken == slot.token)) return false;
    arbitrateSelection(slot.token, "speaker-nav");
    return rowOwner.selectionAt(slot.index).has_value();
}

// A speaker change without an upcoming LMS producer needs one selection (I1).
bool QueueRoom::Impl::awaitObservedRow(const TransportReading &reading, const AudibleRows &rows) {
    const auto &items = rowOwner.layout();
    if (current && rows.it != items.end() && rows.it->stream != current && reading.transport == "PLAYING") {
        const auto owner = rows.it->owner ? rows.it->owner : rows.it->stream;
        const auto identity = rowOwner.sourceToken(owner);
        const auto slot = !identity ? std::optional<queue_audio::QueueWindow::Slot>{} : window.find(*identity);
        const auto previousOwner = rows.previousItem == items.end() ? 0 :
            rows.previousItem->owner ? rows.previousItem->owner : rows.previousItem->stream;
        const auto previousIndex = rowOwner.sourceIndex(previousOwner);
        // Repeat one can leave the adjacent URI backed by a producer from
        // before the last flush. Its audio is reusable but its clock is not.
        const bool naturalBoundary = rows.previousItem != items.end() && rows.previousItem->item &&
            previousIndex && slot && (slot->index == *previousIndex + 1 ||
                (repeatMode == "REPEAT_ALL" && rows.finalItem && rows.it == items.begin() && rows.it->stream > current)) &&
            rows.previousItem->frames <= (lastElapsed + 3) * rows.previousItem->item->descriptor().rate;
        shadow.row(reading.uri, unsigned(rows.it - items.begin()) + 1, previousIndex.value_or(-1), slot ? int(slot->index) : -1);
        if (slot && !naturalBoundary) arbitrateSelection(slot->token, "speaker-nav");
        if (naturalBoundary) return selectBoundary(rows.it->stream, *slot);
    }
    return false;
}

// Check ownership, sample the clock and transport, then identify the audible
// row. Resolve movement and end evidence before reporting playback or pause.
void QueueRoom::Impl::observe() {
    const auto &items = rowOwner.layout();
    if (!canObserveQueue()) return;
    ClockReading clock;
    if (!selectPosition(clock)) return;
    publishPositionSource(clock);
    consumeSpeakerEvents(clock);
    if (!pollDue(clock)) return;
    if (!refreshIdentity(clock)) return;
    TransportReading reading;
    if (!identifySource(clock, reading)) return;
    resolveBuffering(clock, reading);
    // Seek and rebuffer both pass through TRANSITIONING mid-item.
    if (pathReason == "remote-finite" && state == "PLAYING" && reading.transport == "PAUSED_PLAYBACK") {
        const auto stamp = std::chrono::steady_clock::now();
        const auto pausedPosition = actions.position().response;
        if (pausedPosition.value("TrackURI") == reading.uri)
            reading.position = speakerChanges->poll(stamp,
                {{"CurrentTrack", pausedPosition.value("Track")}, {"CurrentTrackURI", reading.uri},
                 {"RelativeTimePosition", pausedPosition.value("RelTime")}});
    }
    if (reading.reportedStatus != transportStatus) {
        transportStatus = reading.reportedStatus;
        logQueue("TransportStatus=" + transportStatus + " uri=" + transportSourceLog(reading.uri));
        publish();
    }
    AudibleRows rows;
    rows.it = std::find_if(items.begin(), items.end(), [&](const auto &i) { return i.uri == reading.uri; });
    if (!acceptTransport(reading)) return;
    locateAudibleRow(reading, rows);
    if (awaitObservedRow(reading, rows)) return;
    shadow.row(reading.uri, rows.it == items.end() ? 0 : unsigned(rows.it - items.begin()) + 1);
    if (!inspectRow(rows)) return;
    SeekReading seek;
    if (!verifySeek(clock, reading, seek)) return;
    detectSpeakerSeek(clock, reading, rows, seek);
    // Decide the end before publishing a position for the resolved row.
    const auto end = endEvidence(rows.it, rows.previousItem, rows.finalItem, rows.cancelledCurrent, seek.reportedElapsed, reading.transport);
    if (!reportStop(end, rows.previousItem, rows.finalItem, reading.transport)) return;
    std::string mutation;
    if (!resolveObservation(rows.it, rows.previousItem, end, rows.cancelledCurrent, reading.transport, reading.avUri, clock.now, mutation)) return;
    const bool naturalEnd = end.naturalEnd;
    if (reading.transport == "PLAYING")
        waitingForPlay = false;
    if (waitingForPlay && reading.transport == "STOPPED")
        return;
    if (!seek.positionValid && !clock.precise && !naturalEnd) {
        // A positionless UPnP transition leaves the previous clock in place.
        requestStatus();
        fastPoll();
        return;
    }
    PlaybackUpdate update;
    if (!choosePlayback(clock, reading, rows, seek, end, update)) return;
    pollNearBoundary(reading, rows, update);
    finishBoundaryPoll(end);
    acknowledgePlayback(rows, update);
    const auto pauseTime = remotePauseTime(rows, update, mutation);
    if (!reportPlayback(clock, rows, end, update)) return;
    publishPlayback(clock, seek, update);
    if (!confirmLocalPause(clock, mutation)) return;
    if (!confirmRemotePause(pauseTime)) return;
    // Clear only the successor left queued by a live repeat switch-off.
    if (naturalEnd && current == cancelledRepeat && !observationPending()) speakerCommand("stop", "speaker-stop");
    if (!mutation.empty())
        speakerCommand(mutation, mutation == "pause 1" ? "speaker-pause" : "speaker-resume");
}
} // namespace bridge
