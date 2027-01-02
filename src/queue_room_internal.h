// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "core_queue_sink.h"
#include "speaker_websocket.h"
#include "position_failure_log.h"
#include "position_settings.h"
#include "lms_icon.h"
#include "queue_path_sink.h"
#include "queue_playlist.h"
#include "queue_start_pause.h"
#include "queue_exact_position.h"
#include "queue_yeney_link.h"
#include "queue_protocol.h"
#include "room_navigation_shadow.h"
#include "queue_room.h"
#include "queue_lms_commands.h"
#include "queue_route.h"
#include "queue_row_owner.h"
#include "queue_source.h"
#include "queue_speaker_changes.h"
#include "queue_window_edits.h"
#include "transport_source.h"
#include "stream_metrics.h"
#include "stream_session.h"
#include "upnp/queue_coordinator.h"
#include "upnp/queue_metadata.h"
#include <condition_variable>
#include <csignal>
#include <ctime>
#include <deque>
#include <future>
#include <set>
#include <thread>
extern "C" void yeney_queue_stream_handoff();
namespace bridge {
namespace queue_room_detail {
extern std::atomic_bool roomStop;
void stopRoom(int);
void logQueue(const std::string &);
unsigned pollSetting();
} // namespace queue_room_detail
using namespace queue_room_detail;
struct TrackFault : std::runtime_error { using std::runtime_error::runtime_error; };
struct SpeakerUnreachable {};
struct QueueRoomClosing {};
struct QueueRoom::Impl {
    std::atomic<yeney::Player *> statusPlayer{nullptr};
    void requestStatus() { if (auto player = statusPlayer.load()) player->requestStatus(); }
    upnp::Speaker room;
    std::string host, mac, session, nativeHost;
    std::atomic<uint64_t> nativeInputOccurrence{0};
    std::chrono::steady_clock::time_point cancelledHeaderUntil{};
    std::function<std::string()> streamUrl;
    std::shared_ptr<upnp::OwnSpeakerControl> speaker;
    queue_audio::CoreQueueSink queue;
    QueuePathSink paths;
    QueueExactPosition exactPosition;
    QueueYeneYLink yeneyLink{mac, logQueue};
    std::atomic_bool selectionDeferred{false};
    std::atomic<int> metadataIndex{-1};
    int selectedIndex = -1;
    bool selecting = false, selectionKnown = false, selectedLocal = true, stoppedPlay = true;
    bool selectedNewPlay = true;
    yeney::Command selectedCommand{'s', 0, false}, requestedCommand{'s', 0, false};
    queue_audio::QueueRowOwner rowOwner;
    uint64_t selectedRequest = 0;
    uint64_t metadataWaitRequest = 0;
    std::chrono::steady_clock::time_point metadataWaitUntil{};
    queue_audio::PlaylistEntry selectedTrack;
    int selectedSourceIndex = -1;
    uint64_t selectedToken = 0;
    queue_audio::QueueWindow window;
    queue_audio::QueueWindow::Policy publishedWindowPolicy;
    bool windowDirty = false;
    bool batchUnavailable = false;
    bool refreshUpcoming = false;
    std::chrono::steady_clock::time_point nextWindowPoll{};
    std::map<std::string, yeney::FlacSourceInfo> flacCounts;
    std::chrono::steady_clock::time_point handoffAt{};
    std::string pathReason = "local-source";
    queue_audio::Route route;
    upnp::QueueCoordinator coordinator;
    using Clock = std::chrono::steady_clock;
    std::shared_ptr<std::atomic<Clock::duration::rep>> lastSpeakerLife =
        std::make_shared<std::atomic<Clock::duration::rep>>(0);
    auto speakerActivity() const {
        return [stamp = lastSpeakerLife] {
            const auto now = Clock::now().time_since_epoch().count();
            auto previous = stamp->load();
            while (previous < now && !stamp->compare_exchange_weak(previous, now)) {}
        };
    }
    Clock::time_point readStarted{}, firstUnanswered{};
    unsigned unansweredReads = 0;
    bool recoveredSpeakerPosition = false;
    std::chrono::milliseconds speakerSilence() const;
    unsigned speakerReadDeadline(unsigned timeout);
    void waitForSpeakerRead(const upnp::QueueReadUnanswered &);
    void speakerAnswered();
    upnp::QueueActions actions;
    std::set<std::string> owned;
    const ConvertedJoinSetting convertedJoin = convertedJoinSetting(room.name);
    const QueueBackupSetting backup = queueBackupSetting(room.name);
    std::future<void> backupCleanup;
    // Odd identifies an observed rest. Leaving it invalidates every pending
    // cleanup request from that rest even if another rest begins immediately.
    std::atomic<uint64_t> backupRest{0};
    uint64_t cleanedRest = 0;
    void updateBackupRest();
    upnp::QueueOwnership ownership;
    // The policy describes the complete owned queue, including deferred rows.
    std::string repeatMode = "NORMAL", repeatExclusion;
    std::string rendererMode(const queue_audio::PlaylistSnapshot &, bool partial = false);
    bool repeatClock(size_t row, uint64_t positionMs);
    uint64_t cancelledRepeat = 0;
    RoomStatus status;
    std::shared_ptr<SpeakerChanges> speakerChanges = std::make_shared<SpeakerChanges>();
    std::string publishedState, publishedUri;
    using Entry = queue_audio::QueueRowOwner::Entry;
    bool lmsNavigation = false;
    bool navigationSelecting = false;
    unsigned navigationFrom = 0;
    uint64_t queueEdits = 0, navigationEdits = 0;
    std::optional<unsigned> publishedWindowIndex;
    std::chrono::steady_clock::time_point navigationDeadline{};
    using Selection = queue_audio::QueueRowOwner::Selection;
    void advanceSelections();
    void selectionPublished(unsigned index);
    uint64_t lazySerial = 0;
    void arbitrateSelection(uint64_t token, const std::string &reason);
    queue_audio::PlaylistSnapshot readPlaylist(bool confirming = false);
    bool acceptSnapshot(queue_audio::PlaylistSnapshot &snapshot, bool admittingStart = false);
    void finishSnapshotRefusal(const char *decision);
    bool snapshotRetryExpired();
    void activateLazy(uint64_t token);
    void replaceMismatchedPack(uint64_t token);
    Entry makeRow(const queue_audio::QueueWindow::Slot &slot,
                  const Entry *produced = nullptr, unsigned bits = 24, unsigned knownRate = 0);

    std::map<uint64_t, bool> remote;
    std::mutex mutex, sourceMutex;
    std::condition_variable changed;
    std::deque<std::pair<char, uint64_t>> commands;
    std::thread worker;
    bool roomStopped = false;
    std::deque<std::chrono::steady_clock::time_point> trackFaults;
    void roomFault(const std::string &reason, bool member = false);
    bool closing = false, started = false, faulted = false, releasing = false;
    uint64_t firstStream = 1, current = 0;
    std::optional<uint64_t> generationRebuildEdits;
    queue_audio::PlaylistSnapshot playlist;
    queue_audio::PlaylistReader reader;
    using PlaylistClock = std::chrono::steady_clock;
    std::deque<PlaylistClock::time_point> playlistReads;
    struct SnapshotRefusal {
        PlaylistClock::time_point deadline;
        uint64_t request;
        bool expired = false;
    };
    std::optional<SnapshotRefusal> snapshotRefusal;
    std::string state = "STOPPED", fault, transportStatus;
    std::chrono::steady_clock::time_point playAt{};
    bool waitingForPlay = false;
    bool queueSelectedForAdmission = false;
    std::string takeoverSource = "unknown";
    bool externalReleased = false, stopAcknowledged = false, sourceAway = false;
    std::atomic<int64_t> resumeEchoUntil{0};
    std::atomic_bool resumeFlush{false}, finitePause{false};
    struct PodcastFields { std::string title, artist, album; bool complete = false; };
    std::map<std::string, PodcastFields> plainRemoteTitles;
    std::chrono::steady_clock::time_point deferredStop{};
    uint64_t deferredNext = 0;
    queue_audio::PlaylistSnapshot resumeSnapshot;
    bool pausedFlushRetained = false, remoteNaturalSuccessor = false;
    static int64_t milliseconds();
    RoomNavigationShadow shadow{logQueue, milliseconds};
    std::string expectedState = "STOPPED";
    std::chrono::steady_clock::time_point ownUntil{};
    uint64_t lastElapsed = 0;
    std::chrono::steady_clock::time_point lastPositionAt{};
    // The only outgoing CLI mutation path: called solely from speaker evidence.
    void speakerCommand(const std::string &command, const std::string &reason);
    void externalStop(const std::string &reason);
    std::shared_ptr<WebsocketSpeakerPosition> websocketPosition;
    uint64_t websocketRevision = 0, websocketDiagnosticRevision = 0;
    bool itemDisagreementLogged = false;
    std::map<std::string, double> websocketExactLengths;
    UpnpSpeakerPosition upnpPosition;
    PositionSources positionSources;
    PositionFailureLog positionFailureLog;
    std::string activePositionReason;
    std::string activePositionSource, activePositionPrecision = "second", lastWebsocketItem;
    std::map<std::string, std::string> cachedPosition, cachedTransport, cachedMedia;
    Clock::time_point cachedPositionAt{}; // Age of the SOAP clock before an uncertain seek.
    bool cachedMediaUri = false;
    std::chrono::steady_clock::time_point nextIdentityPoll{};
    std::optional<SpeakerPositionSample> previousPrecisePosition;
    // Event delivery time is unknown until a timed reply replaces the event.
    bool awaitingClockReply = false;
    struct RendererSeekPosition { uint64_t targetMs; double issued; };
    std::optional<RendererSeekPosition> rendererSeekPosition;
    // Verification can finish before playback reaches a fractional seek.
    struct FractionalSeek {
        uint64_t occurrence, rendererMs;
        double landedAt = 0; // A buffering landing precedes any playback advancement.
    };
    std::optional<FractionalSeek> fractionalSeek;
    double rendererObservationAfter = 0;
    std::chrono::steady_clock::time_point nextPositionStatus{};
    unsigned pollMs = pollSetting();
    std::chrono::steady_clock::time_point nextPoll{}, fastUntil{};
    std::shared_ptr<std::atomic_bool> eventDirty = std::make_shared<std::atomic_bool>(false);
    void fastPoll();
    // Only retired rows from an interrupted Stop can authorize a later send.
    std::set<std::string> stopRows;
    Clock::time_point openStopAfter{};
    unsigned stopMisses = 0;
    void releaseSpeaker(bool stop, bool cleanup, std::set<std::string> rows);
    void confirmStop();
    bool stillPlayingOurs();
    void finishOpenStop();
    void setCrossfade(bool value);
    void restoreCrossfade(bool value);
    // Keep the command that SlimProto can omit during admission.
    RoomEvents events;
    StartPause startPause;
    void reconcileStartPause();
    void transportControl(char c);
    void applyControls(const std::deque<std::pair<char, uint64_t>> &pending);
    upnp::QueueOwnershipIO ownershipIO();
    Impl(upnp::Speaker r, std::shared_ptr<upnp::StreamServer> http,
         std::shared_ptr<upnp::OwnSpeakerControl> s, std::string h, std::string m, const uint8_t *rawMac,
         std::function<std::string()> url, queue_audio::Format);
    std::optional<yeney::FlacSourceInfo> sourceInfo(uint64_t occurrence,
                                                    std::optional<yeney::FlacSourceInfo> info);
    void relayEvents(bool enabled);
    void received(const yeney::Command &c);
    void beginSelection(uint64_t request);
    // Distinguish an audible shuffle from a superseding controller selection.
    uint64_t shuffledAt = 0;
    bool selectBoundary(uint64_t stream, const queue_audio::QueueWindow::Slot &slot);
    bool localShuffle(const queue_audio::PlaylistSnapshot &) const;
    bool shuffledAhead(const queue_audio::PlaylistSnapshot &) const;
    bool supersededProducer(const queue_audio::PlaylistSnapshot &) const;
    void selectPath();
    void handoffComplete();
    void publish();
    bool retainedRows = false;
    bool retainDeclarations();
    bool resumeRows(queue_audio::PlaylistSnapshot &snapshot);
    void release(bool stop = false, bool cleanupSpeaker = true, bool retain = false);
    void releaseWindowParent(uint64_t token, uint64_t before = UINT64_MAX);
    // Distinguish an unobserved first Play from a stopped queue.
    bool movingDuringStart() const;
    void command(char c, uint64_t next);
    void append();
    void trimHistory();
    bool discardEvicted(size_t row);
    // Resolve only the exact range change planned against a verified queue.
    upnp::QueueSnapshot ownershipQueue;
    // Compare the same renderer fields on either side of an uncertain transport write.
    enum class Outcome { Applied, Unchanged, Changed };
    struct Transport {
        std::string source, state, track, uri, time, count;
        Clock::time_point stamp;
    };
    Transport selectionPosition();
    Transport readTransport(bool includeState);
    Outcome transportOutcome(const std::string &, const upnp::SoapArguments &, const Transport &, const Transport &, Clock::time_point) const;
    static bool confirmed(const std::string &, const std::string &, unsigned, Outcome);
    upnp::SoapResult confirmTransport(const std::string &, const upnp::SoapArguments &, Transport);
    void confirmEdit(const upnp::QueueSnapshot &before, unsigned first, unsigned removed,
                     const std::vector<std::string> &added, const std::function<void()> &write);
    void enqueue(const upnp::QueueSnapshot &before, unsigned first, const std::string &uri,
                 const std::string &didl, const char *failure);
    void advancePrefix(upnp::QueueSnapshot &before, unsigned ordinal, const std::string &uri);
    struct WindowTarget;
    bool readWindowSnapshot(WindowTarget &nav, queue_audio::PlaylistSnapshot &snapshot);
    bool windowChanged(queue_audio::PlaylistSnapshot &snapshot, queue_audio::QueueWindow::Policy &previous);
    using WindowRows = std::map<uint64_t, std::vector<Entry>>;
    struct WindowPlan;
    bool collectWindowRows(WindowPlan &plan);
    void findEditAnchor(WindowTarget &nav, WindowPlan &plan);
    bool selectAudibleSlot(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot);
    void finishWindowSeek(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot);
    // A window can be reconciled repeatedly for one LMS producer.
    uint64_t loggedSeek = 0;
    void logWindowSeek(size_t index, const queue_audio::QueueRecord &producer,
                       uint64_t seekMs, const std::string &rejection);
    void seekRetainedRow(
        WindowTarget &nav,
        std::vector<Entry> &target,
        const std::optional<uint64_t> &rendererMs,
        uint64_t seekMs,
        bool rewind);
    bool tryWindowSeek(WindowTarget &nav, WindowPlan &plan, queue_audio::PlaylistSnapshot &snapshot);
    struct WindowPairing;
    void reportPairingRejection(WindowTarget &nav, WindowPairing &pairing) noexcept;
    void describeRejectedRow(WindowTarget &nav, WindowPairing &pairing, std::vector<Entry> &target);
    bool bindReplacement(
        WindowTarget &nav,
        WindowPairing &pairing,
        std::vector<Entry> &target,
        const std::shared_ptr<queue_audio::LazyItem> &lazy,
        Entry &replacement,
        bool &declarationMismatch);
    bool replaceTarget(
        WindowTarget &nav,
        WindowPairing &pairing,
        std::vector<Entry> &target,
        const std::shared_ptr<queue_audio::LazyItem> &lazy,
        bool &declarationMismatch);
    void adoptPublishedTarget(WindowTarget &nav, WindowPairing &pairing, std::vector<Entry> &target);
    bool pairTarget(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing);
    void leaveSeekSuffix(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing);
    void checkWindowAudio(WindowPlan &plan, WindowRows::iterator &found, bool &unavailable, bool &evicted);
    struct WindowAvailability;
    void refreshWindowAudio(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        const queue_audio::QueueWindow::Slot &slot,
        WindowRows::iterator &found,
        const WindowAvailability &availability);
    bool planWindowRows(WindowTarget &nav, WindowPlan &plan, WindowPairing &pairing);
    struct SpeakerMovedDuringEdit {};
    void removeWindowRows(
        const std::string &originalUri,
        upnp::QueueSnapshot &value,
        uint32_t update,
        unsigned first,
        unsigned count);
    void insertWindowRows(
        const WindowRows &entries,
        upnp::QueueSnapshot &value,
        const std::vector<uint64_t> &tokens,
        uint32_t update,
        unsigned ordinal);
    void configureWindowEdits(
        WindowPlan &plan,
        queue_audio::PlaylistSnapshot &snapshot,
        const std::string &originalUri,
        upnp::QueueSnapshot &value,
        queue_audio::WindowEdits::IO &io);
    std::vector<unsigned> shortenedRows(WindowPlan &plan);
    void replaceAnchoredSegments(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::WindowEdits::IO &io,
        std::vector<queue_audio::WindowEdits::Parent>::iterator old,
        std::vector<queue_audio::WindowEdits::Parent>::iterator target);
    void replaceEditAnchor(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::WindowEdits::IO &io);
    void applyWindowChanges(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::WindowEdits::IO &io,
        const std::vector<unsigned> &partialReplacements,
        bool &overlap);
    void rebaseWindow(WindowPlan &plan);
    bool editWindow(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::PlaylistSnapshot &snapshot,
        bool &overlap);
    void retireWindowRows(WindowTarget &nav, WindowPairing &pairing);
    void releaseAbsentRows(WindowPlan &plan, const std::set<uint64_t> &retained);
    void selectWindowTarget(WindowTarget &nav, WindowPairing &pairing);
    void logWindowMove(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::PlaylistSnapshot &snapshot,
        const queue_audio::QueueWindow::Policy &previous,
        bool &overlap);
    void finishWindowMove(
        WindowTarget &nav,
        WindowPlan &plan,
        WindowPairing &pairing,
        queue_audio::PlaylistSnapshot &snapshot,
        const queue_audio::QueueWindow::Policy &previous,
        bool &overlap);
    void publishWindow(WindowTarget &nav, WindowPairing &pairing, queue_audio::PlaylistSnapshot &snapshot);
    void reconcileWindow();
    void logWindowRejection(int index, unsigned row, uint64_t token, const Entry &producer,
                            const std::optional<queue_audio::QueueRowOwner::RejectedRow> &candidate,
                            const std::string &reason,
                            bool appOrigin, bool seek);
    // Keep the audible clock and producer bounds together across the stop decision.
    using Row = std::vector<Entry>::const_iterator;
    struct EndEvidence {
        uint64_t elapsed, realEnd, produced, played;
        bool complete, estimated, nearEnd, naturalEnd;
    };
    EndEvidence endEvidence(Row it, Row previousItem, bool finalItem, bool cancelledCurrent,
                            uint64_t reportedElapsed, const std::string &transport);
    bool reportStop(const EndEvidence &end, Row previousItem, bool finalItem, const std::string &transport);
    bool resolveObservation(Row &it, Row previousItem, const EndEvidence &end, bool cancelledCurrent,
                            const std::string &transport, const std::string &avUri, Clock::time_point now,
                            std::string &mutation);
    void observeStream();
    bool canObserveQueue();
    bool observationPending();
    struct ClockReading;
    bool selectPosition(ClockReading &clock);
    void publishPositionSource(ClockReading &clock);
    void consumeSpeakerEvents(ClockReading &clock);
    bool pollDue(ClockReading &clock);
    bool readIdentity(const ClockReading &clock);
    bool refreshIdentity(ClockReading &clock);
    struct TransportReading;
    bool identifySource(const ClockReading &clock, TransportReading &reading);
    void resolveBuffering(const ClockReading &clock, TransportReading &reading);
    bool acceptTransport(const TransportReading &reading);
    struct AudibleRows;
    void locateAudibleRow(const TransportReading &reading, AudibleRows &rows);
    bool awaitObservedRow(const TransportReading &reading, const AudibleRows &rows);
    bool inspectRow(AudibleRows &rows);
    struct SeekReading;
    bool verifySeek(const ClockReading &clock, const TransportReading &reading, SeekReading &seek);
    void followSpeakerSeek(const AudibleRows &rows, const SeekReading &seek);
    void detectSpeakerSeek(const ClockReading &clock, const TransportReading &reading, const AudibleRows &rows, const SeekReading &seek);
    struct PlaybackUpdate;
    bool choosePlayback(const ClockReading &clock, const TransportReading &reading, const AudibleRows &rows, const SeekReading &seek, const EndEvidence &end, PlaybackUpdate &update);
    void pollNearBoundary(const TransportReading &reading, const AudibleRows &rows, PlaybackUpdate &update);
    void finishBoundaryPoll(const EndEvidence &end);
    void acknowledgePlayback(const AudibleRows &rows, PlaybackUpdate &update);
    std::optional<int64_t> remotePauseTime(const AudibleRows &rows, const PlaybackUpdate &update, const std::string &mutation);
    bool reportPlayback(const ClockReading &clock, const AudibleRows &rows, const EndEvidence &end, const PlaybackUpdate &update);
    bool pausedClockMoved(const ClockReading &, const SeekReading &) const;
    void reportPausedMove();
    bool crossedSeekOrigin(const ClockReading &, const SeekReading &);
    bool firstClockReply(const ClockReading &);
    void publishPlayback(const ClockReading &clock, const SeekReading &seek, const PlaybackUpdate &update);
    bool confirmLocalPause(const ClockReading &clock, const std::string &mutation);
    bool confirmRemotePause(const std::optional<int64_t> &pauseTime);
    bool producerReady(const queue_audio::QueueRecord &record, uint64_t owner);
    bool producerCurrent(const queue_audio::QueueRecord &record, uint64_t owner);
    bool readRowLength(const queue_audio::QueueRecord &record, std::optional<uint64_t> &length);
    void bindRetainedClock(
        const queue_audio::QueueRecord &record,
        Row cached,
        const std::optional<uint64_t> &token,
        unsigned index,
        bool speakerSelection,
        std::unique_lock<std::mutex> &lock);
    bool useRetainedRow(
        const queue_audio::QueueRecord &record,
        const std::optional<uint64_t> &token,
        unsigned index,
        bool speakerSelection,
        std::unique_lock<std::mutex> &lock);
    void reportLazyBinding(
        const queue_audio::QueueRecord &record,
        Row entry,
        const std::optional<uint64_t> &token,
        unsigned index,
        bool speakerSelection);
    struct DeclaredSelection;
    bool useDeclaredRow(
        const queue_audio::QueueRecord &record,
        uint64_t owner,
        const DeclaredSelection &choice,
        const std::optional<uint64_t> &length);
    bool useExistingRow(const queue_audio::QueueRecord &record, uint64_t owner, const std::optional<uint64_t> &length);
    struct AppendPlan;
    void loadAppendTrack(const queue_audio::QueueRecord &record, AppendPlan &plan);
    void acquireAppendQueue(const queue_audio::QueueRecord &record);
    void checkAppendQueue(const queue_audio::QueueRecord &record, uint64_t owner, AppendPlan &plan);
    bool describeAppend(
        const queue_audio::QueueRecord &record,
        uint64_t owner,
        const std::optional<uint64_t> &length,
        AppendPlan &plan);
    void locateInsertion(const queue_audio::QueueRecord &record, AppendPlan &plan);
    bool appendStillCurrent(const queue_audio::QueueRecord &record, uint64_t owner, AppendPlan &plan);
    void enqueueAppend(const queue_audio::QueueRecord &record, AppendPlan &plan);
    void confirmAppend(const queue_audio::QueueRecord &record, AppendPlan &plan);
    void startAppendedQueue();
    void observe();
    void run();
    void shutdown();
    ~Impl();
};
} // namespace bridge
