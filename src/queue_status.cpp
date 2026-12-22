// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
namespace bridge {
void QueueRoom::Impl::publish() {
    const auto &items = rowOwner.layout();
    std::vector<std::shared_ptr<queue_audio::Item>> retained, preferred;
    auto playing = std::find_if(items.begin(), items.end(), [this](const auto &entry) { return entry.stream == current; });
    if (playing != items.end()) {
        uint64_t parent = 0; unsigned parents = 0;
        for (auto row = playing; row != items.end(); ++row) {
            const auto owner = row->owner ? row->owner : row->stream;
            if (owner != parent) { parent = owner; if (++parents > 4) break; }
            if (row->item) (parents <= 2 ? retained : preferred).push_back(row->item);
        }
    }
    if (playing != items.end()) {
        for (auto row = items.begin(); row != items.end(); ++row) {
            const auto offset = row - playing;
            route.setPackedDistance(row->uri, row->item,
                offset == 0 || offset == 1 ? std::nullopt : std::optional<size_t>(std::abs(offset)));
        }
    }
    queue.protectWindow(std::move(retained), std::move(preferred));
    ModeStatus v;
    v.queueBackup = backup;
    v.convertedJoin = convertedJoin;
    v.requested = v.active = "queue";
    v.reason = pathReason;
    v.path = pathReason == "remote-source" ? "stream" : "relay";
    v.state = state;
    v.transportStatus = transportStatus;
    if (unansweredReads)
        v.speakerSilentMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - firstUnanswered).count();
    v.positionSource = activePositionSource.empty() ? "upnp" : activePositionSource;
    v.positionPrecision = activePositionPrecision;
    v.positionSourceReason = activePositionReason;
    if (websocketPosition) {
        v.speakerPlaybackError = websocketPosition->playbackError();
        v.speakerRawState = websocketPosition->rawState();
        v.speakerQuality = websocketPosition->quality();
        const auto link = websocketPosition->linkStatus();
        v.positionLink = link.uneven ? "uneven" : "even";
        if (v.positionSource == "websocket") v.positionPrecisionMs = link.precisionMs;
        v.positionLastTrustedAnswer = link.lastTrustedAnswer;
        // Export the same owned speaker clock as STAT. Never use a previous
        // item's coordinate while its successor is being identified.
        if (v.positionSource == "websocket" && playing != items.end() && playing->item &&
            !externalReleased && (state == "PLAYING" || state == "PAUSED")) {
            const auto now = positionMonotonic();
            const auto sample = websocketPosition->position(now);
            if (sample && !sample->held && sample->item == std::to_string(playing - items.begin() + 1) &&
                !speakerTransitioning(sample->state) && current == queue.audibleOccurrence()) {
                v.positionMs = queue.audibleElapsedMs(current);
                if (v.positionMs) v.positionMonoMs = uint64_t(now * 1000);
            }
        }
    }
    v.owned = ownership.active() && !externalReleased;
    v.occurrence = current;
    v.lastFault = fault;
    for (const auto &item : items) {
        if (externalReleased) break;
        v.ownedUris.push_back(item.uri);
        if (item.stream == current) {
            v.currentUri = item.uri;
            v.title = item.title;
            v.renderedRate = item.item ? item.item->descriptor().rate : 0;
        }
    }
    if (publishedState != v.state || publishedUri != v.currentUri) {
        logQueue("relay-change state=" + publishedState + "->" + v.state + " current=" + publishedUri + "->" +
                 v.currentUri);
        publishedState = v.state;
        publishedUri = v.currentUri;
    }
    status.publish(std::move(v));
    // Bypass the periodic stream sampler's one-second throttle. Snapshot
    // publication happens in the same call as every relay state update.
    streamMetrics().publishPlayback();
}
} // namespace bridge
