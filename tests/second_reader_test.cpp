// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "flac_writer.h"
#include "queue_route.h"
#include "upnp/http_server.h"
#include "third_party/yeney-core/core/decoder.h"
#include "third_party/yeney-core/core/transitions.h"
#include <cassert>
#include <fstream>
#include <set>
#include <iostream>

using namespace queue_audio;
using namespace std::chrono_literals;

// Decode the entire file through the normal core converter and item writer.
int main(int argc, char **argv) {
    assert(argc == 6);
    setenv("YENEY_QUEUE_PACING", "off", 1);
    auto source = std::make_shared<SecondSource>();
    source->host = "127.0.0.1";
    source->port = std::stoul(argv[1]);
    source->track = "1";
    std::ifstream file(argv[2], std::ios::binary);
    source->header.resize(42);
    file.read(reinterpret_cast<char *>(source->header.data()), 42);
    file.seekg(0);
    unsigned rate = std::stoul(argv[3]), bits = std::stoul(argv[4]);
    const unsigned factor = source->rate() / rate;
    const auto samples = (source->samples() + factor - 1) / factor;
    FlacLayout layout(samples, rate, bits);
    Config config;
    config.root = argv[5];
    Store store("Study", config);
    Route route("Study", "test", Format::Flac);
    Descriptor d{"1", rate, samples, 1, 2, bits};
    d.gain = bits == 16 ? 0 : 49152;
    auto reference = store.create(d);
    yeney::DecoderConfig dc;
    dc.codec = 'f';
    dc.maxRate = 192000;
    dc.convertToRate = 48000;
    auto decoder = yeney::makeDecoder(dc);
    yeney::Frame pcm[1024];
    uint8_t bytes[65536];
    size_t at = 0, end = 0;
    bool eof = false;
    while (!decoder->done() || decoder->outputBuffered()) {
        assert(decoder->error().empty());
        if (at == end && !eof) {
            file.read(reinterpret_cast<char *>(bytes), sizeof bytes);
            at = 0;
            end = file.gcount();
            if (!end) { decoder->finish(); eof = true; }
        }
        if (at < end) at += decoder->feed(bytes + at, end - at);
        auto n = decoder->take(pcm, 1024);
        for (size_t i = 0; i < n; ++i) pcm[i] = yeney::processFrame(pcm[i], d.gain);
        if (n) reference->append(pcm, n, decoder->processed() || d.gain);
        else std::this_thread::sleep_for(50us);
    }
    assert(decoder->error().empty());
    reference->finish();
    auto full = route.publish("Study", 1, 1, reference);
    d.occurrence = "2";
    d.second = source;
    d.secondReason = "plain";
    auto empty = store.create(d);
    auto path = route.publish("Study", 1, 2, empty);
    auto get = [&](const std::string &url, uint64_t k, uint64_t stop) {
        std::string wire;
        upnp::HttpRequestIO io;
        io.send = [&](const char *p, size_t n) { wire.append(p, n); return true; };
        io.peerClosed = io.aborted = [] { return false; };
        io.disconnect = [] {};
        io.sendTimeout = [](unsigned) {};
        auto range = std::to_string(layout.offset(k)) + "-" + std::to_string(layout.offset(stop)-1);
        auto request = upnp::httpRequestFromHeaders("GET " + url +
            " HTTP/1.1\r\nHost: localhost\r\nRange: bytes=" + range + "\r\n\r\n", io);
        assert(request && route.serve(*request));
        return wire.substr(wire.find("\r\n\r\n")+4);
    };
    const auto count = layout.frameCount();
    // With 4095-sample source frames these two starts hit the boundary
    // and its preceding sample for every supported conversion factor.
    std::set<uint64_t> starts{0,1,127,128,2047,2048,4095,4095-16/factor,count-2,count-1};
    for (unsigned i = 1; i <= 40; ++i) starts.insert(i*count/41);
    uint64_t blocks = 0;
    for (auto k : starts) {
        const auto stop = std::min(count, k+64);
        const auto expected = get(full, k, stop);
        const auto actual = get(path, k, stop);
        assert(expected.size() == layout.offset(stop)-layout.offset(k));
        assert(actual.size() == expected.size());
        assert(actual == expected);
        blocks += stop-k;
    }
    assert(!empty->producedFrames() && !source->live);
    std::cout << "PASS rate=" << source->rate() << " bits=" << bits << " starts=" << starts.size()
              << " blocks=" << blocks << " identical" << std::endl;
}
