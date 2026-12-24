// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "second_reader.h"
#include "flac_writer.h"
#include "pcm_pack.h"
#include "third_party/yeney-core/core/decoder.h"
#include "third_party/yeney-core/core/decimator.h"
#include "third_party/yeney-core/core/transitions.h"
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <cstdio>
#include <thread>

namespace queue_audio {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using yeney::Frame;

struct SecondReader::Input {
    SecondReader &owner;
    int fd = -1;
    std::unique_ptr<yeney::Decoder> decoder;
    std::unique_ptr<yeney::Decimator> fir;
    uint8_t bytes[32768];
    size_t at = 0, end = 0;
    bool eof = false;
    uint64_t position = 0, remaining = 0;
    std::optional<Frame> saved;
    explicit Input(SecondReader &reader) : owner(reader) {}
    ~Input() { if (fd >= 0) close(fd); }

    // Bound a stalled download and observe both shutdown and peer closure.
    void wait(short events) {
        const auto deadline = Clock::now() + 3s;
        pollfd p{fd, events, 0};
        while (owner.active() && Clock::now() < deadline) {
            int n = poll(&p, 1, 50);
            if (n > 0) return;
            if (n < 0 && errno != EINTR) break;
        }
        throw std::runtime_error("download interrupted");
    }
    void receive() {
        wait(POLLIN);
        const auto n = recv(fd, bytes, sizeof bytes, 0);
        if (n < 0) throw std::runtime_error("download read");
        if (n && owner.firstByte < 0) owner.firstByte = owner.elapsed();
        at = 0;
        end = n;
    }
    void open(uint64_t from) {
        const auto &s = *owner.row.second;
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(s.port);
        fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0 || inet_pton(AF_INET, s.host.c_str(), &peer.sin_addr) != 1 ||
            (connect(fd, reinterpret_cast<sockaddr *>(&peer), sizeof peer) && errno != EINPROGRESS))
            throw std::runtime_error("download connect");
        std::string request = "GET /music/" + s.track + "/download HTTP/1.1\r\nHost: " +
            s.host + ":" + std::to_string(s.port) + "\r\nConnection: close\r\n";
        if (from) request += "TimeSeekRange.dlna.org: npt=" +
            std::to_string(double(from) / s.rate()) + "-\r\n";
        request += "\r\n";
        wait(POLLOUT);
        if (send(fd, request.data(), request.size(), MSG_NOSIGNAL) != ssize_t(request.size()))
            throw std::runtime_error("download request");
        std::string header;
        while (header.find("\r\n\r\n") == std::string::npos) {
            receive();
            if (!end || header.size() > 32768) throw std::runtime_error("download headers");
            header.append(reinterpret_cast<char *>(bytes), end);
        }
        if (header.substr(9, 3) != "200" && header.substr(9, 3) != "206")
            throw std::runtime_error("download status");
        at = end - (header.size() - header.find("\r\n\r\n") - 4);
        if (at == end) receive();
        if (!end) throw std::runtime_error("empty download");
        yeney::DecoderConfig config;
        config.codec = 'f';
        config.maxRate = 192000;
        decoder = yeney::makeDecoder(config);
        // LMS starts time ranges at a raw frame. Give libFLAC the original
        // STREAMINFO so fixed-block frame numbers keep their sample grid.
        if (bytes[at] == 0xff) {
            auto info = s.header;
            info[4] = 128;
            if (decoder->feed(info.data(), info.size()) != info.size())
                throw std::runtime_error("download metadata");
        }
    }

    size_t take(Frame *out, size_t count) {
        for (;;) {
            if (auto n = decoder->take(out, count)) return n;
            if (!decoder->error().empty() || (decoder->done() && !decoder->outputBuffered()))
                throw std::runtime_error("short FLAC download");
            if (at == end && !eof) {
                receive();
                if (!end) { decoder->finish(); eof = true; }
            }
            if (at < end) {
                auto n = decoder->feed(bytes + at, end - at);
                at += n;
                if (n) continue;
            }
            if (!owner.active()) throw std::runtime_error("cancelled");
            std::this_thread::sleep_for(100us);
        }
    }
};

SecondReader::SecondReader(const Descriptor &d, uint64_t k, Clock::time_point time,
                           std::function<bool()> alive)
    : row(d), first(k), began(time), active(std::move(alive)), concurrent(++row.second->live) {}
long long SecondReader::elapsed() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-began).count();
}
SecondReader::~SecondReader() {
    input.reset();
    --row.second->live;
    std::printf("yeney: queue second occurrence=%s block=%llu lead_ms=%u asks=%u lms_ms=%lld first_ms=%lld blocks=%llu concurrent=%u end=%s\n",
        row.occurrence.c_str(), (unsigned long long)first, lead, asks, firstByte, firstSent,
        (unsigned long long)sentBlocks, concurrent, ending);
}
void SecondReader::sent(uint64_t block) {
    if (firstSent < 0) firstSent = elapsed();
    sentBlocks = block - first + 1;
}

bool SecondReader::start(uint64_t samples) {
    const auto &s = *row.second;
    unsigned factor = s.rate() / row.rate;
    if (!factor || factor * row.rate != s.rate() || (s.samples()+factor-1)/factor != samples)
        return false;
    const uint64_t wanted = first * FlacLayout::blockSize * factor;
    const unsigned radius = factor == 1 ? 0 : yeney::Decimator(s.rate()).delayFrames();
    const auto needed = wanted - std::min<uint64_t>(wanted, radius);
    for (unsigned ms = 150; asks < 4; ms *= 2) {
        ++asks;
        input.reset();
        input = std::make_unique<Input>(*this);
        auto &in = *input;
        auto advance = uint64_t(ms) * s.rate() / 1000;
        lead = needed > advance ? ms : 0;
        in.open(lead ? needed - advance : 0);
        Frame block[1024];
        in.take(block, 1);
        yeney::Format format;
        if (!in.decoder->format(format) || format.rate != s.rate() ||
            !in.decoder->sourceStart(in.position)) return false;
        if (in.position > needed) continue;
        // Keep only the converter's finite history. The first decoded
        // sample is part of the run-in unless the target is frame zero.
        std::vector<Frame> history;
        if (in.position == wanted) {
            in.saved = block[0];
        } else {
            if (in.position >= needed) history.push_back(block[0]);
            ++in.position;
            while (in.position < wanted) {
                const auto n = in.take(block, std::min<uint64_t>(1024, wanted - in.position));
                if (in.position + n > needed)
                    history.insert(history.end(), block + (in.position < needed ? needed-in.position : 0), block+n);
                in.position += n;
            }
        }
        if (factor > 1) in.fir = std::make_unique<yeney::Decimator>(s.rate(), 0, history);
        in.remaining = samples - wanted / factor;
        return true;
    }
    return false;
}

// Both HTTP and the resumed writer need exactly the same filter history.
void SecondReader::convert(Frame *output, size_t count) {
    auto &in = *input;
    Frame block[1024];
    size_t used = 0;
    while (used < count) {
        if (in.fir) {
            used += in.fir->take(output + used, count - used);
            if (used == count) break;
        }
        const auto limit = in.fir ? 1024 : count - used;
        size_t n;
        if (in.saved) {
            block[0] = *in.saved;
            in.saved.reset();
            n = 1;
        } else n = in.take(block, limit);
        in.position += n;
        if (in.fir) {
            in.fir->push(block, n);
            if (in.position == row.second->samples()) {
                in.fir->end(in.remaining);
                in.fir->pad();
            }
        } else {
            std::copy_n(block, n, output + used);
            used += n;
        }
    }
    for (size_t i = 0; i < count; ++i)
        output[i] = yeney::processFrame(output[i], row.gain);
}

// Discard the overlap in the first block. The file count owns the end,
// independently of how much of the restarted LMS stream has arrived.
void SecondReader::complete(Item &item) {
    const auto total = row.promisedFrames.value();
    auto cursor = first * FlacLayout::blockSize;
    if (cursor < total && !start(total)) throw std::runtime_error("native restart");
    Frame output[FlacLayout::blockSize];
    while (cursor < total && active()) {
        auto n = std::min<uint64_t>(FlacLayout::blockSize, total - cursor);
        convert(output, n);
        auto skip = item.producedFrames() - cursor;
        item.append(output + skip, n - skip, input->fir || (row.gain && row.gain != 65536));
        cursor += n;
    }
    if (cursor == total) item.finish();
}

void SecondReader::read(char *pcm, size_t count) {
    Frame output[FlacLayout::blockSize];
    convert(output, count);
    // Same fixed gain as Player, then the store's 24-bit packing.
    PcmDither unused;
    const bool processed = input->fir || (row.gain && row.gain != 65536);
    for (size_t i = 0; i < count; ++i) {
        const auto v = output[i];
        packSonosSample(pcm + 6*i, v.left, 3, processed, unused);
        packSonosSample(pcm + 6*i + 3, v.right, 3, processed, unused);
    }
}
}
