#include "timing_probe_runtime.h"
#include "upnp/own_speaker_control.h"
#include <atomic>
#include <cassert>
#include <thread>
static int transitions(unsigned port, const std::string &last) {
    auto &diagnostic = timing_probe::diagnostics();
    std::atomic<bool> allowed{false};
    upnp::OwnSpeakerControl control([] { return 1450; }, port, [&] {
        return upnp::StreamActivity{true, true, allowed.load()};
    });
    const auto setAllowed = [&](bool value) {
        allowed.store(value);
        control.timingActivityChanged();
    };
    const auto uri = [](unsigned stream) {
        return "http://127.0.0.1:1450/yeney.flac?session=abcdef&stream=" + std::to_string(stream);
    };
    const auto transport = [&] {
        upnp::TransportInfo info;
        assert(control.readTransportInfo(info));
    };
    const auto media = [&] {
        std::string current;
        assert(control.currentUri(current));
    };
    if (last == "idle") {
        puts("WORKER");
        assert(getchar() == 'd');
    }
    assert(control.discover("Study", "127.0.0.1"));
    if (last != "idle") {
        assert(control.playStream(uri(7), "Test"));
        if (last == "uri") media();
        if (last == "coordinator") assert(control.refreshTopology());
        diagnostic.anchor(7, 0);
        diagnostic.handed(7, 0, 44100);
        if (timing_probe::publishEnabled()) {
            assert(diagnostic.configure("rest02-" + std::to_string(getpid())));
            diagnostic.mapFrames(7, 44100, 1, 0, 0, 44100);
        }
        if (last != "activity") setAllowed(true);
    }
    puts("READY");
    for (int command; (command = getchar()) != EOF && command != 'x';) {
        printf("CHANGE %c %.9f\n", command, timing_probe::clockSeconds());
        switch (command) {
        case 'g':
            if (last == "playing") transport();
            if (last == "uri") media();
            if (last == "coordinator") assert(control.refreshTopology());
            if (last == "activity") setAllowed(true);
            break;
        case 'p':
        case 's':
        case 'r':
            transport();
            break;
        case 'c':
            assert(control.refreshTopology());
            break;
        case 'n':
            diagnostic.reset("stream-reset", true);
            diagnostic.anchor(8, 0);
            diagnostic.handed(8, 0, 44100);
            assert(control.playStream(uri(8), "Test"));
            break;
        default:
            assert(false);
        }
        printf("APPLIED %c\n", command);
    }
    const auto start = timing_probe::clockSeconds();
    control.shutdownEvents();
    printf("JOIN %.9f\n", timing_probe::clockSeconds() - start);
    return 0;
}
int main(int argc, char **argv) {
    assert(argc == 3 || argc == 4);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc == 4) return transitions(std::stoul(argv[1]), argv[3]);
    const std::string mode = argv[2];
    std::atomic<bool> allowed(mode != "relinquished" && mode != "foreign");
    auto &d = timing_probe::diagnostics();
    d.anchor(7, 0);
    d.handed(7, 0, 44100);
    upnp::OwnSpeakerControl control([] { return 1450; }, std::stoul(argv[1]),
                                    [&] { return upnp::StreamActivity{true, true, allowed.load()}; });
    assert(control.discover("Study", "127.0.0.1"));
    uint32_t initial = 0, cached = 0;
    const bool initialKnown = control.positionInfo(initial);
    const std::string uri = "http://127.0.0.1:1450/yeney.flac?session=abcdef&stream=" +
                            std::string(mode == "mismatch" ? "8" : "7");
    assert(control.playStream(uri, "Test") == (mode != "member"));
    if (mode == "foreign") {
        std::string uri;
        assert(control.currentUri(uri));
        allowed.store(true);
        control.timingActivityChanged();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    assert(control.positionInfo(cached) == initialKnown && (!initialKnown || initial == cached));
    if (mode == "active" || mode == "errors")
        std::this_thread::sleep_for(std::chrono::milliseconds(10200));
    upnp::TransportInfo info;
    assert(control.readTransportInfo(info)); // mock now pauses; worker must stop.
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    control.shutdownEvents();
    puts("PASS: probe cannot mutate the leased position cache; orderly worker shutdown");
}
