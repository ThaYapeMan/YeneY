// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_coordinator.h"
#include "../playback_mode.h"
#include "../transport_source.h"
#include <algorithm>
#include <ctime>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>
namespace upnp {
namespace {
// Headers can arrive before a body stalls. Only a complete reply settles a read.
bool unanswered(const HttpResponse &http) {
    return !http.status || (http.status == 200 && !http.error.empty());
}
// These writes have state evidence for deciding a missing reply.
bool verifiedWrite(const std::string &action) {
    return action == "SetPlayMode" || action == "AddURIToQueue" || action == "AddMultipleURIsToQueue" ||
           action == "RemoveTrackRangeFromQueue" || action == "Play" || action == "Pause" || action == "Seek" ||
           action == "SetAVTransportURI" || action == "Stop" || action == "SetCrossfadeMode";
}
struct CleanupDeferred {};
struct SoapFailure : std::runtime_error {
    std::string code;
    SoapFailure(const std::string &message, std::string fault)
        : std::runtime_error(message), code(std::move(fault)) {}
};

std::string backupMinute(const std::string &title, const std::string &prefix) {
    if (title.compare(0, prefix.size(), prefix) || title.size() != prefix.size() + 16)
        return {};
    const auto minute = title.substr(prefix.size());
    for (size_t i = 0; i < minute.size(); ++i) {
        const char separator = i == 4 || i == 7 ? '-' : i == 10 ? ' ' : i == 13 ? ':' : 0;
        if (separator ? minute[i] != separator : minute[i] < '0' || minute[i] > '9')
            return {};
    }
    const auto digits = [&](size_t i) { return (minute[i] - '0') * 10 + minute[i+1] - '0'; };
    const int year = digits(0) * 100 + digits(2), month = digits(5), day = digits(8);
    constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (!year || month < 1 || month > 12 || day < 1 ||
        day > days[month-1] + (month == 2 && leap) || digits(11) > 23 || digits(14) > 59)
        return {};
    return minute;
}

// Quote diagnostic fields without truncation or embedded log-line boundaries.
std::string diagnostic(const std::string &text) {
    std::ostringstream out;
    out << '"';
    for (unsigned char c : text) {
        if (c == '"' || c == '\\')
            out << '\\' << c;
        else if (c < 32)
            out << "\\u00" << std::hex << std::setfill('0') << std::setw(2) << unsigned(c);
        else
            out << c;
    }
    out << '"';
    return out.str();
}
uint32_t number(const std::string &text) {
    uint64_t value = 0;
    if (text.empty())
        throw std::runtime_error("queue-invalid-number");
    for (char c : text) {
        if (c < '0' || c > '9' || value > (UINT32_MAX - unsigned(c - '0')) / 10)
            throw std::runtime_error("queue-invalid-number");
        value = value * 10 + unsigned(c - '0');
    }
    return uint32_t(value);
}
std::string local(const XmlNode &n) { return n.name.substr(n.name.find(':') + 1); }
uint64_t creation(const XmlNode &item) {
    std::tm tm{};
    std::istringstream input(item.value("date"));
    input >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (!input.fail() && input.peek() == 'Z') {
        auto value = timegm(&tm);
        if (value > 0)
            return uint64_t(value);
    }
    auto title = item.value("title");
    if (title.compare(0, 13, "Before YeneY "))
        return 0;
    tm = {};
    tm.tm_isdst = -1;
    std::istringstream name(title.substr(13));
    name >> std::get_time(&tm, "%Y-%m-%d %H:%M");
    if (name.fail())
        return 0;
    auto value = mktime(&tm);
    return value > 0 ? uint64_t(value) : 0;
}
XmlNode didl(const SoapResult &result) {
    XmlNode node;
    if (!parseXml(result.response.value("Result"), node) || local(node) != "DIDL-Lite")
        throw std::runtime_error("queue-invalid-browse-didl");
    return node;
}
} // namespace
QueueCoordinator::QueueCoordinator(Speaker s, std::function<void(const std::string &)> logger, unsigned ms)
    : room(std::move(s)), log(std::move(logger)), timeout(ms) {
    if (bridge::selectPlaybackMode("queue", room, true).selected != bridge::PlaybackMode::Queue || !timeout)
        throw std::invalid_argument("queue-coordinator-unconfirmed");
}
void QueueCoordinator::discover() {
    if (!services.empty())
        return;
    HttpUrl description;
    if (!parseHttpUrl(room.location, description) || description.host != room.ip)
        throw std::runtime_error("queue-device-description-unavailable");
    auto response = read([&] {
        auto result = httpGet(description, readDeadline ? readDeadline(timeout) : timeout);
        if (waitForRead && unanswered(result))
            throw QueueReadUnanswered("device-description", result.error);
        if (result.status && answered) answered();
        return result;
    });
    XmlNode root;
    if (response.status != 200 || !response.error.empty() || !parseXml(response.body, root))
        throw std::runtime_error("queue-device-description-invalid");
    const auto device = root.child("device");
    if (!device || device->value("UDN") != "uuid:" + room.uuid)
        throw std::runtime_error("queue-coordinator-identity-changed");
    std::map<std::string, Endpoint> found;
    std::function<void(const XmlNode &)> visit = [&](const XmlNode &node) {
        if (local(node) == "service") {
            const auto urn = node.value("serviceType");
            for (const auto &name : {"AVTransport", "Queue", "ContentDirectory", "ZoneGroupTopology"}) {
                const auto expected = std::string(name) == "Queue"
                                          ? "urn:schemas-sonos-com:service:Queue:1"
                                          : "urn:schemas-upnp-org:service:" + std::string(name) + ":1";
                if (urn != expected)
                    continue;
                auto path = node.value("controlURL");
                HttpUrl url;
                if (!path.empty() && path[0] == '/')
                    url = {description.host, path, description.port};
                else if (path.find("://") == std::string::npos) {
                    auto slash = description.path.rfind('/');
                    url = {description.host, description.path.substr(0, slash + 1) + path, description.port};
                } else if (!parseHttpUrl(path, url))
                    throw std::runtime_error("queue-invalid-control-url");
                if (path.empty() || url.host != description.host || url.port != description.port)
                    throw std::runtime_error("queue-foreign-control-endpoint");
                if (!found.emplace(name, Endpoint{urn, url}).second)
                    throw std::runtime_error("queue-duplicate-service");
            }
        }
        for (const auto &child : node.children)
            visit(child);
    };
    visit(*device);
    if (found.size() != 4)
        throw std::runtime_error("queue-required-service-unavailable");
    services = std::move(found);
}
SoapResult QueueCoordinator::raw(const std::string &service, const std::string &action,
                                 const SoapArguments &args) {
    const bool readOnly = action.compare(0, 3, "Get") == 0 || action == "Browse";
    if (readOnly) return read([&] { return request(service, action, args, true); });
    return request(service, action, args, false);
}
SoapResult QueueCoordinator::request(const std::string &service, const std::string &action,
                                     const SoapArguments &args, bool readOnly) {
    if (cleanupActive && !cleanupActive())
        throw CleanupDeferred{};
    discover();
    const auto &endpoint = services.at(service);
    std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                       "<s:Envelope "
                       "xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><u:" +
                       action + " xmlns:u=\"" + endpoint.urn + "\">";
    for (const auto &a : args)
        body += "<" + a.first + ">" + xmlEscape(a.second) + "</" + a.first + ">";
    body += "</u:" + action + "></s:Body></s:Envelope>";
    if (cleanupActive && !cleanupActive())
        throw CleanupDeferred{};
    auto http =
        httpPost(endpoint.url,
                 {{"Content-Type", "text/xml"}, {"SOAPACTION", "\"" + endpoint.urn + "#" + action + "\""}},
                 body, readOnly && readDeadline ? readDeadline(timeout) : timeout);
    if (readOnly && waitForRead && unanswered(http)) throw QueueReadUnanswered(action, http.error);
    if (http.status && answered) answered();
    auto result = parseSoap(http.body, action);
    const bool poll = action == "GetPositionInfo" || action == "GetTransportInfo" || action == "GetMediaInfo" ||
        action == "GetZoneGroupState" || action == "Browse";
    if (log && (!poll || !http.error.empty() || http.status != 200 || !result.ok))
        log("queue SOAP action=" + action + " HTTP=" + std::to_string(http.status) +
            " fault=" + result.faultCode +
            ((!http.error.empty() || http.status != 200 || !result.ok)
                 ? " errorCode=" + diagnostic(result.faultCode) + " errorDescription=" +
                       diagnostic(result.faultDescription) + " request=" + diagnostic(body)
                 : ""));
    // A missing status leaves the write outcome unknown. Keep answered faults on the SOAP path.
    // A refused optional setting is already logged above. Let playback continue.
    if ((action == "SetPlayMode" || action == "GetTransportSettings") && http.status && !result.faultCode.empty())
        return result;
    if (unanswered(http) && verifiedWrite(action)) throw QueueWriteUnanswered(action);
    if (!http.error.empty() || http.status != 200 || !result.ok) {
        const auto message = "queue-soap-error action=" + action + " fault=" + result.faultCode + " error=" + http.error;
        if (action == "AddMultipleURIsToQueue") throw QueueBatchRejected(message);
        throw SoapFailure(message, http.status == 500 && http.error.empty() ? result.faultCode : "");
    }
    return result;
}
Speaker QueueCoordinator::currentRoom() {
    auto topology = raw("ZoneGroupTopology", "GetZoneGroupState", {});
    auto speakers = parseTopology(topology.response.value("ZoneGroupState"));
    auto selected = std::find_if(speakers.begin(), speakers.end(),
                                 [&](const auto &s) { return s.uuid == room.uuid; });
    if (selected == speakers.end() || selected->name != room.name || selected->ip != room.ip)
        throw std::runtime_error("queue-coordinator-identity-changed");
    identityConfirmed = selected->coordinator == room.name;
    return *selected;
}
void QueueCoordinator::fence() {
    if (reuseIdentity && identityConfirmed) return;
    const auto selected = currentRoom();
    if (selected.coordinator != room.name)
        throw std::runtime_error("room-group-member coordinator=" + selected.coordinator);
}
SoapResult QueueCoordinator::transport(const std::string &action, const SoapArguments &args) {
    // Queries do not mutate; all queue/transport writes recheck the lease.
    if (action.compare(0, 3, "Get"))
        fence();
    return raw("AVTransport", action, args);
}
SoapResult QueueCoordinator::releaseTransport(const std::string &action, const SoapArguments &args) {
    // Restore the room's play mode under the same source fence as crossfade.
    if (action != "SetPlayMode" && action != "GetTransportSettings" &&
        action != "Stop" && action != "RemoveTrackRangeFromQueue" && action != "SetCrossfadeMode" && action != "GetCrossfadeMode")
        throw std::logic_error("queue-invalid-release-action");
    if (action.compare(0, 3, "Get")) {
        invalidateIdentity();
        fence();
        const auto uri = raw("AVTransport", "GetMediaInfo", {{"InstanceID", "0"}}).response.value("CurrentURI");
        if (uri != "x-rincon-queue:" + room.uuid + "#0")
            throw CleanupSourceChanged("crossfade restore skipped: transport owned by " + bridge::transportSourceClass(uri));
    }
    return raw("AVTransport", action, args);
}
QueueSnapshot QueueCoordinator::browse() {
    return read([&] { return browseOnce(); });
}
QueueSnapshot QueueCoordinator::browseOnce() {
    QueueSnapshot snapshot;
    uint32_t total = 0;
    do {
        auto result = raw("Queue", "Browse",
                          {{"QueueID", "0"},
                           {"StartingIndex", std::to_string(snapshot.uris.size())},
                           {"RequestedCount", "128"}});
        auto count = number(result.response.value("NumberReturned"));
        auto nextTotal = number(result.response.value("TotalMatches"));
        auto update = number(result.response.value("UpdateID"));
        if (nextTotal > 60000 ||
            (!snapshot.uris.empty() && (snapshot.update != update || total != nextTotal)))
            throw std::runtime_error("queue-browse-revision-changed");
        total = nextTotal;
        snapshot.update = update;
        auto root = didl(result);
        size_t before = snapshot.uris.size();
        for (const auto &item : root.children) {
            if (local(item) != "item" || !item.child("res"))
                throw std::runtime_error("queue-invalid-entry");
            snapshot.uris.push_back(item.value("res"));
        }
        if (snapshot.uris.size() - before != count || snapshot.uris.size() > total ||
            (!count && before < total))
            throw std::runtime_error("queue-incomplete-browse");
    } while (snapshot.uris.size() < total);
    return snapshot;
}
std::vector<SavedQueue> QueueCoordinator::playlists() {
    return read([&] { return playlistsOnce(); });
}
std::vector<SavedQueue> QueueCoordinator::playlistsOnce() {
    std::vector<SavedQueue> saved;
    std::set<std::string> ids;
    uint32_t total = 0, revision = 0;
    do {
        auto result = raw("ContentDirectory", "Browse",
                          {{"ObjectID", "SQ:"},
                           {"BrowseFlag", "BrowseDirectChildren"},
                           {"Filter", "*"},
                           {"StartingIndex", std::to_string(saved.size())},
                           {"RequestedCount", "128"},
                           {"SortCriteria", ""}});
        auto count = number(result.response.value("NumberReturned"));
        auto update = number(result.response.value("UpdateID"));
        auto nextTotal = number(result.response.value("TotalMatches"));
        if (nextTotal > 60000 || (!saved.empty() && (revision != update || nextTotal != total)))
            throw std::runtime_error("queue-playlist-revision-changed");
        total = nextTotal;
        revision = update;
        auto root = didl(result);
        size_t before = saved.size();
        for (const auto &item : root.children) {
            auto id = item.attribute("id");
            auto title = item.value("title");
            if (id.empty() || !ids.insert(id).second)
                throw std::runtime_error("queue-playlist-identity-missing-or-duplicate");
            saved.push_back({id, title, creation(item)});
        }
        if (saved.size() - before != count || saved.size() > total || (!count && before < total))
            throw std::runtime_error("queue-incomplete-playlist-browse");
    } while (saved.size() < total);
    return saved;
}
void QueueCoordinator::prunePlaylists(std::function<bool()> atRest) {
    cleanupActive = std::move(atRest);
    try {
        const auto prefix = "Before YeneY (" + room.name + ") ";
        std::string latest;
        std::vector<std::pair<SavedQueue, std::string>> candidates;
        for (const auto &playlist : playlists()) {
            auto minute = backupMinute(playlist.title, prefix);
            if (minute.empty()) continue;
            latest = std::max(latest, minute);
            candidates.emplace_back(playlist, std::move(minute));
        }
        for (const auto &[playlist, minute] : candidates) {
            if (minute == latest) continue;
            const auto browse = [&](const char *flag) {
                return raw("ContentDirectory", "Browse",
                    {{"ObjectID", playlist.id}, {"BrowseFlag", flag}, {"Filter", "*"},
                     {"StartingIndex", "0"}, {"RequestedCount", "1"}, {"SortCriteria", ""}});
            };
            const auto tracks = browse("BrowseDirectChildren");
            const auto count = number(tracks.response.value("TotalMatches"));
            const auto update = number(tracks.response.value("UpdateID"));
            // Read the title as close to the write as possible. The speaker
            // fences track changes by UpdateID and has no title fence.
            const auto metadata = didl(browse("BrowseMetadata"));
            if (metadata.children.size() != 1 || metadata.children.front().attribute("id") != playlist.id)
                throw std::runtime_error("queue-invalid-playlist-metadata");
            const auto leave = [&](const std::string &reason) {
                if (log) log("queue backup kept id=" + diagnostic(playlist.id) + " reason=" + reason);
            };
            if (metadata.children.front().value("title") != playlist.title) {
                leave("renamed");
                continue;
            }
            if (count && update) {
                leave("tracks-changed");
                continue;
            }
            if (count) {
                std::string indices = "0";
                for (uint32_t i = 1; i < count; ++i)
                    indices += "," + std::to_string(i);
                try {
                    raw("AVTransport", "ReorderTracksInSavedQueue",
                        {{"InstanceID", "0"}, {"ObjectID", playlist.id}, {"UpdateID", "0"},
                         {"TrackList", indices}, {"NewPositionList", std::string(count-1, ',')}});
                } catch (const SoapFailure &e) {
                    if (e.code != "1028") throw;
                    leave("tracks-changed-during-cleanup");
                    continue;
                }
            }
            raw("ContentDirectory", "DestroyObject", {{"ObjectID", playlist.id}});
        }
    } catch (const CleanupDeferred &) {
        // A start or move took priority. Re-read playlists at the next rest.
    } catch (const std::exception &e) {
        if (log) log("queue backup cleanup deferred: " + std::string(e.what()));
    }
    cleanupActive = {};
}
} // namespace upnp
