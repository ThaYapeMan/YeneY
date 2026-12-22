#pragma once
#include "speaker_control.h"
#include "soap.h"
#include "gena.h"
#include "subscriptions.h"
#include "monitor.h"
#include "targets.h"
#include <condition_variable>
#include <memory>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <atomic>
namespace upnp {
struct StreamActivity { bool streaming = false, requestOpen = false, timingAllowed = false; };
class OwnSpeakerControl : public SpeakerControl {
public:
    explicit OwnSpeakerControl(std::function<unsigned()> streamPort, unsigned speakerPort = 1400,
                               std::function<StreamActivity()> activity = {},
                               std::function<void()> eventCallback = {},
                               std::shared_ptr<HttpServer> server = {});
    ~OwnSpeakerControl() override;
    void shutdownEvents();
    static void timingActivityChanged();
    // Returning false acknowledges an ignored self-edit before shared state.
    void queueEvents(GenaHandler, bool ownsPosition = true);
    void enableGroupVolume() { groupVolume = true; }
    uint64_t volumeRevision() const { return volumeEvents.load(); }
    std::chrono::steady_clock::time_point lastRoomAnswer() const {
        return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(roomAnswerAt.load()));
    }
    SoapResult volumeAction(const std::string& action, const SoapArguments& args, bool group) {
        const auto current = speaker();
        const bool currentGroup = current.coordinator == current.name && current.members.size() > 1;
        if (group != currentGroup) return {};
        return call(action, args, current.ip, group ? "GroupRenderingControl" : "RenderingControl");
    }
    bool discover(const std::string&, const std::string& = {}) override;
    std::vector<std::string> discoverRooms(const std::string& = {}) override;
    std::vector<Speaker> discoverRoomDetails(const std::string& = {}) override;
    Speaker speaker() const override;
    bool refreshTopology();
    uint64_t transportRevision() const { return state.snapshot().revision; }
    void observeTransportPoll(uint64_t revision, const XmlNode &response);
    bool playStream(const std::string&, const std::string&, const std::string& = {},
                    const std::string& artist = {}, const std::string& album = {}) override;
    bool play() override;
    bool pause() override;
    bool stop() override;
    TransportInfo transportInfo() override;
    bool readTransportInfo(TransportInfo&) override;
    uint8_t displayVolume() override;
    static unsigned actionTimeoutMs(const std::string& action);
    bool positionInfo(uint32_t&, std::string* = nullptr) override;
    bool currentUri(std::string&) override;
    std::string controllerUri() override;
    void poll() override;
    unsigned pollIntervalMs() const override { return timing::pollMs; }
private:
    using Clock = std::chrono::steady_clock;
    std::function<unsigned()> streamPort;
    unsigned speakerPort;
    std::function<StreamActivity()> streamActivity;
    SpeakerStateStore state;
    std::mutex runtimeMutex;
    std::string localAddress, room, sentTitle, sentUri, sentUrl;
    Clock::time_point positionAt{};
    bool positionReading = false, freshStreamPosition = false, pauseTimeoutLogged = false;
    MonitorPolicy monitor;
    std::string monitorLog;
    std::function<void()> eventCallback;
    std::atomic<bool> groupVolume{false};
    std::atomic<uint64_t> volumeEvents{0};
    std::atomic<Clock::duration::rep> roomAnswerAt{0};
    void roomAnswered(const std::string& address);
    GenaHandler queueObserver;
    bool queueOwnsPosition = true;
    std::mutex queueObserverMutex;
    std::shared_ptr<HttpServer> eventServer;
    std::unique_ptr<Subscriptions> subscriptions;
    std::atomic<bool> timingStop{false};
    std::thread timingThread;
    void timingLoop();
    void startEvents();
    bool receiveEvent(const GenaEvent&);
    void apply(StateUpdate);
    SoapResult call(const std::string& action, const SoapArguments& args,
                    const std::string& host = {}, const std::string& service = "AVTransport");
    bool topology(const std::string& host, bool initial);
};
}
