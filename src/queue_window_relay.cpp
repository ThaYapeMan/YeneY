// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
#include "transport_source.h"
#include "wav_writer.h"
#include "third_party/yeney-core/core/decimator.h"
namespace bridge {
void QueueRoom::Impl::logWindowRejection(
    int index, unsigned row, uint64_t token, const Entry &producer,
    const std::optional<queue_audio::QueueRowOwner::RejectedRow> &candidate,
    const std::string &reason, bool appOrigin, bool seek) {
    const auto records = queue.snapshot();
    const auto findRecord = [&](uint64_t occurrence) -> const queue_audio::QueueRecord * {
        const auto record = std::find_if(records.begin(), records.end(), [&](const auto &r) {
            return r.source.occurrence == occurrence;
        });
        return record == records.end() ? nullptr : &*record;
    };
    const auto describe = [&](uint64_t occurrence, const std::string &url, uint32_t rate,
                              unsigned origin, const queue_audio::QueueRecord *record) {
        return "{occurrence=" + std::to_string(occurrence) +
            " token=" + std::to_string(record ? record->sourceToken : token) +
            " url=\"" + transportSourceLog(url) + "\"" +
            " rate=" + std::to_string(record ? record->source.rate : rate) +
            " coordinate=" + (record && record->landedFrame ? std::to_string(*record->landedFrame) : "unknown") +
            " wav_origin=" + (record ? std::to_string(record->wavOrigin) : "unknown") +
            " origin_ms=" + std::to_string(origin) + "}";
    };
    const auto *producing = findRecord(producer.stream);
    const auto *retained = candidate ? findRecord(candidate->occurrence) : nullptr;
    auto first = reason;
    if (producing && candidate) {
        const auto rejection = producing->pairingRejections.find(candidate->occurrence);
        if (producing->pairingSkipped) first = producing->pairingSkipped;
        else if (rejection != producing->pairingRejections.end()) first = rejection->second;
    }
    const auto rate = producer.item ? producer.item->descriptor().rate : 0;
    logQueue("window rejection lms_index=" + std::to_string(index) +
        " row=" + std::to_string(row) + " producer=" +
        describe(producer.stream, producer.sourceUrl, rate, producer.originMs, producing) +
        " retained=" + (candidate ? describe(candidate->occurrence, candidate->sourceUrl, candidate->rate,
                                             candidate->originMs, retained) : "absent") +
        " retained_state=" + (candidate ? candidate->state : "absent") + " first_check=" + first +
        " origin=" + (appOrigin ? "app" : "lms") + " seek=" + (seek ? "yes" : "no"));
}

struct QueueRoom::Impl::WindowTarget {
    uint64_t navigationToken;
    const std::optional<Entry> &navigationItem;
    std::optional<queue_audio::QueueWindow::Slot> audible{};
    std::optional<Selection> selected{};
    bool rewindEcho = false, speakerSelection = false;
};

// Use a fresh, uninterrupted playlist read before changing policy (I2).
bool QueueRoom::Impl::readWindowSnapshot(WindowTarget &nav, queue_audio::PlaylistSnapshot &snapshot) {
    auto &navigationItem = nav.navigationItem;
    // A prepared move can use the owned queue before the first clock sample.
    if (!started || faulted || externalReleased || sourceAway || selecting) return false;
    if (!current && !movingDuringStart()) return false;
    if (lmsNavigation && !navigationItem) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now < nextWindowPoll) return false;
    nextWindowPoll = now + std::chrono::milliseconds(pollMs);
    try {
        snapshot = readPlaylist();
    } catch (const std::exception &) {
        // A failed read supplies no evidence of an LMS edit. Keep the last
        // confirmed window; the next ordinary worker poll may try a new read.
        logQueue("window snapshot unavailable reason=cli-read");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!commands.empty()) {
            nextWindowPoll = {};
            return false; // A controller move superseded this status read.
        }
    }
    if (!acceptSnapshot(snapshot)) return false;
    // Settings are independent of playlist revision and queue edits.
    ownership.requestMode(rendererMode(snapshot, navigationItem && navigationItem->originMs));
    return true;
}

// Wait for the selected row to become audible before comparing revisions (I1, I2).
bool QueueRoom::Impl::windowChanged(queue_audio::PlaylistSnapshot &snapshot, queue_audio::QueueWindow::Policy &previous) {
    const auto &items = rowOwner.layout();
    if (!lmsNavigation) {
        // A published declaration does not mean the old audible anchor is
        // current. Let a fresh speaker poll adopt the selected row first.
        for (const auto &selection : rowOwner.selectionSnapshot()) {
            if (selection.second.phase != Selection::Published) return false;
            if (selection.first != snapshot.index) continue;
            const auto audible = std::find_if(items.begin(), items.end(), [this](const auto &entry) {
                return entry.stream == current;
            });
            if (audible == items.end()) return false;
            std::lock_guard<std::mutex> sourceLock(sourceMutex);
            const auto identity = rowOwner.sourceToken(audible->owner ? audible->owner : audible->stream);
            if (!identity || *identity != selection.second.token) return false;
        }
    }
    previous = publishedWindowPolicy;
    window.reconcile(snapshot);
    const bool changed = windowDirty || previous.revision != snapshot.revision || previous.shuffle != snapshot.shuffle ||
                         previous.repeat != snapshot.repeat;
    if (!changed) return false;
    return true;
}

struct QueueRoom::Impl::WindowPlan {
    std::vector<queue_audio::WindowEdits::Parent> before, wanted;
    WindowRows entries;
    uint64_t anchor = 0;
};

// Group contiguous segments by their producer tokens without speculative matching (I1).
bool QueueRoom::Impl::collectWindowRows(WindowPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &before = plan.before;
    auto &entries = plan.entries;
    auto &anchor = plan.anchor;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        for (const auto &entry : items) {
            const auto owner = entry.owner ? entry.owner : entry.stream;
            const auto token = rowOwner.sourceToken(owner);
            if (!token) return false; // No speculative identity matching.
            if (before.empty() || before.back().token != *token)
                before.push_back({*token, {}});
            before.back().uris.push_back(entry.uri);
            entries[*token].push_back(entry);
            if (entry.stream == current) anchor = *token;
            if (const auto slot = window.find(*token)) rowOwner.locate(owner, slot->index);
        }
    }
    return true;
}

// Fence an app burst around the row selected when the speaker is read (I1).
void QueueRoom::Impl::findEditAnchor(WindowTarget &nav, WindowPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &entries = plan.entries;
    auto &anchor = plan.anchor;
    // An app burst may select another row while the preceding fresh producer
    // is being paired. Fence edits around the row actually selected now.
    const auto navigationRow = entries.find(navigationToken);
    const bool stableNavigationRow = lmsNavigation && navigationItem && !navigationItem->originMs &&
        navigationRow != entries.end() && navigationRow->second.size() == 1 &&
        !navigationRow->second.front().originMs &&
        navigationRow->second.front().sourceUrl == navigationItem->sourceUrl;
    if (lmsNavigation && !stableNavigationRow) {
        const auto stamp = std::chrono::steady_clock::now();
        const auto position = actions.position().response;
        const auto evidence = speakerChanges->poll(stamp,
            {{"CurrentTrack", position.value("Track")}, {"CurrentTrackURI", position.value("TrackURI")},
             {"RelativeTimePosition", position.value("RelTime")}});
        std::lock_guard<std::mutex> sourceLock(sourceMutex);
        for (const auto &entry : items) if (entry.uri == evidence.at("CurrentTrackURI")) {
            const auto token = rowOwner.sourceToken(entry.owner ? entry.owner : entry.stream);
            if (token) anchor = *token;
        }
    }
}

// Release a deleted anchor or identify the app selection for this occurrence (I1, I2).
bool QueueRoom::Impl::selectAudibleSlot(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot) {
    auto &navigationToken = nav.navigationToken;
    auto &audible = nav.audible;
    auto &selected = nav.selected;
    auto &anchor = plan.anchor;
    nav.audible = lmsNavigation ? window.find(navigationToken) : window.find(anchor);
    if (!audible) {
        // Deleting/clearing the audible occurrence makes preserving its LMS
        // identity impossible. Release only our owned queue; no CLI echo.
        logQueue("window rebuild reason=" + std::string(snapshot.entries.empty() ? "clear" : "reorder") + " lms_commands=0");
        logQueue("window lms-nav from_index=" + std::to_string(publishedWindowIndex.value_or(playlist.index)) +
            " to_index=" + std::to_string(snapshot.index) + " action=rebuild history=0 lms_commands=0 kind=" +
            (snapshot.entries.empty() ? "clear" : "reorder"));
        release(true);
        queue.flush();
        firstStream = queue.latestOccurrence() + 1;
        stoppedPlay = true;
        playlist = std::move(snapshot);
        publishedWindowPolicy = window.policy();
        windowDirty = false;
        return false;
    }
    nav.selected = rowOwner.selectionAt(audible->index);
    nav.rewindEcho = lmsNavigation && selected &&
        selected->token == navigationToken && selected->rewindMs.has_value();
    nav.speakerSelection = selected &&
        selected->token == navigationToken && selected->phase == Selection::Producing &&
        !selected->rewindMs;
    return true;
}

// Acknowledge the retained row and retire the completed seek without editing the queue (I4).
void QueueRoom::Impl::finishWindowSeek(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot) {
    auto &navigationToken = nav.navigationToken;
    auto &audible = nav.audible;
    auto &selected = nav.selected;
    auto &rewindEcho = nav.rewindEcho;
    auto &entries = plan.entries;
    unsigned history = 0;
    for (const auto &slot : window.around(audible->index))
        if (slot.index < audible->index && entries.count(slot.token)) ++history;
    logQueue("window lms-nav from_index=" + std::to_string(navigationFrom) +
        " to_index=" + std::to_string(audible->index) +
        " action=slide history=" + std::to_string(history) + " lms_commands=0 kind=seek edits=0");
    if (rewindEcho) requestStatus();
    if (rewindEcho) logQueue("window pairing lms_index=" + std::to_string(audible->index) +
        " decision=paired reason=speaker-rewind elapsed_ms=" + std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - selected->issued).count()) +
        " lms_commands=0");
    rowOwner.retireSelection(audible->index);
    rowOwner.retireAppEcho(navigationToken);
    rowOwner.clearReplacement(navigationToken);
    lmsNavigation = navigationSelecting = false;
    rowOwner.clearNavigationTarget();
    publishedWindowIndex = audible->index;
    playlist = std::move(snapshot);
    publishedWindowPolicy = window.policy();
    windowDirty = false;
    publish();
}

// Reconciliation can revisit a rejected target. Only a new producer
// represents another move, even when the requested time is unchanged.
void QueueRoom::Impl::logWindowSeek(size_t index, const queue_audio::QueueRecord &producer,
                                    uint64_t seekMs, const std::string &rejection) {
    const auto occurrence = producer.source.occurrence;
    if (loggedSeek == occurrence) return;
    loggedSeek = occurrence;
    std::string decision;
    if (rejection.empty()) {
        decision = " decision=in-item landed_frame=" +
            (producer.landedFrame ? std::to_string(*producer.landedFrame) : "unknown") +
            " warmup=" + std::to_string(producer.warmupFrames) +
            " wav_origin=" + std::to_string(producer.wavOrigin) +
            " attach_offset=" + std::to_string(producer.attachOffset) +
            " produced_frames=" + std::to_string(producer.item->producedFrames()) +
            (producer.fileOwned ? " result=kept reason=native-file" : " result=kept reason=stored");
    } else {
        decision = " decision=fallback reason=" + rejection + " result=replaced";
    }
    logQueue("window seek lms_index=" + std::to_string(index) +
        " position_ms=" + std::to_string(seekMs) + decision +
        " occurrence=" + std::to_string(occurrence) + " lms_commands=0");
}

// Rebind the retained row and seek only if the controller still owns the move (I4, I5).
void QueueRoom::Impl::seekRetainedRow(
    WindowTarget &nav,
    std::vector<Entry> &target,
    const std::optional<uint64_t> &rendererMs,
    uint64_t seekMs,
    bool rewind) {
    const auto &items = rowOwner.layout();
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto retained = std::find_if(items.begin(), items.end(), [&](const auto &e) {
        return e.uri == target.front().uri;
    });
    if (retained == items.end()) throw std::logic_error("seek target missing");
    rowOwner.rebindClock(size_t(retained - items.begin()), navigationItem->stream);
    current = retained->stream;
    if (navigationItem->uri != retained->uri) owned.erase(navigationItem->uri);
    queue.reanchorSpeaker(current, retained->originMs, seekMs);
    const bool superseded = rowOwner.queuedSelectionForOtherRow(navigationToken);
    // Sonos starts at a whole second. Track a fractional position
    // inside the retained row, since its origin can itself be fractional.
    fractionalSeek.reset();
    if (!superseded && !rewind) {
        actions.seekTime(*rendererMs);
        if (*rendererMs % 1000) fractionalSeek = FractionalSeek{current, *rendererMs};
        // Verify the whole second sent by seekTime, not the later LMS origin.
        const auto landingMs = fractionalSeek ? *rendererMs / 1000 * 1000 : *rendererMs;
        rendererSeekPosition = RendererSeekPosition{landingMs, positionMonotonic()};
    }
    lastElapsed = *rendererMs / 1000;
    speakerChanges->selected();
    fastPoll();
}

// Prefer a verified in-item coordinate, keeping the fallback for an unpaired seek (I4, I5).
bool QueueRoom::Impl::tryWindowSeek(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot) {
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &audible = nav.audible;
    auto &rewindEcho = nav.rewindEcho;
    auto &speakerSelection = nav.speakerSelection;
    auto &entries = plan.entries;
    if (lmsNavigation && navigationFrom == audible->index && !speakerSelection) {
        const auto records = queue.snapshot();
        const auto producer = std::find_if(records.begin(), records.end(), [&navigationItem](const auto &r) {
            return r.source.occurrence == navigationItem->stream;
        });
        auto &target = entries[navigationToken];
        // Stream-relative zero can erase the seek clock on a rejected
        // transcode. Keep the original request in the decision log.
        if (producer != records.end() && !producer->seekPositionMs && producer->requestedMs &&
            !producer->pairedFrom && !producer->estimated) {
            const auto rejected = producer->pairingRejections.find(target.empty() ? 0 : target.front().stream);
            const std::string reason = !producer->seekReason.empty() ? producer->seekReason :
                rejected != producer->pairingRejections.end() ? rejected->second : "unpaired";
            logWindowSeek(audible->index, *producer, producer->requestedMs, reason);
        }
        if (producer != records.end() && producer->seekPositionMs) {
            const auto selection = rowOwner.selectionAt(audible->index);
            const bool rewind = rewindEcho;
            // The admission status can precede LMS installing the new HTTP
            // stream's seek clock. Use the post-decode status while LMS still
            // waits for playback; it names this same audible occurrence.
            const auto statusSeekMs = rewind ? uint32_t(*selection->rewindMs) :
                snapshot.waitingToPlay && snapshot.index == audible->index ?
                    snapshot.timeMs : producer->seekPositionMs;
            const auto statusRendererMs = target.size() == 1 ?
                rowOwner.seekWithin(target.front(), *producer, statusSeekMs) : std::nullopt;
            const auto exact = !rewind && statusRendererMs ?
                exactPosition.take(producer->source.occurrence) : std::nullopt;
            const auto exactRendererMs = exact ?
                rowOwner.seekWithin(target.front(), *producer, *exact) : std::nullopt;
            const auto seekMs = exactRendererMs ? *exact : statusSeekMs;
            const auto rendererMs = exactRendererMs ? exactRendererMs : statusRendererMs;
            if (rendererMs) {
                logWindowSeek(audible->index, *producer, seekMs, {});
                seekRetainedRow(nav, target, rendererMs, seekMs, rewind);
                finishWindowSeek(nav, plan, snapshot);
                return false;
            }
            logWindowSeek(audible->index, *producer, seekMs,
                          producer->seekReason.empty() ? "outside-retained-row" : producer->seekReason);
        }
    }
    return true;
}

struct QueueRoom::Impl::WindowPairing {
    bool reused = false, bound = false, deferredUpcoming = false;
    // A selected startup target is only a prefix of the first published window.
    bool expandingStart = false;
    bool selectedTarget = false, seekSent = false;
    std::optional<queue_audio::QueueRowOwner::RejectedRow> rejectedCandidate;
    std::string firstRejection;
    std::optional<std::string> rejection;
    unsigned rejectedOrdinal = 0;
    std::vector<Entry> retired;
    std::vector<std::shared_ptr<queue_audio::LazyItem>> retiredLazy;
    bool packedMismatch = false, superseded = false;
};

// Record the first rejected pairing once, even on a failed edit (I6).
void QueueRoom::Impl::reportPairingRejection(WindowTarget &nav, WindowPairing &pairing) noexcept {
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &audible = nav.audible;
    auto &rewindEcho = nav.rewindEcho;
    auto &speakerSelection = nav.speakerSelection;
    auto &seekSent = pairing.seekSent;
    auto &rejectedCandidate = pairing.rejectedCandidate;
    auto &firstRejection = pairing.firstRejection;
    auto &rejection = pairing.rejection;
    auto &rejectedOrdinal = pairing.rejectedOrdinal;
    if (!rejection || !navigationItem) return;
    try {
        logWindowRejection(audible->index, rejectedOrdinal, navigationToken,
                           *navigationItem, rejectedCandidate, firstRejection.empty() ? *rejection : firstRejection,
                           speakerSelection || rewindEcho, seekSent);
    } catch (const std::exception &) {
        // A diagnostic must not turn a rejected pairing into a room fault.
    }
    rejection.reset();
}

// Preserve the reason and candidate that ruled out frame-zero pairing (I3).
void QueueRoom::Impl::describeRejectedRow(WindowTarget &nav, WindowPairing &pairing, std::vector<Entry> &target) {
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &rejectedCandidate = pairing.rejectedCandidate;
    auto &firstRejection = pairing.firstRejection;
    auto &packedMismatch = pairing.packedMismatch;
    firstRejection = packedMismatch ? "immutable-packed-mismatch" :
        target.size() != 1 ? "row-count" :
        !target.front().item ? "missing-item" :
        target.front().item != navigationItem->item ? "item-identity" :
        target.front().originMs || navigationItem->originMs ? "origin" : "url";
    if (!target.empty() && target.front().item) rejectedCandidate.emplace(target.front());
    else {
        rejectedCandidate = rowOwner.rejectedRow(navigationToken);
        if (rejectedCandidate)
            firstRejection = rowOwner.replacementReason(navigationToken).value_or(firstRejection);
    }
}

// Keep a waiting reader on the same URI only if its declaration still fits (I1, I4).
bool QueueRoom::Impl::bindReplacement(
    WindowTarget &nav,
    WindowPairing &pairing,
    std::vector<Entry> &target,
    const std::shared_ptr<queue_audio::LazyItem> &lazy,
    Entry &replacement,
    bool &declarationMismatch) {
    auto &navigationItem = nav.navigationItem;
    auto &bound = pairing.bound;
    if (!declarationMismatch && target.size() == 1 && lazy &&
        target.front().originMs == navigationItem->originMs) {
        try {
            if (!rowOwner.replaceNavigationWav(target.front(), replacement)) return false;
            replacement.uri = target.front().uri;
            replacement.didl = target.front().didl;
            if (navigationItem->uri != replacement.uri) owned.erase(navigationItem->uri);
            bound = true;
        } catch (const queue_audio::LazyItem::DeclarationMismatch &) {
            declarationMismatch = true;
        }
    }
    return true;
}

// Replace a mismatched declaration and retire its previous segments after the edit (I1, I3).
bool QueueRoom::Impl::replaceTarget(
    WindowTarget &nav,
    WindowPairing &pairing,
    std::vector<Entry> &target,
    const std::shared_ptr<queue_audio::LazyItem> &lazy,
    bool &declarationMismatch) {
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &audible = nav.audible;
    auto &bound = pairing.bound;
    auto &rejection = pairing.rejection;
    auto &retired = pairing.retired;
    auto &retiredLazy = pairing.retiredLazy;
    auto &packedMismatch = pairing.packedMismatch;
    describeRejectedRow(nav, pairing, target);
    const auto reason = target.empty() ? "incomplete" :
        target.front().item && target.front().item->evicted() ? "evicted" :
        target.front().originMs || navigationItem->originMs ? "seek-partial" :
        target.front().sourceUrl != navigationItem->sourceUrl ? "source-mismatch" : "incomplete";
    auto replacement = *navigationItem;
    if (!bindReplacement(nav, pairing, target, lazy, replacement, declarationMismatch)) return false;
    if (!bound) {
        if (declarationMismatch)
            logQueue("window pairing lms_index=" + std::to_string(audible->index) +
                (packedMismatch ? " decision=fallback reason=immutable-packed-mismatch" :
                                  " decision=fallback reason=immutable-wav-mismatch"));
        retired.insert(retired.end(), target.begin(), target.end());
        if (lazy) retiredLazy.push_back(lazy);
        const auto row = makeRow(*audible, &replacement);
        owned.erase(replacement.uri);
        replacement.uri = row.uri;
        replacement.didl = row.didl;
    }
    target = {replacement};
    rowOwner.noteReplacement(navigationToken, packedMismatch ? "immutable-packed-mismatch" :
        declarationMismatch ? "immutable-wav-mismatch" : reason);
    rejection = rowOwner.replacementReason(navigationToken);
    if (std::string(reason) != "evicted")
        logQueue("window target re-produced lms_index=" + std::to_string(audible->index) +
            " origin_ms=" + std::to_string(navigationItem->originMs) +
            " lms_commands=" + std::to_string(rowOwner.appCommands(navigationToken)) + " reason=" + *rowOwner.replacementReason(navigationToken));
    return true;
}

// Keep the live PCM route when the controller supplied the waiting producer (I1).
void QueueRoom::Impl::adoptPublishedTarget(WindowTarget &nav, WindowPairing &pairing, std::vector<Entry> &target) {
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &audible = nav.audible;
    auto &bound = pairing.bound;
    auto &rejectedCandidate = pairing.rejectedCandidate;
    auto &rejection = pairing.rejection;
    // The controller supplied this producer. Keep a waiting PCM GET on
    // its existing route instead of cancelling and selecting it again.
    if (navigationItem->uri != target.front().uri) owned.erase(navigationItem->uri);
    rowOwner.retireSelection(audible->index);
    bound = true;
    rejection = rowOwner.replacementReason(navigationToken);
    if (rejection) rejectedCandidate = rowOwner.rejectedRow(navigationToken);
    if (const auto &reason = rejection; reason && *reason != "evicted") {
        logQueue("window target re-produced lms_index=" + std::to_string(audible->index) +
            " origin_ms=" + std::to_string(navigationItem->originMs) +
            " lms_commands=" + std::to_string(rowOwner.appCommands(navigationToken)) + " reason=" + *reason);
    }
}

// Choose reproduction, reuse or replacement from the verified row and origin (I3, I4).
bool QueueRoom::Impl::pairTarget(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing) {
    const auto &items = rowOwner.layout();
    auto &navigationToken = nav.navigationToken;
    auto &navigationItem = nav.navigationItem;
    auto &speakerSelection = nav.speakerSelection;
    auto &entries = plan.entries;
    auto &reused = pairing.reused;
    auto &rejectedOrdinal = pairing.rejectedOrdinal;
    auto &packedMismatch = pairing.packedMismatch;
    if (lmsNavigation) {
        auto &target = entries[navigationToken];
        if (!target.empty()) {
            const auto prior = std::find_if(items.begin(), items.end(), [&](const auto &entry) {
                return entry.uri == target.front().uri;
            });
            if (prior != items.end()) rejectedOrdinal = unsigned(prior - items.begin()) + 1;
        }
        // Pair the sink's verified same-source item at its existing URI.
        // A changed source coordinate or declaration gets a fresh URI.
        const auto lazy = rowOwner.lazyRow(navigationToken);
        bool published = false, declarationMismatch = packedMismatch;
        if (!packedMismatch && target.size() == 1 && !target.front().item && lazy) {
            try {
                published = rowOwner.reproduceNavigation(target.front());
            } catch (const queue_audio::LazyItem::DeclarationMismatch &) {
                declarationMismatch = true;
            }
        }
        if (published) {
            adoptPublishedTarget(nav, pairing, target);
        } else if (!packedMismatch && target.size() == 1 && target.front().item &&
            target.front().item == navigationItem->item && !target.front().originMs &&
            !navigationItem->originMs && target.front().sourceUrl == navigationItem->sourceUrl) {
            if (speakerSelection)
                queue.rebindRecoveredClock(target.front().stream, navigationItem->stream);
            rowOwner.rebindClock(target.front(), navigationItem->stream);
            if (navigationItem->uri != target.front().uri) owned.erase(navigationItem->uri);
            reused = true;
        } else {
            if (!replaceTarget(nav, pairing, target, lazy, declarationMismatch)) return false;
        }
    }
    return true;
}

// Move to an available target before retiring an interrupted suffix (I4).
void QueueRoom::Impl::leaveSeekSuffix(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing) {
    const auto &items = rowOwner.layout();
    auto &navigationToken = nav.navigationToken;
    auto &rewindEcho = nav.rewindEcho;
    auto &entries = plan.entries;
    auto &anchor = plan.anchor;
    auto &selectedTarget = pairing.selectedTarget;
    auto &seekSent = pairing.seekSent;
    auto &superseded = pairing.superseded;
    pairing.superseded = lmsNavigation && rowOwner.queuedSelectionForOtherRow(navigationToken);
    if (lmsNavigation) {
        const auto outgoing = std::find_if(items.begin(), items.end(), [this](const auto &entry) {
            return entry.stream == current;
        });
        const auto &target = entries.at(navigationToken).front();
        const auto ready = std::find_if(items.begin(), items.end(), [&](const auto &entry) {
            return entry.uri == target.uri;
        });
        if (!superseded && !rewindEcho && outgoing != items.end() && outgoing->originMs && ready != items.end() &&
            outgoing->uri != target.uri) {
            // Move once to the declared target before retiring the outgoing
            // seek suffix. History must already be safe when this move commits.
            actions.seekTrack(unsigned(ready - items.begin()) + 1);
            seekSent = true;
            selectedTarget = true;
            current = target.stream;
            anchor = navigationToken;
        }
    }
}

// Recognize evicted, short and cancelled audio before planning lazy history (I1, I6).
void QueueRoom::Impl::checkWindowAudio(WindowPlan &plan, WindowRows::iterator &found, bool &unavailable, bool &evicted) {
    auto &entries = plan.entries;
    if (found != entries.end() && !found->second.empty() && found->second.front().item) {
        const auto &entry = found->second.front();
        evicted = entry.item->evicted();
        try {
            unavailable = evicted || (entry.item->finished() &&
                entry.item->descriptor().kind == queue_audio::PromiseKind::Exact &&
                entry.item->producedFrames() < entry.frames);
        } catch (const queue_audio::ItemCancelled &) {
            unavailable = true;
        }
    }
}

struct QueueRoom::Impl::WindowAvailability {
    bool unavailable, evicted;
};

// Defer any refresh that would retire the audible parent (I1).
void QueueRoom::Impl::refreshWindowAudio(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    const queue_audio::QueueWindow::Slot &slot,
    WindowRows::iterator &found,
    const WindowAvailability &availability) {
    auto &audible = nav.audible;
    auto &entries = plan.entries;
    auto &anchor = plan.anchor;
    auto &deferredUpcoming = pairing.deferredUpcoming;
    auto &retired = pairing.retired;
    auto &retiredLazy = pairing.retiredLazy;
    const auto [unavailable, evicted] = availability;
    if (slot.index != audible->index && found != entries.end() &&
        !found->second.empty() && found->second.front().item &&
        (found->second.front().originMs || unavailable)) {
        // A seek/interrupted suffix is valid history, but cannot supply a later
        // full play of that parent from the beginning.
        if (slot.token == anchor || std::any_of(found->second.begin(), found->second.end(),
                        [this](const auto &entry) { return entry.stream == current; })) {
            // Back makes the still-audible parent upcoming. Select the
            // target before retiring that parent's interrupted suffix.
            deferredUpcoming = true;
        } else {
            rowOwner.noteReplacement(slot.token, found->second.front().originMs ? "seek-partial" : evicted ? "evicted" : "incomplete");
            if (found->second.front().originMs) {
                rowOwner.rememberRejectedRow(slot.token, found->second.front());
                if (const auto lazy = rowOwner.lazyRow(slot.token)) retiredLazy.push_back(lazy);
                retired.insert(retired.end(), found->second.begin(), found->second.end());
                entries.erase(found);
                found = entries.end();
            } else if (found->second.size() == 1 &&
                       rowOwner.invalidateAudio(slot.token, found->second.front()) && evicted) {
                logQueue("cache evicted lms_index=" + std::to_string(slot.index));
            }

        }
    }
}

// Declare each missing parent in playlist order, preserving live source boundaries (I1, I2).
bool QueueRoom::Impl::planWindowRows(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing) {
    using Edits = queue_audio::WindowEdits;
    auto &audible = nav.audible;
    auto &wanted = plan.wanted;
    auto &entries = plan.entries;
    for (const auto &slot : window.around(audible->index)) {
        auto found = entries.find(slot.token);
        // Pairing already supplied the requested row. Leave other missing
        // declarations for the next turn so selection never waits on the tail.
        if (lmsNavigation && !publishedWindowIndex && found == entries.end()) {
            pairing.expandingStart = true;
            continue;
        }
        bool unavailable = false, evicted = false;
        checkWindowAudio(plan, found, unavailable, evicted);
        refreshWindowAudio(nav, plan, pairing, slot, found, {unavailable, evicted});
        if (found == entries.end()) {
            entries[slot.token].push_back(makeRow(slot));
            size_t ordinal = 1;
            for (const auto &parent : wanted) ordinal += parent.uris.size();
            logQueue("lazy declared ordinal=" + std::to_string(ordinal) + " lms_index=" + std::to_string(slot.index) +
                " kind=" + (remotePlaybackSource(slot.track.id, slot.track.remote, slot.track.url) ? "upper-bound" : "deferred"));
        }
        Edits::Parent parent{slot.token, {}};
        for (const auto &entry : entries.at(slot.token)) parent.uris.push_back(entry.uri);
        wanted.push_back(std::move(parent));
    }
    // Live/unknown duration is outside the finite window model. Preserve the
    // established natural producer path rather than discard its audible URI.
    if (wanted.empty()) return false;
    return true;
}

// Recheck the speaker selection before removing any owned range (I1).
void QueueRoom::Impl::removeWindowRows(
    const std::string &originalUri,
    upnp::QueueSnapshot &value,
    uint32_t update,
    unsigned first,
    unsigned count) {
    confirmEdit(value, first, count, {}, [&] {
        coordinator.read([&] {
            const auto stamp = std::chrono::steady_clock::now();
            const auto position = actions.position().response;
            const auto evidence = speakerChanges->poll(stamp,
                {{"CurrentTrack", position.value("Track")}, {"CurrentTrackURI", position.value("TrackURI")},
                 {"RelativeTimePosition", position.value("RelTime")}});
            const auto &uri = evidence.at("CurrentTrackURI");
            if (!uri.empty() && uri != originalUri) {
                const auto fresh = coordinator.browse();
                const auto selected = std::find(fresh.uris.begin(), fresh.uris.end(), uri);
                if (selected != fresh.uris.end()) {
                    const auto ordinal = unsigned(selected - fresh.uris.begin()) + 1;
                    if (ordinal >= first && ordinal < first + count) throw SpeakerMovedDuringEdit{};
                }
            }
            actions.remove(update, first, count);
        });
    });
}

// Fall back to single insertions only after a definitive batch refusal (I6).
void QueueRoom::Impl::insertWindowRows(
    const WindowRows &entries,
    upnp::QueueSnapshot &value,
    const std::vector<uint64_t> &tokens,
    uint32_t update,
    unsigned ordinal) {
    std::vector<std::pair<std::string, std::string>> rows;
    std::vector<std::string> uris;
    for (auto token : tokens) {
        const auto &entry = entries.at(token).front();
        rows.emplace_back(entry.uri, entry.didl);
        uris.push_back(entry.uri);
    }
    if (!batchUnavailable) {
        try {
            confirmEdit(value, ordinal, 0, uris, [&] {
                const auto reply = actions.addMultiple(rows, update, ordinal);
                if (reply.response.value("NumTracksAdded") != std::to_string(rows.size()))
                    throw std::runtime_error("queue batch enqueue unconfirmed");
            });
            logQueue("mirror batch accepted count=" + std::to_string(rows.size()));
            return;
        } catch (const upnp::QueueBatchRejected &) {
            batchUnavailable = true;
            logQueue("mirror batch rejected; AddURIToQueue fallback");
        }
    }
    for (const auto &row : rows) {
        enqueue(value, ordinal, row.first, row.second, "queue enqueue unconfirmed");
        if (&row != &rows.back()) advancePrefix(value, ordinal++, row.first);
    }
}

// Bind edit callbacks to the last verified queue snapshot (I1).
void QueueRoom::Impl::configureWindowEdits(
    WindowPlan &plan,
    queue_audio::PlaylistSnapshot &snapshot,
    const std::string &originalUri,
    upnp::QueueSnapshot &value,
    queue_audio::WindowEdits::IO &io) {
    using Edits = queue_audio::WindowEdits;
    auto &before = plan.before;
    auto &entries = plan.entries;
    // Keep the verified input for each edit, including the navigation fence on removal.
    io.browse = [this, &value] {
        value = coordinator.browse();
        return Edits::Snapshot{value.update, value.uris};
    };
    io.remove = [this, &originalUri, &value](auto update, auto first, auto count) {
        removeWindowRows(originalUri, value, update, first, count);
    };
    io.insert = [this, &entries, &value](auto token, auto segment, auto ordinal) {
        const auto &entry = entries.at(token).at(segment);
        enqueue(value, ordinal, entry.uri, entry.didl, "queue-window-enqueue-unconfirmed");
    };
    io.insertMany = [this, &entries, &value](const auto &tokens, auto update, auto ordinal) {
        insertWindowRows(entries, value, tokens, update, ordinal);
    };
    io.log = [&snapshot, &before, this](const auto &message) {
        std::string indices;
        for (const auto &parent : before) {
            const auto slot = window.find(parent.token);
            indices += (indices.empty() ? "" : ",") + (slot ? std::to_string(slot->index) : "removed");
        }
        logQueue(message + " lms_indices=" + indices + " reason=" +
                 (lmsNavigation || refreshUpcoming ? "lms-navigation" : "playlist-change") +
                 " shuffle=" + std::to_string(snapshot.shuffle) + " repeat=" + std::to_string(snapshot.repeat));
    };
}

// Identify changed suffix ordinals for the seek replacement diagnostic (I4).
std::vector<unsigned> QueueRoom::Impl::shortenedRows(WindowPlan &plan) {
    auto &before = plan.before;
    auto &wanted = plan.wanted;
    std::vector<unsigned> partialReplacements;
    unsigned replacedOrdinal = 1;
    for (const auto &old : before) {
        const auto next = std::find_if(wanted.begin(), wanted.end(), [&](const auto &p) { return p.token == old.token; });
        if (next != wanted.end() && old.uris != next->uris && rowOwner.replacingShortenedRow(old.token))
            partialReplacements.push_back(replacedOrdinal);
        replacedOrdinal += old.uris.size();
    }
    return partialReplacements;
}

// Insert and verify each new segment before removing the old audible declaration (I1, I4).
void QueueRoom::Impl::replaceAnchoredSegments(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::WindowEdits::IO &io,
    std::vector<queue_audio::WindowEdits::Parent>::iterator old,
    std::vector<queue_audio::WindowEdits::Parent>::iterator target) {
    auto &navigationToken = nav.navigationToken;
    auto &audible = nav.audible;
    auto &rewindEcho = nav.rewindEcho;
    auto &before = plan.before;
    auto &selectedTarget = pairing.selectedTarget;
    auto &seekSent = pairing.seekSent;
    // Restarting an incomplete current parent needs a new declaration.
    // Insert and select it before removing the old audible URI.
    unsigned ordinal = 1;
    std::vector<std::string> expected;
    for (auto it = before.begin(); it != before.end(); ++it) {
        if (it < old) ordinal += it->uris.size();
        expected.insert(expected.end(), it->uris.begin(), it->uris.end());
    }
    auto check = [&] {
        auto value = io.browse();
        if (value.uris != expected) throw std::runtime_error("queue window ownership changed");
        return value;
    };
    auto update = check().update;
    for (unsigned segment = 0; segment < target->uris.size(); ++segment) {
        if (check().update != update) throw std::runtime_error("queue window revision changed");
        io.insert(target->token, segment, ordinal + segment);
        expected.insert(expected.begin() + ordinal - 1 + segment, target->uris[segment]);
        const auto after = check();
        if (after.update == update) throw std::runtime_error("queue window insertion unconfirmed");
        update = after.update;
    }
    if (!rewindEcho) {
        // The speaker's queue already includes the target, while
        // items still describes the outgoing row at this ordinal.
        speakerChanges->expectTrack(audible->index, navigationToken, target->uris.front(),
            ordinal, unsigned(expected.size()), "x-rincon-queue:" + room.uuid + "#0");
        actions.seekTrack(ordinal);
        seekSent = true;
    }
    selectedTarget = true;
    const auto latest = check();
    io.remove(latest.update, ordinal + target->uris.size(), old->uris.size());
    expected.erase(expected.begin() + ordinal - 1 + target->uris.size(),
                   expected.begin() + ordinal - 1 + target->uris.size() + old->uris.size());
    if (check().update == latest.update) throw std::runtime_error("queue window removal unconfirmed");
    old->uris = target->uris;
}

// Replace the selected parent only when it is still current and its URI list changed (I1).
void QueueRoom::Impl::replaceEditAnchor(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::WindowEdits::IO &io) {
    auto &navigationToken = nav.navigationToken;
    auto &before = plan.before;
    auto &wanted = plan.wanted;
    auto &anchor = plan.anchor;
    auto &superseded = pairing.superseded;
    if (lmsNavigation && anchor == navigationToken && !superseded) {
        auto old = std::find_if(before.begin(), before.end(), [navigationToken](const auto &parent) {
            return parent.token == navigationToken;
        });
        const auto target = std::find_if(wanted.begin(), wanted.end(), [navigationToken](const auto &parent) {
            return parent.token == navigationToken;
        });
        if (old != before.end() && target != wanted.end() && old->uris != target->uris) {
            replaceAnchoredSegments(nav, plan, pairing, io, old, target);
        }
    }
}

// Preserve a shared anchor when the verified layout must change (I1, I2).
void QueueRoom::Impl::applyWindowChanges(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::WindowEdits::IO &io,
    const std::vector<unsigned> &partialReplacements,
    bool &overlap) {
    using Edits = queue_audio::WindowEdits;
    auto &before = plan.before;
    auto &wanted = plan.wanted;
    std::optional<uint64_t> editAnchor = plan.anchor;
    replaceEditAnchor(nav, plan, pairing, io);
    if (lmsNavigation) {
        editAnchor.reset();
        for (const auto &old : before) for (const auto &next : wanted) {
            if (old.token != next.token) continue;
            if (old.uris == next.uris) {
                overlap = true;
                editAnchor = old.token;
            }
        }
    }
    const bool unchanged = before.size() == wanted.size() && std::equal(before.begin(), before.end(), wanted.begin(),
        [](const auto &a, const auto &b) { return a.token == b.token && a.uris == b.uris; });
    if (!unchanged) Edits(std::move(io)).apply(before, wanted, editAnchor);
    for (auto ordinal : partialReplacements)
        logQueue("window replace ordinal=" + std::to_string(ordinal) + " reason=seek-partial edits=2");
}

// Adopt only owned rows after the speaker moves during an edit (I1, I6).
void QueueRoom::Impl::rebaseWindow(WindowPlan &plan) {
    const auto &items = rowOwner.layout();
    auto &entries = plan.entries;
    // Earlier edits may already have committed. Rebase the worker model
    // from the actual owned queue before accepting the new row selection.
    const auto fresh = coordinator.browse();
    std::vector<Entry> rebased;
    for (const auto &uri : fresh.uris) {
        const Entry *match = nullptr;
        for (const auto &parent : entries) for (const auto &entry : parent.second)
            if (entry.uri == uri) match = &entry;
        if (!match) for (const auto &entry : items) if (entry.uri == uri) match = &entry;
        if (!match) throw std::runtime_error("queue ownership changed during navigation");
        rebased.push_back(*match);
    }
    rowOwner.commitLayout(std::move(rebased));
    windowDirty = true;
    nextWindowPoll = {};
    fastPoll();
    logQueue("window edit rebased reason=speaker-navigation lms_commands=0");
}

// Defer publication if a concurrent speaker move requires a fresh plan (I1).
bool QueueRoom::Impl::editWindow(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::PlaylistSnapshot &snapshot,
    bool &overlap) {
    const auto &items = rowOwner.layout();
    using Edits = queue_audio::WindowEdits;
    const auto originalAnchor = std::find_if(items.begin(), items.end(), [this](const auto &entry) {
        return entry.stream == current;
    });
    const auto originalUri = originalAnchor == items.end() ? std::string{} : originalAnchor->uri;
    Edits::IO io;
    upnp::QueueSnapshot value;
    configureWindowEdits(plan, snapshot, originalUri, value, io);
    const auto partialReplacements = shortenedRows(plan);
    try {
        // Minimise range and batch writes only for a shuffle of the audible playlist.
        if (!lmsNavigation && snapshot.shuffle != publishedWindowPolicy.shuffle && localShuffle(snapshot) &&
            Edits(io).shuffle(plan.before, plan.wanted, plan.anchor)) return true;
        applyWindowChanges(nav, plan, pairing, io, partialReplacements, overlap);
    } catch (const SpeakerMovedDuringEdit &) {
        rebaseWindow(plan);
        return false;
    }
    return true;
}

// Release superseded routes after confirmation, keeping the active packed producer (I1).
void QueueRoom::Impl::retireWindowRows(WindowTarget &nav, WindowPairing &pairing) {
    auto &navigationItem = nav.navigationItem;
    auto &retired = pairing.retired;
    auto &retiredLazy = pairing.retiredLazy;
    auto &packedMismatch = pairing.packedMismatch;
    for (const auto &lazy : retiredLazy) lazy->cancel();
    for (const auto &entry : retired) {
        const auto owner = entry.owner ? entry.owner : entry.stream;
        if (!packedMismatch || navigationItem->item != entry.item)
            queue.releaseParent(owner);
        uint64_t token;
        {
            std::lock_guard<std::mutex> lock(sourceMutex);
            token = rowOwner.sourceToken(owner).value();
        }
        releaseWindowParent(token, rowOwner.navigationFirst());
        route.retire(entry.uri);
        owned.erase(entry.uri);
    }
}

// Retire absent parents before committing the confirmed segment order (I1).
void QueueRoom::Impl::releaseAbsentRows(WindowPlan &plan, const std::set<uint64_t> &retained) {
    auto &before = plan.before;
    auto &entries = plan.entries;
    for (const auto &parent : before) {
        if (retained.count(parent.token)) continue;
        const auto &entry = entries.at(parent.token).front();
        if (const auto lazy = rowOwner.lazyRow(parent.token)) lazy->cancel();
        queue.releaseParent(entry.owner ? entry.owner : entry.stream);
        releaseWindowParent(parent.token);
        // A cached target may have a newer LMS producer clock while serving
        // its retained older audio. Retire both when the parent leaves.
        if (entry.owner && entry.owner != entry.stream) queue.releaseParent(entry.stream);
        for (const auto &uri : parent.uris) { route.retire(uri); owned.erase(uri); }
    }
}

// Seek and play the committed target only if this move is still current (I1, I5).
void QueueRoom::Impl::selectWindowTarget(WindowTarget &nav, WindowPairing &pairing) {
    const auto &items = rowOwner.layout();
    auto &navigationItem = nav.navigationItem;
    auto &audible = nav.audible;
    auto &rewindEcho = nav.rewindEcho;
    auto &selectedTarget = pairing.selectedTarget;
    auto &seekSent = pairing.seekSent;
    auto &rejectedOrdinal = pairing.rejectedOrdinal;
    auto &superseded = pairing.superseded;
    const auto target = std::find_if(items.begin(), items.end(), [&](const auto &entry) {
        return entry.stream == navigationItem->stream;
    });
    if (target == items.end()) throw std::logic_error("navigation target missing");
    if (!superseded) {
        current = target->stream;
        const auto selection = rowOwner.selectionAt(audible->index);
        // The index/token-keyed Selection owns a rewind echo. Its elapsed
        // position can already have advanced and is not new seek authority.
        const bool rewindAtTarget = rewindEcho;
        if (!selectedTarget && !rewindEcho && !rewindAtTarget) {
            actions.seekTrack(unsigned(target - items.begin()) + 1);
            seekSent = true;
        }
        lastElapsed = rewindAtTarget ? *selection->rewindMs / 1000 : 0;
        expectedState = "PLAYING";
        if (!rewindEcho) {
            // The first Play is still in effect across a track selection.
            if (state != "PLAYING" && !movingDuringStart()) actions.play();
            waitingForPlay = true;
            playAt = std::chrono::steady_clock::now();
        }
    }
    rejectedOrdinal = unsigned(target - items.begin()) + 1;
    reportPairingRejection(nav, pairing);
    fastPoll();
}

// Classify the move and record its edit, pairing and rewind outcome (I3, I5).
void QueueRoom::Impl::logWindowMove(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::PlaylistSnapshot &snapshot,
    const queue_audio::QueueWindow::Policy &previous,
    bool &overlap) {
    auto &navigationToken = nav.navigationToken;
    auto &audible = nav.audible;
    auto &selected = nav.selected;
    auto &rewindEcho = nav.rewindEcho;
    auto &wanted = plan.wanted;
    auto &reused = pairing.reused;
    auto &bound = pairing.bound;
    if (!overlap) logQueue("window rebuild reason=" + std::string(snapshot.shuffle != previous.shuffle ? "reorder" : "out-of-range") + " lms_commands=0");
    unsigned history = 0;
    for (const auto &parent : wanted) {
        if (parent.token == navigationToken) break;
        ++history;
    }
    logQueue("window lms-nav from_index=" + std::to_string(navigationFrom) + " to_index=" +
        std::to_string(audible->index) + " action=" + (overlap ? "slide" : "rebuild") +
        " history=" + std::to_string(history) + " lms_commands=" +
        std::to_string(rowOwner.appCommands(navigationToken)) + " kind=" +
        (navigationFrom == audible->index ? (snapshot.timeMs < 500 ? "previous" : "seek") : navigationFrom + 1 == audible->index ? "next" :
         navigationFrom == audible->index + 1 ? "previous" : "jump") +
        " edits=" + std::to_string(queueEdits - navigationEdits));
    if (const auto reason = rowOwner.replacementReason(navigationToken); reason)
        logQueue("window pairing lms_index=" + std::to_string(audible->index) +
            " decision=re-produced reason=" + *reason +
            " lms_commands=" + std::to_string(rowOwner.appCommands(navigationToken)));
    else if (reused || bound) logQueue("window pairing lms_index=" + std::to_string(audible->index) +
        " decision=paired lms_commands=" + std::to_string(rowOwner.appCommands(navigationToken)));
    if (reused) logQueue("window retained target audio reused lms_commands=0");
    if (bound) logQueue("window lazy target producer adopted lms_commands=0");
    if (rewindEcho) requestStatus();
    if (rewindEcho) logQueue("window pairing lms_index=" + std::to_string(audible->index) +
        " decision=paired reason=speaker-rewind elapsed_ms=" + std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - selected->issued).count()) +
        " lms_commands=0");
}

// Distinguish a completed LMS move from a speaker or natural advance (I1).
void QueueRoom::Impl::finishWindowMove(
    WindowTarget &nav,
    WindowPlan &plan,
    WindowPairing &pairing,
    queue_audio::PlaylistSnapshot &snapshot,
    const queue_audio::QueueWindow::Policy &previous,
    bool &overlap) {
    auto &navigationToken = nav.navigationToken;
    auto &audible = nav.audible;
    auto &wanted = plan.wanted;
    if (lmsNavigation) {
        selectWindowTarget(nav, pairing);
        logWindowMove(nav, plan, pairing, snapshot, previous, overlap);
        rowOwner.clearReplacement(navigationToken);
        rowOwner.retireSelection(audible->index);
        lmsNavigation = navigationSelecting = false;
        rowOwner.clearNavigationTarget();
    } else if (publishedWindowIndex && *publishedWindowIndex != audible->index) {
        unsigned history = 0;
        for (const auto &parent : wanted) {
            if (parent.token == audible->token) break;
            ++history;
        }
        logQueue("window lms-nav from_index=" + std::to_string(*publishedWindowIndex) +
            " to_index=" + std::to_string(audible->index) + " action=slide history=" +
            std::to_string(history) + " lms_commands=" + std::to_string(rowOwner.appCommands(audible->token)) + " kind=" +
            (rowOwner.appCommands(audible->token) ?
                (*publishedWindowIndex + 1 == audible->index ? "next" :
                 *publishedWindowIndex == audible->index + 1 ? "previous" : "jump") : "natural"));
    }
}

// Publish the confirmed policy and reschedule deferred history work (I1, I2).
void QueueRoom::Impl::publishWindow(WindowTarget &nav, WindowPairing &pairing, queue_audio::PlaylistSnapshot &snapshot) {
    auto &audible = nav.audible;
    auto &deferredUpcoming = pairing.deferredUpcoming;
    rowOwner.retireAppEcho(audible->token);
    // Keep the first-window marker across a burst. The next ordinary poll
    // fills missing rows, while a new selection can still preempt that fill.
    if (!pairing.expandingStart) publishedWindowIndex = audible->index;
    playlist = std::move(snapshot);
    publishedWindowPolicy = window.policy();
    refreshUpcoming = deferredUpcoming;
    windowDirty = deferredUpcoming || pairing.expandingStart;
    if (deferredUpcoming) nextWindowPoll = {};
    if (generationRebuildEdits && !deferredUpcoming) {
        logQueue("window rebuild reason=playlist-change edits=" + std::to_string(queueEdits - *generationRebuildEdits));
        generationRebuildEdits.reset();
    }
    publish();
}

// Confirm the playlist and audible anchor, resolve a retained seek or pair a
// target, then verify queue edits before retiring rows and publishing the move.
void QueueRoom::Impl::reconcileWindow() {
    WindowTarget nav{rowOwner.navigationToken(), rowOwner.navigationTarget()};
    auto &navigationToken = nav.navigationToken;
    queue_audio::PlaylistSnapshot snapshot;
    if (!readWindowSnapshot(nav, snapshot)) return;
    queue_audio::QueueWindow::Policy previous;
    if (!windowChanged(snapshot, previous)) return;
    WindowPlan plan;
    auto &wanted = plan.wanted;
    auto &entries = plan.entries;
    if (!collectWindowRows(plan)) return;
    findEditAnchor(nav, plan);
    if (!selectAudibleSlot(nav, plan, snapshot)) return;
    if (!tryWindowSeek(nav, plan, snapshot)) return;
    if (lmsNavigation) exactPosition.supersede();
    WindowPairing pairing;
    const auto reportRejection = [&]() noexcept {
        reportPairingRejection(nav, pairing);
    };
    struct ReportOnExit {
        const decltype(reportRejection) &report;
        ~ReportOnExit() { report(); }
    } reportOnExit{reportRejection};
    pairing.packedMismatch = lmsNavigation && rowOwner.replacementReason(navigationToken) ==
        std::optional<std::string>("immutable-packed-mismatch");
    if (!pairTarget(nav, plan, pairing)) return;
    leaveSeekSuffix(nav, plan, pairing);
    if (!planWindowRows(nav, plan, pairing)) return;
    bool overlap = false;
    if (!editWindow(nav, plan, pairing, snapshot, overlap)) return;
    retireWindowRows(nav, pairing);
    std::vector<Entry> reordered;
    std::set<uint64_t> retained;
    for (const auto &parent : wanted) {
        retained.insert(parent.token);
        for (const auto &entry : entries.at(parent.token)) reordered.push_back(entry);
    }
    releaseAbsentRows(plan, retained);
    rowOwner.commitLayout(std::move(reordered));
    finishWindowMove(nav, plan, pairing, snapshot, previous, overlap);
    publishWindow(nav, pairing, snapshot);
}
queue_audio::PlaylistSnapshot QueueRoom::Impl::readPlaylist(bool confirming) {
    auto ready = PlaylistClock::now();
    const bool retry = confirming && snapshotRefusal &&
        snapshotRefusal->request == rowOwner.currentRequest();
    // Leave time for the producer inside the lazy reader's three-second budget.
    unsigned timeout = retainedRows ? 1500 : 0;
    if (retry) {
        if (!playlistReads.empty())
            ready = std::max(ready, playlistReads.back() + std::chrono::milliseconds(250));
        if (playlistReads.size() == 4)
            ready = std::max(ready, playlistReads.front() + std::chrono::seconds(1));
        if (ready >= snapshotRefusal->deadline)
            throw std::runtime_error("playlist-confirmation-expired");
        std::this_thread::sleep_until(ready);
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            snapshotRefusal->deadline - PlaylistClock::now()).count();
        if (remaining <= 0) throw std::runtime_error("playlist-confirmation-expired");
        timeout = unsigned(remaining);
    }
    if (playlistReads.size() == 4) playlistReads.pop_front();
    playlistReads.push_back(PlaylistClock::now());
    logQueue("playlist status read");
    try {
        auto snapshot = reader.read(host, mac, 9090, timeout);
        playlistReads.back() = PlaylistClock::now();
        return snapshot;
    } catch (...) {
        playlistReads.back() = PlaylistClock::now();
        throw;
    }
}
void QueueRoom::Impl::finishSnapshotRefusal(const char *decision) {
    if (!snapshotRefusal) return;
    if (!snapshotRefusal->expired)
        logQueue(std::string("window snapshot refusal ended decision=") + decision);
    snapshotRefusal.reset();
}
bool QueueRoom::Impl::snapshotRetryExpired() {
    if (!snapshotRefusal || snapshotRefusal->request != rowOwner.currentRequest()) return false;
    if (!snapshotRefusal->expired && PlaylistClock::now() >= snapshotRefusal->deadline) {
        snapshotRefusal->expired = true;
        logQueue("window snapshot refusal ended decision=retain-last-confirmed reason=retry-expired");
    }
    return snapshotRefusal->expired;
}
bool QueueRoom::Impl::acceptSnapshot(queue_audio::PlaylistSnapshot &snapshot, bool admittingStart) {
    const auto known = playlist.entries.size();
    const auto busy = [this] {
        std::lock_guard<std::mutex> lock(mutex);
        return selecting || lmsNavigation || navigationSelecting || rowOwner.hasSelections() ||
            selectionDeferred.load() || !commands.empty() || windowDirty ||
            navigationDeadline != std::chrono::steady_clock::time_point{} ||
            PlaylistClock::now() < ownUntil;
    };
    const auto request = rowOwner.currentRequest();
    if (snapshotRefusal && snapshotRefusal->request != request)
        finishSnapshotRefusal("superseded");
    // LMS publishes the load revision after it installs the complete list and
    // jumps to the selected entry. A q+s admission distinguishes this jump
    // from an ordinary decode-ahead start. An independent read corroborates
    // the selected index, revision and ordered entries.
    const auto startsNewRevision = [&](const auto &candidate) {
        return admittingStart && selectedRequest == request &&
            (navigationSelecting || selectedNewPlay) && candidate.mode == "play" &&
            !candidate.revision.empty() && candidate.revision != playlist.revision;
    };
    using Decision = queue_audio::QueueRowOwner::SnapshotDecision;
    const auto decision = rowOwner.snapshotDecision(playlist, snapshot,
        snapshot.entries.size() < known && busy(), startsNewRevision(snapshot));
    if (decision == Decision::Accept) {
        finishSnapshotRefusal("accepted");
        return true;
    }
    if (snapshotRetryExpired()) {
        // A clear that becomes idle has new authority to seek a fresh empty
        // read. The expired start itself cannot authorize another retry.
        if (decision != Decision::ConfirmClear) return false;
        finishSnapshotRefusal("idle-clear");
    }
    const bool empty = snapshot.entries.empty();
    if (!snapshotRefusal) {
        snapshotRefusal = SnapshotRefusal{PlaylistClock::now() + std::chrono::seconds(1), request};
        logQueue("window snapshot rejected reason=" + std::string(empty ? "unconfirmed-clear" : "short-in-flight") +
                 " known=" + std::to_string(known) + " received=" + std::to_string(snapshot.entries.size()) +
                 " waiting=" + (empty ? "fresh-empty-and-idle" : "confirmed-playlist-revision"));
    }
    if (PlaylistClock::now() < snapshotRefusal->deadline) {
        if (decision == Decision::ConfirmReplacement || decision == Decision::ConfirmClear) {
            std::optional<queue_audio::PlaylistSnapshot> fresh;
            try {
                fresh = readPlaylist(true);
            } catch (const std::exception &) {
                // An unavailable confirmation leaves the previous window in place.
            }
            if (request != rowOwner.currentRequest()) {
                finishSnapshotRefusal("superseded");
                return false;
            }
            if (snapshotRetryExpired()) return false;
            if (fresh && fresh->entries.size() >= known) {
                snapshot = std::move(*fresh);
                finishSnapshotRefusal("accepted-fresh");
                return true;
            }
            if (fresh && decision == Decision::ConfirmReplacement && rowOwner.confirmsReplacement(snapshot, *fresh) &&
                (!startsNewRevision(snapshot) || startsNewRevision(*fresh))) {
                snapshot = std::move(*fresh);
                finishSnapshotRefusal("confirmed-replacement");
                logQueue("window snapshot accepted reason=new-playlist-generation");
                return true;
            }
            if (fresh && decision == Decision::ConfirmClear && fresh->entries.empty() && !busy()) {
                snapshot = std::move(*fresh);
                finishSnapshotRefusal("confirmed-clear");
                return true;
            }
        }
    }
    return false;
}
void QueueRoom::Impl::arbitrateSelection(uint64_t token, const std::string &reason) {
    const auto slot = window.find(token);
    if (!slot) return;
    const auto existing = rowOwner.selectionAt(slot->index);
    if (existing && existing->token == token) {
        logQueue("selection bind lms_index=" + std::to_string(slot->index) + " reason=owned-selection lms_commands=0");
        return;
    }
    queue_audio::PlaylistSnapshot snapshot;
    if (retainedRows) {
        if (!resumeRows(snapshot)) return rowOwner.lazyRow(token)->refuse();
    } else snapshot = readPlaylist();
    if (snapshot.entries.size() < playlist.entries.size()) {
        logQueue("window snapshot rejected reason=selection-short");
        snapshot = readPlaylist();
    }
    if (snapshot.entries.size() >= playlist.entries.size() && snapshot.index < snapshot.entries.size() &&
        snapshot.index == slot->index && snapshot.mode != "stop") {
        const auto lazy = rowOwner.lazyRow(token);
        if (lazy && !lazy->ready()) {
            auto first = queue.latestOccurrence() + 1;
            std::lock_guard<std::mutex> sourceLock(sourceMutex);
            for (const auto &record : queue.snapshot()) {
                const auto identity = rowOwner.sourceToken(record.source.occurrence);
                if (!record.parent && record.incomplete.empty() && record.fault.empty() &&
                    identity && *identity == token)
                    first = std::min(first, record.source.occurrence);
            }
            rowOwner.bindSelection(slot->index, token, first);
        }
        logQueue("selection bind lms_index=" + std::to_string(slot->index) + " reason=already-selected lms_commands=0");
        return;
    }
    rowOwner.enqueueSelection(slot->index, token);
    logQueue("selection queued lms_index=" + std::to_string(slot->index) + " reason=" + reason);
    advanceSelections();
}
void QueueRoom::Impl::selectionPublished(unsigned index) {
    if (rowOwner.acknowledgePublication(index)) fastPoll();
}
void QueueRoom::Impl::advanceSelections() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!commands.empty() || selecting || selectionDeferred.load()) return;
    }
    // LMS has one producer. Drain each live declaration before selecting the
    // next index, so a rapid burst cannot cancel an earlier HTTP promise.
    for (const auto &[index, selection] : rowOwner.selectionSnapshot()) {
        const auto lazy = rowOwner.lazyRow(selection.token);
        if (selection.phase != Selection::Published && lazy && lazy->abandoned()) {
            logQueue("selection retired reason=reader-left lms_index=" + std::to_string(index));
            rowOwner.retireSelection(index);
        }
    }
    if (rowOwner.hasProducingSelection()) return;
    while (const auto next = rowOwner.dequeueSelection()) {
        const auto index = *next;
        const auto selection = rowOwner.selectionAt(index);
        if (!selection) continue;
        // A natural start for this same occurrence may arrive before LMS's
        // playlist index advances. Parse its declaration before our one app
        // selection cancels it; never restart a half-admitted codec header.
        const auto latest = queue.latestOccurrence();
        const auto records = queue.snapshot();
        if (!rowOwner.drainDeclarations(records)) {
            rowOwner.deferSelection(index);
            return;
        }
        const auto producer = std::find_if(records.begin(), records.end(), [&](const auto &record) {
            return record.source.occurrence == latest && record.sourceToken == selection->token &&
                   record.incomplete.empty() && record.fault.empty();
        });
        if (producer != records.end() && (!producer->item ||
            producer->awaitingProof())) {
            rowOwner.deferSelection(index);
            return;
        }
        Selection issued;
        {
            std::lock_guard<std::mutex> lock(mutex);
            issued = rowOwner.issueSelection(index, queue.latestOccurrence() + 1, std::chrono::steady_clock::now());
        }
        rowOwner.noteAppSelection(issued.token, issued.first);
        if (issued.rewindMs) {
            shadow.time(*issued.rewindMs / 1000);
            roomLmsCommand(host, mac, "time " + std::to_string(*issued.rewindMs / 1000),
                           "speaker-rewind", logQueue);
            logQueue("selection issued lms_index=" + std::to_string(index) + " reason=speaker-rewind lms_commands=1");
            return;
        }
        const auto lazy = rowOwner.lazyRow(issued.token);
        shadow.index(index);
        roomLmsCommand(host, mac, "playlist index " + std::to_string(index),
                       lazy && lazy->waiting() ?
                           "lazy-pcm-get" : "speaker-nav", logQueue);
        if (lazy) {
            lazy->commandIssued();
            logQueue("lazy activated lms_index=" + std::to_string(index) + " lms_commands=1");
        }
        rowOwner.noteAppCommand(issued.token);
        logQueue("selection issued lms_index=" + std::to_string(index) + " lms_commands=1");
        return;
    }
}

bool QueueRoom::Impl::resumeRows(queue_audio::PlaylistSnapshot &snapshot) {
    try { snapshot = readPlaylist(); }
    catch (const std::exception &) {
        logQueue("queue return refused reason=lms-unavailable");
        return false;
    }
    if (snapshot.entries.size() != playlist.entries.size() ||
        !std::equal(snapshot.entries.begin(), snapshot.entries.end(), playlist.entries.begin(),
            [](const auto &a, const auto &b) { return a.id == b.id && a.url == b.url; })) {
        logQueue("queue return refused reason=playlist-changed");
        return false;
    }
    std::string uri;
    if (coordinator.currentRoom().coordinator != room.name || !speaker->currentUri(uri) ||
        uri != "x-rincon-queue:" + room.uuid + "#0") {
        logQueue("queue return refused reason=foreign-source");
        return false;
    }
    ownership.adopt();
    retainedRows = externalReleased = sourceAway = false;
    started = true;
    expectedState = state = "PLAYING";
    fastPoll();
    logQueue("queue return adopted");
    return true;
}

void QueueRoom::Impl::activateLazy(uint64_t token) {
    append();
    const auto found = rowOwner.lazyRow(token);
    if (!found || !window.find(token) || !found->claimActivation()) return;
    arbitrateSelection(token, "lazy-pcm-get");
}

void QueueRoom::Impl::replaceMismatchedPack(uint64_t token) {
    if (lmsNavigation || !started || faulted || sourceAway || !window.find(token)) return;
    const auto &items = rowOwner.layout();
    const auto playing = std::find_if(items.begin(), items.end(), [&](const auto &entry) {
        return entry.stream == current && entry.item &&
            rowOwner.sourceToken(entry.owner ? entry.owner : entry.stream) == token;
    });
    if (playing == items.end()) return;
    rowOwner.preparePackedReplacement(token, *playing);
    navigationFrom = publishedWindowIndex.value_or(playlist.index);
    navigationEdits = queueEdits;
    lmsNavigation = true;
    windowDirty = true;
    nextWindowPoll = {};
    logQueue("packed replacement token=" + std::to_string(token) + " reason=immutable-packed-mismatch");
}

QueueRoom::Impl::Entry QueueRoom::Impl::makeRow(const queue_audio::QueueWindow::Slot &slot,
                                             const Entry *produced, unsigned bits, unsigned knownRate) {
    const auto lazy = rowOwner.prepareLazyRow([this, token = slot.token] {
        std::lock_guard<std::mutex> lock(mutex);
        if (closing) return;
        commands.push_back({'L', token});
        this->changed.notify_all();
    });
    const auto kind = produced ? produced->item->descriptor().kind :
        remotePlaybackSource(slot.track.id, slot.track.remote, slot.track.url)
            ? queue_audio::PromiseKind::UpperBound : queue_audio::PromiseKind::Exact;
    upnp::QueueMetadata metadata;
    auto rate = produced ? produced->item->descriptor().rate : knownRate;
    if (!rate) {
        rate = slot.track.sampleRate;
        const auto cap = paths.conversionRate();
        if (cap && rate > cap) {
            try { rate = yeney::Decimator::targetRate(rate, cap); }
            catch (const std::runtime_error &) {
                // A rate the decoder cannot convert is not a known FLAC rate.
            }
        }
    }
    const auto format = route.formatFor(kind, rate);
    metadata.bits = format == queue_audio::Format::Flac ?
        (produced ? produced->item->descriptor().bits : bits) : 24;
    if (route.canPack(format)) lazy->setPackedDepth(metadata.bits);
    const auto controller = speaker->controllerUri();
    metadata.url = controller + route.publishDeferred(1, "lazy-" + std::to_string(slot.token) + "-" + std::to_string(++lazySerial),
        [lazy, token = slot.token](upnp::StreamRequest &request) {
            const auto start = std::chrono::steady_clock::now();
            auto item = lazy->resolve(request, std::chrono::seconds(3));
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
            std::printf("yeney: queue lazy %s token=%llu elapsed_ms=%lld lms_commands=%u\n",
                item ? "headers" : (ms >= 2990 ? "deadline" : "abandoned"),
                (unsigned long long)token, (long long)ms, lazy->commandCount());
            return item;
        }, [lazy](bool audio) { return audio ? lazy->readyAudio() : lazy->ready(); }, kind, metadata.bits, rate,
        [this, token = slot.token] {
            std::lock_guard<std::mutex> lock(mutex);
            if (closing) return;
            commands.push_back({'M', token});
            changed.notify_all();
        });
    metadata.session = session + "-" + std::to_string(slot.token);
    metadata.title = slot.track.title; metadata.artist = slot.track.artist; metadata.album = slot.track.album;
    metadata.artwork = slot.track.artwork(host, controller + upnp::iconUri);
    metadata.rate = 1; // Duration scale only; deferred DIDL omits sampleFrequency.
    metadata.frames = uint64_t(slot.track.duration);
    metadata.deferred = true;
    if (produced) {
        const auto &descriptor = produced->item->descriptor();
        metadata.frames = (produced->item->contentLength().value() - 44) / 6;
        metadata.rate = descriptor.rate;
        metadata.size = queue_audio::rowLength(format, metadata.frames, metadata.rate, metadata.bits);
        metadata.omitSize = route.canPack(format);
        metadata.deferred = false;
        metadata.preciseDuration = produced->item->descriptor().kind == queue_audio::PromiseKind::UpperBound;
        if (!lazy->publish(produced->item, produced->stream)) throw std::logic_error("partial row declaration rejected");
    }
    upnp::sanitizeXmlFields({{"title", &metadata.title}, {"artist", &metadata.artist},
        {"album", &metadata.album}, {"artwork", &metadata.artwork}});
    // Placeholder identities descend from the top; core continuations grow
    // upward from the midpoint. Never alias their first continuation IDs.
    const auto id = UINT64_MAX - slot.token;
    {
        std::lock_guard<std::mutex> lock(sourceMutex);
        rowOwner.registerPlaceholder(id, slot.index, slot.token);
    }
    rowOwner.registerLazyRow(slot.token, lazy);
    Entry result{id, metadata.url, {}, slot.track.url, 0, metadata.title, 0, 0, upnp::queueDidl(metadata)};
    owned.insert(metadata.url);
    return result;
}

} // namespace bridge
