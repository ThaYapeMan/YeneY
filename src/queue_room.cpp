#include "bridge_version.h"
extern "C" void yeney_stream_track_changed() __attribute__((weak));
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_room_internal.h"
#include "queue_native_decoder.h"
#include "queue_uri_log.h"
#include "queue_rows.h"
namespace bridge {
namespace queue_room_detail {
std::atomic_bool roomStop{false};
static volatile std::sig_atomic_t roomStopDescriptor = -1;
void stopRoom(int) {
    roomStop = true;
    yeney::Player::notify(roomStopDescriptor);
}
void logQueue(const std::string &s) {
    std::printf("yeney: %s%s\n", s.compare(0, 6, "queue ") == 0 ? "" : "queue ", queueUriLog(s).c_str());
}
unsigned pollSetting() {
    if (const char *text = std::getenv("YENEY_QUEUE_POLL_MS")) {
        char *end = nullptr;
        long n = std::strtol(text, &end, 10);
        if (*text && end && !*end && n >= 100 && n <= 2000)
            return unsigned(n);
        logQueue("invalid YENEY_QUEUE_POLL_MS; using 500");
    }
    return 500;
}
} // namespace queue_room_detail
QueueRoom::Impl::Impl(upnp::Speaker r, std::shared_ptr<upnp::StreamServer> http,
                      std::shared_ptr<upnp::OwnSpeakerControl> s, std::string h, std::string m,
                      const uint8_t *rawMac, std::function<std::string()> url, queue_audio::Format format)
    : room(std::move(r)), host(std::move(h)), mac(std::move(m)), session(streamSessionToken()),
      streamUrl(std::move(url)), speaker(std::move(s)),
      queue(room.name, [format] {
          auto config = queue_audio::Config::environment();
          config.packRows = format == queue_audio::Format::FlacPacked;
          return config;
      }(), 60), paths(queue, rawMac), exactPosition(mac, logQueue), window(queueRows(room.name)),
      route(room.name, session, format), coordinator(room, logQueue),
      actions([this](const auto &name, const auto &args) {
          return coordinator.read([&] {
          // The acquisition topology is reused, but GENA can revoke it before
          // any write, including a write in the middle of a mirror batch.
          if (name.compare(0, 3, "Get") && speaker->speaker().coordinator != room.name) {
              coordinator.invalidateIdentity();
              throw std::runtime_error("room-group-member");
          }
          if (name == "Stop" && !sourceAway) {
              const auto uri = coordinator.transport("GetMediaInfo", {{"InstanceID", "0"}}).response.value("CurrentURI");
              if (uri != "x-rincon-queue:" + room.uuid + "#0") {
                  sourceAway = true;
                  takeoverSource = transportSourceClass(uri);
              }
          }
          if (started) {
              const auto source = speakerChanges->foreignTransport("x-rincon-queue:" + room.uuid + "#0");
              if (!source.empty()) {
                  sourceAway = true;
                  takeoverSource = source;
                  if (!releasing && name.compare(0, 3, "Get"))
                      throw std::runtime_error("transport no longer ours");
              }
          }
          if (sourceAway && (name == "Stop" || name == "Play" || name == "Pause" || name == "Seek")) {
              logQueue(name + " skipped: confirmed transport source is not the room queue");
              upnp::SoapResult result;
              result.ok = true;
              return result;
          }
          if (name == "Play" || name == "Pause" || name == "Stop" || name == "Seek" ||
              name == "SetAVTransportURI")
              ownUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
          // Reuse the pre-write position and source from echo registration.
          const bool transport = name == "Play" || name == "Pause" || name == "Seek" || name == "SetAVTransportURI";
          const bool edit = name == "AddURIToQueue" || name == "AddMultipleURIsToQueue" || name == "RemoveTrackRangeFromQueue";
          Transport before;
          if (edit || name == "Play" || name == "SetAVTransportURI")
              before = readTransport(false);
          else if (transport)
              before = selectionPosition();
          if (edit || name == "SetAVTransportURI" || name == "Play") {
              const auto argument = [&args](const std::string &key) {
                  const auto found = std::find_if(args.begin(), args.end(), [&](const auto &a) { return a.first == key; });
                  if (found == args.end()) throw std::logic_error("queue edit argument missing");
                  return found->second;
              };
              auto ordinal = unsigned(std::stoul(before.track));
              auto count = unsigned(std::stoul(before.count));
              auto uri = before.uri;
              if (name == "AddURIToQueue" || name == "AddMultipleURIsToQueue") {
                  const auto first = unsigned(std::stoul(argument("DesiredFirstTrackNumberEnqueued")));
                  const auto added = name == "AddURIToQueue" ? 1u : unsigned(std::stoul(argument("NumberOfURIs")));
                  if (first && first <= ordinal) ordinal += added;
                  count += added;
              } else if (name == "RemoveTrackRangeFromQueue") {
                  const auto first = unsigned(std::stoul(argument("StartingIndex")));
                  const auto removed = unsigned(std::stoul(argument("NumberOfTracks")));
                  if (ordinal >= first && ordinal < first + removed) { ordinal = 0; uri.clear(); }
                  else if (ordinal >= first + removed) ordinal -= removed;
                  count -= removed;
              }
              if (name == "SetAVTransportURI" && !count) { ordinal = 0; uri.clear(); }
              speakerChanges->expectEdit(uri, ordinal, count,
                  name == "SetAVTransportURI" ? argument("CurrentURI") : before.source);
          }
          if (name == "Seek") {
              std::string unit, target;
              for (const auto &arg : args) { if (arg.first == "Unit") unit = arg.second; if (arg.first == "Target") target = arg.second; }
              if (unit == "TRACK_NR") {
                  const auto ordinal = unsigned(std::stoul(target));
                  const auto &items = rowOwner.layout();
                  if (ordinal && ordinal <= items.size()) {
                      const auto &entry = items[ordinal - 1];
                      const auto owner = entry.owner ? entry.owner : entry.stream;
                      std::lock_guard<std::mutex> lock(sourceMutex);
                      const auto token = rowOwner.sourceToken(owner);
                      const auto index = rowOwner.sourceIndex(owner);
                      if (token && index)
                          speakerChanges->expectTrack(*index, *token, entry.uri,
                              ordinal, unsigned(items.size()), "x-rincon-queue:" + room.uuid + "#0", !started);
                  }
              }
          }
          shadow.action(name, args);
          auto result =
              releasing ? coordinator.releaseTransport(name, args) :
              transport ? confirmTransport(name, args, before) : coordinator.transport(name, args);
          if (result.ok && edit) ++queueEdits;
          if (name == "Seek" && result.ok) {
              speakerChanges->selected();
              // A completed renderer seek invalidates the cached identity read
              // from before the write. Read the owned URI before navigation.
              rendererObservationAfter = positionMonotonic();
              cachedPosition.clear();
              nextIdentityPoll = {};
          }
          if (name == "SetAVTransportURI" && result.ok) {
              sourceAway = false;
              speakerChanges->transportSelected("x-rincon-queue:" + room.uuid + "#0");
          }
          return result;
          });
      }),
      ownership(ownershipIO(), session) {
    coordinator.readRecovery(
        [this](const auto &error) { waitForSpeakerRead(error); },
        [this] { speakerAnswered(); },
        [this](unsigned timeout) { return speakerReadDeadline(timeout); });
    auto colon = host.find(':');
    if (colon != std::string::npos)
        host.resize(colon);
    if (positionSetting(room.name) != "upnp")
        websocketPosition = std::make_shared<WebsocketSpeakerPosition>(room.ip, false, logQueue, speakerActivity());
    if (websocketPosition) positionSources.add(websocketPosition);
    positionSources.add(upnpPosition);
    route.registerWith(*http, room.ip, speakerActivity());
    relayEvents(true);
    paths.describeSource = [this](uint64_t id) {
        const auto source = rowOwner.sourceForStart();
        exactPosition.source(source->request, id);
        const auto &track = source->track;
        std::lock_guard<std::mutex> lock(sourceMutex);
        rowOwner.recordSource(id, source);
        // Paired producers bypass append's new-row path. Publish their known
        // relay classification before decoding, including FIR lookahead.
        if (!remotePlaybackSource(track.id, track.remote, track.url))
            remote[id] = false;
        queue.sourceIdentity(id, source->token, track.url, track.startOffsetMs, source->gain, track.id); // Bind native restarts by LMS id.
        if (remotePlaybackSource(track.id, track.remote, track.url) && track.finiteRemote())
            queue.estimate(id, track.duration, track.startOffsetMs);
    };
    paths.describeConnected = [this](uint64_t id, uint32_t reading) {
        exactPosition.streamConnected(id, reading);
    };
    logQueue(std::string(backup.source) == "invalid"
        ? "WARNING invalid YENEY_QUEUE_BACKUP; using 1 source=invalid"
        : "YENEY_QUEUE_BACKUP=" + std::to_string(backup.enabled) + " source=" + backup.source);
    logQueue(std::string(convertedJoin.invalid ? "WARNING invalid value; using " : "") +
             "YENEY_CONVERTED_JOIN=" + convertedJoin.name() + " source=" + convertedJoin.source);
    logQueue("settings poll_ms=" + std::to_string(pollMs));
    queue.useSpeakerClock();
    queue.windowRetention(queue_audio::QueueWindow::historyCount, queue_audio::QueueWindow::upcomingCount, true);
    setRoomStatus(&status);
    publish();
    queue.onQueueCommand([this](char c, uint32_t) {
        if (c == 'q' && finitePause) {
            std::lock_guard<std::mutex> lock(mutex);
            commands.push_back({'H', queue.latestOccurrence() + 1});
            changed.notify_all();
            return true;
        }
        if (milliseconds() < resumeEchoUntil && (c == 'q' || (c == 's' && resumeFlush))) {
            std::lock_guard<std::mutex> lock(mutex);
            if (c == 'q') {
                resumeFlush = true;
                commands.push_back({'F', queue.latestOccurrence() + 1});
            } else {
                resumeEchoUntil = 0;
                resumeFlush = false;
                commands.push_back({'C', queue.latestOccurrence() + 1});
            }
            changed.notify_all();
            return true; // Keep immutable audio until the paired start is verified.
        }
        if (c == 'q' || c == 's' || c == 'p' || c == 'u' || c == 'f') {
            if (c == 'q') queue.retainInterruptedOnNextFlush();
            std::lock_guard<std::mutex> lock(mutex);
            commands.push_back({c, queue.latestOccurrence() + 1});
            changed.notify_all();
        }
        // q must perform the normal core producer reset and STMf. p/u
        // acknowledge only the speaker-confirmed pause/resume state.
        return c == 'p' || c == 'u';
    });
    worker = std::thread([this] { run(); });
}
QueueRoom::Impl::~Impl() { shutdown(); }
int64_t QueueRoom::Impl::milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void QueueRoom::Impl::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (closing)
            return;
        closing = true;
        if (backupRest.load() & 1) ++backupRest;
    }
    changed.notify_all();
    worker.join();
    if (backupCleanup.valid()) backupCleanup.wait();
    speaker->queueEvents({});
    setRoomStatus(nullptr);
}

QueueRoom::QueueRoom(upnp::Speaker room, std::shared_ptr<upnp::StreamServer> http,
                     std::shared_ptr<upnp::OwnSpeakerControl> speaker, PlaybackSelection, std::string host,
                     std::string mac, const uint8_t *rawMac, std::function<std::string()> url, queue_audio::Format format)
    : impl(new Impl(std::move(room), std::move(http), std::move(speaker), std::move(host), std::move(mac),
                    rawMac, std::move(url), format)) {}
QueueRoom::~QueueRoom() = default;
yeney::Sink &QueueRoom::sink() { return impl->paths; }
void QueueRoom::shutdown() { impl->shutdown(); }
void QueueRoom::command(const yeney::Command &c) { impl->received(c); }
void QueueRoom::shadowStream(char command) noexcept { impl->shadow.streamWrites.put(command); }
void QueueRoom::refusePlayback(bool member) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->commands.push_back({member ? 'M' : 'R', 0});
    impl->changed.notify_all();
}
bool QueueRoom::queueActive() const { return impl->paths.isRelay(); }
bool QueueRoom::joinConvertedTracks() const { return impl->convertedJoin.exact; }
int QueueRoom::streamMetadataIndex() const { return impl->metadataIndex; }
bool QueueRoom::deferStart() {
    // The room can finish selection between observeCommand and this callback.
    // In that case takeQueueStart still owns the start. Starting it here too
    // would flush the retained file during a rapid second seek.
    return impl->selectionDeferred || impl->paths.startReady();
}
std::unique_ptr<yeney::Decoder> QueueRoom::decoder(const yeney::DecoderConfig &config) {
    queue_audio::PlaylistEntry source;
    std::string host;
    const auto occurrence = impl->queue.latestOccurrence();
    {
        std::lock_guard<std::mutex> lock(impl->sourceMutex);
        const auto found = impl->rowOwner.sourceTrack(occurrence);
        if (found) source = *found;
        host = impl->nativeHost.empty() ? impl->host : impl->nativeHost;
    }
    const auto extension = source.url.substr(source.url.find_last_of('.') + 1);
    const bool native = (config.codec == 'f' && extension == "flac") ||
                        (config.codec == 'l' && (extension == "m4a" || extension == "alac")) ||
                        (config.codec == 'p' && (extension == "wav" || extension == "aiff" || extension == "aif")) ||
                        (config.codec == 'm' && extension == "mp3");
    if (impl->paths.isRelay() && native && !config.transcoded && !source.startOffsetMs &&
        !remotePlaybackSource(source.id, source.remote, source.url) &&
        !source.id.empty() && source.id.find_first_not_of("0123456789") == std::string::npos) {
        logQueue("native input occurrence=" + std::to_string(occurrence) +
                       " track_id=" + source.id + " binding=immutable");
        impl->nativeInputOccurrence = occurrence;
        return nativeQueueDecoder(config, host, source.id, source.startOffsetMs,
            [occurrence](const auto &line) {
                logQueue("native input occurrence=" + std::to_string(occurrence) + " " + line);
            }, 9000, [this, occurrence] {
                if (impl->route.flacEnabled())
                    impl->queue.nativeDepth16(occurrence);
            }, [this, occurrence, host, track = source.id, joined = bool(config.conversion)](yeney::Bytes header) {
                auto input = std::make_shared<queue_audio::SecondSource>();
                input->host = host;
                input->track = track;
                input->joined = joined;
                input->header = std::move(header);
                impl->queue.nativeFlac(occurrence, std::move(input));
            });
    }
    impl->nativeInputOccurrence = 0;
    // LMS prepends the original MP3 length frame on local queue seeks.
    // Tell the decoder this is a suffix even though it sees that header.
    if (impl->paths.isRelay() && config.codec == 'm' && native && !config.transcoded &&
        source.startOffsetMs && !remotePlaybackSource(source.id, source.remote, source.url)) {
        auto restart = config;
        restart.mp3FromStart = [] { return false; };
        return yeney::makeDecoder(restart);
    }
    return yeney::makeDecoder(config);
}
void QueueRoom::sourcePeer(const std::string &peer) {
    std::lock_guard<std::mutex> lock(impl->sourceMutex);
    impl->nativeHost = peer;
    impl->exactPosition.connected(peer);
    impl->yeneyLink.connected(peer);
}
std::optional<yeney::FlacSourceInfo> QueueRoom::flacSourceInfo(uint64_t id,
                                                               std::optional<yeney::FlacSourceInfo> info) {
    return impl->sourceInfo(id, info);
}
bool QueueRoom::remoteSource(uint64_t id) const {
    std::lock_guard<std::mutex> lock(impl->sourceMutex);
    auto it = impl->remote.find(id);
    return it == impl->remote.end() || it->second;
}
void QueueRoom::statusPlayer(yeney::Player *player) { impl->statusPlayer.store(player); }
int runQueueCoreClient(const char *server, const uint8_t *mac, const char *name, const LmsIdentity &identity, QueueRoom &room) {
    std::signal(SIGINT, stopRoom);
    std::signal(SIGTERM, stopRoom);
    LmsIcon icon(mac, [](const auto &line) { std::printf("%s\n", line.c_str()); });
    // Keep the status target alive until the room worker has joined, even on failure.
    std::unique_ptr<yeney::Player> player;
    int result = 0;
    try {
        yeney::Config config;
        config.modelName = identity.modelName;
        config.firmware = identity.firmware;
        std::string host = server ? server : "";
        auto colon = host.find(':');
        if (colon != std::string::npos) {
            config.port = std::stoul(host.substr(colon + 1));
            host.resize(colon);
        }
        config.server = host;
        config.name = name;
        config.connectionReady = [&icon, &room](const auto &peer) {
            room.sourcePeer(peer);
            icon.connected(peer);
        };
        std::copy(mac, mac + 6, config.mac.begin());
        config.startOnSubmit = true;
        config.joinConvertedTracks = room.joinConvertedTracks();
        config.observeCommand = [&room](const auto &c) { room.command(c); };
        config.deferQueueStart = [&room] { return room.deferStart(); };
        config.decoderFactory = [&room](const auto &c) { return room.decoder(c); };
        config.queueNextDelayMs = queueNextDelayMs();
        config.flacSourceInfo = [&room](uint64_t id, auto info) { return room.flacSourceInfo(id, info); };
        config.queueHostFailures = true;
        // The bridge supplies elapsed relative to the selected seek offset.
        // A precise source must retain time before the first observation.
        config.queueRelativeClock = false;
        config.queueRemoteSource = [&room](uint64_t id) { return room.remoteSource(id); };
        config.log = [](const auto &line) { std::printf("core: %s\n", line.c_str()); if ((line.rfind("STMs ", 0) == 0 || line.rfind("STMt ", 0) == 0) && yeney_stream_track_changed) yeney_stream_track_changed(); };
        player = std::make_unique<yeney::Player>(config, room.sink());
        room.statusPlayer(player.get());
        roomStopDescriptor = player->armStopNotification();
        player->run(roomStop);
    } catch (const std::exception &error) {
        std::printf("core: fatal: %s\n", error.what());
        result = 1;
    }
    roomStopDescriptor = -1;
    room.shutdown();
    room.statusPlayer(nullptr);
    icon.shutdown();
    return result;
}
} // namespace bridge
