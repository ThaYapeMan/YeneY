#include "test_temp.h"
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_route.h"
#include "queue_lazy_item.h"
#include "upnp/http_server.h"
#include <arpa/inet.h>
#include <cassert>
#include <future>
#include <atomic>
#include <thread>
#include <iostream>
#include <random>
#include <sys/socket.h>
#include <unistd.h>
using namespace queue_audio;
int main() {
    std::string temp = testTempRoot()+"/yeney-route-XXXXXX";
    assert(mkdtemp(temp.data()));
    {
        Config config;
        config.root = temp;
        Store store("Study", config);
        Route route("Study", "random-session", Format::Wav); // Fixed WAV protocol regression.
        upnp::HttpServer server(0);
        route.registerWith(server);
        assert(server.resource("queue").uri == "/yeney/q/");
        std::vector<yeney::Frame> pcm(44100, {0x12345600, -0x12345600});
        auto item = store.create({"occurrence-1", 44100, pcm.size(), 1});
        item->append(pcm.data(), pcm.size(), false);
        item->finish();
        auto url = route.publish("Study", 2, 3, item);
        assert(url == "/yeney/q/random-session/2/3/occurrence-1.wav");
        assert(url.find('?') == std::string::npos && url.find("/music/") != 0);
        auto get = [&](std::string target, std::string method = "GET", std::string range = "") {
            std::string bytes;
            upnp::HttpRequestIO io;
            io.send = [&](const char *p, size_t n) {
                bytes.append(p, n);
                return true;
            };
            io.peerClosed = [] { return false; };
            io.aborted = [] { return false; };
            io.disconnect = [] {};
            io.sendTimeout = [](unsigned) {};
            auto r =
                upnp::httpRequestFromHeaders(method + " " + target + " HTTP/1.1\r\nHost: localhost\r\n" +
                                                 (range.empty() ? "" : "Range: " + range + "\r\n") + "\r\n",
                                             io);
            assert(r);
            assert(route.serve(*r));
            return bytes;
        };
        unsigned deferredStarts = 0;
        auto deferredUrl = route.publishDeferred(2, "deferred-1", [&](upnp::StreamRequest &) {
            ++deferredStarts;
            return item;
        });
        assert(deferredUrl == "/yeney/q/random-session/2/1/deferred-1.wav");
        assert(get(deferredUrl, "HEAD").find("503") != std::string::npos);
        assert(get(deferredUrl, "GET", "bytes=0-43").find("503") != std::string::npos);
        assert(get(deferredUrl, "GET", "invalid").find("416") != std::string::npos);
        assert(get(deferredUrl, "GET", "bytes=999999-").find("503") != std::string::npos);
        assert(deferredStarts == 0);
        assert(get(deferredUrl) == get(url));
        assert(deferredStarts == 1);
        route.retain(deferredUrl, false);
        assert(get(deferredUrl, "GET", "bytes=0-43").find("503") != std::string::npos);
        assert(get(deferredUrl, "GET", "bytes=999999-").find("416") != std::string::npos);
        assert(deferredStarts == 1);
        assert(get(deferredUrl, "GET", "bytes=32768-") == get(url, "GET", "bytes=32768-"));
        assert(deferredStarts == 2);
        route.retain(deferredUrl, true);
        assert(get(deferredUrl, "GET", "bytes=32768-").find("404") != std::string::npos);
        std::cout << "PASS retained fixed row: valid ranges only, uncertain origin refused" << std::endl;
        auto failedDeferred = route.publishDeferred(2, "deferred-fail", [](upnp::StreamRequest &) {
            return std::shared_ptr<Item>{};
        });
        assert(get(failedDeferred).empty());
        std::cout << "PASS deferred HTTP: probes do not activate; natural headers/audio identical; failure sends no headers" << std::endl;
        auto declaration = store.create({"lazy-1", 44100, pcm.size(), 1});
        unsigned starts = 0;
        bool abandoned = false;
        auto lazyUrl = route.publish("Study", 2, 3, declaration,
            [&](upnp::StreamRequest &request) -> std::shared_ptr<Item> {
                ++starts;
                if (abandoned) return {};
                assert(!request.peerClosed());
                return item;
            });
        assert(get(lazyUrl, "HEAD").find("Content-Length: 264644") != std::string::npos);
        assert(starts == 0);
        assert(get(lazyUrl, "GET", "bytes=999999-").find("416") != std::string::npos);
        assert(starts == 0);
        auto headerProbe = get(lazyUrl, "GET", "bytes=0-43");
        assert(headerProbe.size() == headerProbe.find("\r\n\r\n") + 4 + 44);
        assert(starts == 0);
        auto lazyFull = get(lazyUrl);
        assert(starts == 1);
        abandoned = true;
        auto abandonedWire = get(lazyUrl);
        assert(abandonedWire.size() == abandonedWire.find("\r\n\r\n") + 4);
        assert(starts == 2);
        auto incompatible = store.create({"wrong-rate", 48000, pcm.size(), 1});
        auto badUrl = route.publish("Study", 2, 3, incompatible,
            [&](upnp::StreamRequest &) { return item; });
        auto badWire = get(badUrl);
        assert(badWire.size() == badWire.find("\r\n\r\n") + 4);
        auto throwingUrl = route.publish("Study", 2, 3,
            store.create({"lazy-throw",44100,pcm.size(),1}),
            [](upnp::StreamRequest &) -> std::shared_ptr<Item> {
                throw std::runtime_error("producer unavailable");
            });
        auto failedWire = get(throwingUrl);
        assert(failedWire.size() == failedWire.find("\r\n\r\n") + 4);
        bool callbackReplaced = false;
        try { route.publish("Study", 2, 3, declaration); }
        catch (const std::logic_error &) { callbackReplaced = true; }
        assert(callbackReplaced);
        // Assert the first response bytes precede even a deliberately slow
        // producer resolution. This is a header latency budget, not a claim
        // about hardware's maximum tolerable startup delay.
        bool headersSent = false;
        auto delayedUrl = route.publish("Study", 2, 3,
            store.create({"lazy-delayed",44100,pcm.size(),1}),
            [&](upnp::StreamRequest &) {
                assert(headersSent);
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                return item;
            });
        auto begin = std::chrono::steady_clock::now();
        double headerMs = -1, audioMs = -1;
        upnp::HttpRequestIO lazyIO;
        lazyIO.send = [&](const char *, size_t) {
            const auto elapsed = std::chrono::duration<double,std::milli>(
                std::chrono::steady_clock::now() - begin).count();
            if (!headersSent) headerMs = elapsed;
            else if (audioMs < 0) audioMs = elapsed;
            headersSent = true; return true;
        };
        lazyIO.peerClosed = [] { return false; };
        lazyIO.aborted = [] { return false; };
        lazyIO.disconnect = [] {};
        lazyIO.sendTimeout = [](unsigned) {};
        auto lazyRequest = upnp::httpRequestFromHeaders("GET " + delayedUrl +
            " HTTP/1.1\r\nHost: localhost\r\n\r\n", lazyIO);
        assert(lazyRequest && route.serve(*lazyRequest));
        assert(headerMs >= 0 && headerMs < 100);
        assert(audioMs >= 300 && audioMs < 1000);
        std::cout << "PASS lazy HTTP: headers_ms=" << headerMs
                  << " budget_ms=100 audio_first_byte_ms=" << audioMs << " audio_budget_ms=1000 delayed_producer_ms=300; HEAD/range no start, abandoned headers only, declaration fenced\n";
        std::atomic<unsigned> activations{0};
        auto onceDeclaration = store.create({"lazy-once",44100,pcm.size(),1});
        auto once = std::make_shared<LazyItem>(onceDeclaration, [&] { ++activations; });
        auto onceUrl = route.publish("Study", 2, 3, onceDeclaration,
            [once](upnp::StreamRequest &request) { return once->resolve(request); });
        auto pendingA = std::async(std::launch::async, [&] { return get(onceUrl); });
        auto pendingB = std::async(std::launch::async, [&] { return get(onceUrl, "GET", "bytes=44-"); });
        const auto activateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!activations && std::chrono::steady_clock::now() < activateDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(activations == 1);
        // A room snapshot can still name the retired binding after HTTP has
        // queued its replacement. It must not erase that activation's claim.
        once->reset(onceDeclaration);
        assert(once->claimActivation());
        assert(!once->claimActivation());
        once->publish(item);
        assert(pendingA.get() == lazyFull);
        auto pendingTail = pendingB.get();
        assert(pendingTail.substr(pendingTail.find("\r\n\r\n") + 4) ==
            lazyFull.substr(lazyFull.find("\r\n\r\n") + 4 + 44));
        assert(activations == 1);
        once->cancel();
        auto cancelledWire = get(onceUrl);
        assert(cancelledWire.size() == cancelledWire.find("\r\n\r\n") + 4);
        once->publish(item); // a late completion cannot reactivate this route
        bool badProducer = false;
        try { once->publish(incompatible); } catch (const std::invalid_argument &) { badProducer = true; }
        assert(badProducer);
        auto ready = std::make_shared<LazyItem>(declaration, [&] { ++activations; });
        ready->publish(item); // natural preparation never selects LMS
        assert(ready->resolve(*lazyRequest) == item && activations == 1);
        LazyItem timeout(declaration, [&] { ++activations; });
        auto timeoutStart = std::chrono::steady_clock::now();
        assert(!timeout.resolve(*lazyRequest, std::chrono::milliseconds(20)));
        assert(std::chrono::steady_clock::now() - timeoutStart < std::chrono::seconds(1));
        assert(activations == 2);
        assert(!timeout.resolve(*lazyRequest, std::chrono::milliseconds(1)) && activations == 2);
        assert(!timeout.claimActivation());
        timeout.publish(item);
        assert(!timeout.resolve(*lazyRequest, std::chrono::milliseconds(1)));
        assert(!ready->claimActivation());

        // Hold the room worker until the HTTP reader has actually left. Its
        // queued work must no longer authorize a playlist-index command.
        std::atomic_bool peerGone{false};
        auto departingIO = lazyIO;
        departingIO.peerClosed = [&] { return peerGone.load(); };
        auto departingRequest = upnp::httpRequestFromHeaders("GET " + delayedUrl +
            " HTTP/1.1\r\nHost: localhost\r\n\r\n", departingIO);
        std::atomic<unsigned> queued{0};
        LazyItem departing(declaration, [&] { ++queued; });
        auto departed = std::async(std::launch::async, [&] {
            return departing.resolve(*departingRequest);
        });
        const auto queuedDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!queued && std::chrono::steady_clock::now() < queuedDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(queued == 1);
        peerGone = true;
        assert(!departing.claimActivation()); // no 50 ms polling grace for the worker
        assert(!departed.get());
        departing.publish(item);
        assert(!departing.resolve(*lazyRequest));

        std::atomic<unsigned> sharedQueued{0};
        auto shared = std::make_shared<LazyItem>(declaration, [&] { ++sharedQueued; });
        peerGone = false;
        auto firstReader = std::async(std::launch::async, [&] {
            return shared->resolve(*departingRequest);
        });
        while (!sharedQueued && std::chrono::steady_clock::now() < queuedDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        // The second reader signals from its peer check under the item's
        // mutex, so its lease exists before the first reader can leave.
        std::atomic_bool secondEntered{false};
        auto secondIO = lazyIO;
        secondIO.peerClosed = [&] { secondEntered = true; return false; };
        auto secondRequest = upnp::httpRequestFromHeaders("GET " + delayedUrl +
            " HTTP/1.1\r\nHost: localhost\r\n\r\n", secondIO);
        auto secondReader = std::async(std::launch::async, [&] {
            return shared->resolve(*secondRequest);
        });
        while (!secondEntered && std::chrono::steady_clock::now() < queuedDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(secondEntered);
        peerGone = true;
        assert(!firstReader.get());
        assert(shared->claimActivation());
        assert(!shared->claimActivation());
        shared->publish(item);
        assert(secondReader.get() == item && sharedQueued == 1);
        LazyItem throwing(declaration, [] { throw std::runtime_error("enqueue failed"); });
        bool enqueueFailed = false;
        try { throwing.resolve(*lazyRequest); }
        catch (const std::runtime_error &) { enqueueFailed = true; }
        assert(enqueueFailed && !throwing.claimActivation());
        assert(!throwing.resolve(*lazyRequest));
        std::cout << "PASS lazy activation: concurrent ranges select once; natural prepared source selects zero; cancellation/late producer/timeout fenced\n";
        std::cout << "PASS lazy abandonment: departed last reader fences queued activation and late binding; surviving range permits one worker claim; enqueue exception releases reader\n";
        auto full = get(url);
        assert(lazyFull == full);
        auto body = full.substr(full.find("\r\n\r\n") + 4);
        assert(body.size() == 44 + pcm.size() * 6);
        assert(get(url, "HEAD").find("\r\n\r\n") == get(url, "HEAD").size() - 4);
        auto partial = get(url, "GET", "bytes=45-103");
        assert(partial.find("206 Partial Content") != std::string::npos);
        assert(partial.find("Content-Range: bytes 45-103/264644") != std::string::npos);
        assert(partial.substr(partial.find("\r\n\r\n") + 4) == body.substr(45, 59));
        auto estimated = store.create({"upper",44100,88200,1,2,24,PromiseKind::UpperBound});
        estimated->append(pcm.data(),pcm.size(),false);
        estimated->finish();
        auto upperUrl = route.publish("Study",2,3,estimated);
        assert(upperUrl.find('?') == std::string::npos && upperUrl.find("/music/") != 0);
        std::cout << "PASS queue URL guard: natural, deferred/lazy and upper-bound paths have no query and no /music/ prefix\n";
        auto shortWire = get(upperUrl);
        assert(shortWire.find("Content-Length: 529244\r\n") != std::string::npos);
        assert(shortWire.substr(shortWire.find("\r\n\r\n")+4).size()==264644);
        auto endWire = get(upperUrl,"GET","bytes=264644-");
        assert(endWire.find("206 Partial Content") != std::string::npos);
        assert(endWire.find("Content-Range: bytes 264644-529243/529244\r\n") != std::string::npos);
        assert(endWire.find("Content-Length: 264600\r\n") != std::string::npos);
        assert(endWire.size()==endWire.find("\r\n\r\n")+4);
        auto beyondWire = get(upperUrl,"GET","bytes=300000-");
        assert(beyondWire.size()==beyondWire.find("\r\n\r\n")+4);
        std::cout << "PASS upper-bound HTTP: declared Content-Length, short real body, Range at/beyond real EOF is empty 206 with declared Content-Range\n";
        auto suffix = get(url, "GET", "bytes=-17");
        assert(suffix.substr(suffix.find("\r\n\r\n") + 4) == body.substr(body.size() - 17));
        assert(get(url, "GET", "bytes=999999-").find("416") != std::string::npos);
        assert(get(url, "POST").find("405") != std::string::npos);
        auto a = std::async(std::launch::async, [&] { return get(url); });
        auto b = std::async(std::launch::async, [&] { return get(url, "GET", "bytes=100-"); });
        assert(a.get() == full);
        auto tail = b.get();
        assert(tail.substr(tail.find("\r\n\r\n") + 4) == body.substr(100));
        assert(get("/yeney/q/other/2/3/occurrence-1.wav").find("404") !=
               std::string::npos);
        assert(get("/yeney/q/random-session/9/3/occurrence-1.wav").find("404") != std::string::npos);
        assert(get("/yeney/q/random-session/2/9/occurrence-1.wav").find("404") != std::string::npos);
        bool refused = false;
        try {
            route.publish("Kitchen", 2, 3, item);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        route.revoke(2);
        assert(get(url).find("404") != std::string::npos);
        refused = false;
        try {
            route.publish("Study", 2, 3, item);
        } catch (const std::logic_error &) {
            refused = true;
        }
        assert(refused);
        Store other("Kitchen", config);
        auto foreign = other.create({"foreign", 44100, 1, 1});
        refused = false;
        try {
            route.publish("Study", 4, 1, foreign);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        std::string retained;
        {
            Route temporary("Study", "retained-session", Format::Wav);
            temporary.registerWith(server);
            retained = temporary.publish("Study", 4, 1, item);
        }
        auto request = [&](const std::string &method, const std::string &range) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            assert(fd >= 0);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(server.port());
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            assert(!connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)));
            timeval timeout{3, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            const auto wire =
                method + " " + retained + " HTTP/1.1\r\nHost: localhost\r\nRange: " + range + "\r\n\r\n";
            assert(send(fd, wire.data(), wire.size(), MSG_NOSIGNAL) == ssize_t(wire.size()));
            std::string response;
            char bytes[8192];
            ssize_t n;
            while ((n = recv(fd, bytes, sizeof(bytes), 0)) > 0)
                response.append(bytes, n);
            assert(n == 0);
            close(fd);
            return response;
        };
        auto network = request("GET", "bytes=45-103");
        assert(network.substr(network.find("\r\n\r\n") + 4) == body.substr(45, 59));
        auto head = request("HEAD", "bytes=-17");
        assert(head.find("206 Partial Content") != std::string::npos &&
               head.size() == head.find("\r\n\r\n") + 4);
        server.shutdown();
    }
    {
        Config config;
        config.root = temp;
        config.packRows = true;
        config.diskBytes = 130000;
        Store store("Packed", config);
        Route route("Packed", "test", Format::FlacPacked);
        std::mt19937 rng(10);
        std::vector<yeney::Frame> pcm(8000);
        for (auto &frame : pcm) frame = {int32_t(rng() & 0xffffff00), int32_t(rng() & 0xffffff00)};
        auto make = [&](std::string name) {
            auto item = store.create({std::move(name), 48000, pcm.size(), 1});
            item->append(pcm.data(), pcm.size(), false);
            item->finish();
            return item;
        };
        auto complete = [](const std::shared_ptr<Item> &item) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!item->packed(24) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            assert(item->packed(24));
        };
        auto get = [&](const std::string &uri, const std::string &method = "GET", const std::string &range = "") {
            std::string reply;
            upnp::HttpRequestIO io;
            io.send = [&](const char *data, size_t n) { reply.append(data, n); return true; };
            io.peerClosed = [] { return false; };
            io.aborted = [] { return false; };
            io.disconnect = [] {};
            io.sendTimeout = [](unsigned) {};
            auto request = upnp::httpRequestFromHeaders(method + " " + uri + " HTTP/1.1\r\nHost: localhost\r\n" +
                (range.empty() ? "" : "Range: " + range + "\r\n") + "\r\n", io);
            assert(route.serve(*request));
            return reply;
        };
        auto a = make("a");
        complete(a);
        unsigned remakes = 0, replacements = 0;
        const auto old = route.publishDeferred(1, "a", [&](upnp::StreamRequest &) {
            return Item::retainAudio(a = make("remake-" + std::to_string(++remakes)));
        }, [&](bool audio) {
            return a->evicted() ? nullptr : audio ? Item::retainAudio(a) : a;
        }, PromiseKind::Exact, 24, 48000, [&] { ++replacements; });
        const auto original = get(old);
        assert(original.find("200 OK") != std::string::npos);
        route.setPackedDistance(old, a, 5);
        auto b = make("b");
        complete(b);
        const auto next = route.publish("Packed", 1, 1, b);
        const auto kept = get(next);
        route.setPackedDistance(next, b, {});
        auto c = make("c");
        complete(c);
        const auto following = route.publish("Packed", 1, 1, c);
        assert(get(following).find("200 OK") != std::string::npos);
        route.setPackedDistance(following, c, 3);
        assert(!a->packed(24) && b->packed(24));
        assert(get(old, "HEAD") == original.substr(0, original.find("\r\n\r\n") + 4));
        route.setPackedDistance(old, a, {});
        assert(get(old) == original && remakes == 1 && replacements == 0);
        assert(get(old, "GET", "bytes=1024-2047").find("206 Partial Content") != std::string::npos);

        route.setPackedDistance(old, a, 5);
        for (auto &frame : pcm) std::swap(frame.left, frame.right);
        auto d = make("d");
        complete(d);
        const auto later = route.publish("Packed", 1, 1, d);
        assert(get(later).find("200 OK") != std::string::npos);
        route.setPackedDistance(later, d, 3);
        auto filler = store.create({"filler", 48000, std::nullopt, 1});
        filler->append(pcm.data(), 6000, false);
        filler->finish();
        assert(a->evicted() && !a->packed(24));
        route.setPackedDistance(old, a, {});
        assert(get(old).empty() && remakes == 2 && replacements == 1);
        assert(get(old).empty() && replacements == 1);
        assert(kept.find("200 OK") != std::string::npos);
        std::cout << "PASS packed route release: retained next, identical return and range, changed file refused once\n";
    }
    std::filesystem::remove_all(temp);
    std::cout << "PASS queue finite route: room/session/epoch/revision ownership, HEAD/200/206/suffix/416, "
                 "independent reconnect ranges and revocation\n";
}
