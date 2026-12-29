// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "queue_item_store.h"
#include "pcm_pack.h"
#include "reader_proof.h"
#include "wav_writer.h"
#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <sys/file.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace queue_audio {
namespace {
constexpr size_t chunkFrames = 4096, frameBytes = 6;
struct MemoryFile {
    std::vector<uint8_t> bytes;
    size_t cursor = 0;
    bool failed = false;
};
FLAC__StreamEncoderWriteStatus encoded(const FLAC__StreamEncoder *, const FLAC__byte *p, size_t n, unsigned,
                                       unsigned, void *opaque) {
    auto &m = *static_cast<MemoryFile *>(opaque);
    try {
        if (m.cursor + n > m.bytes.size())
            m.bytes.resize(m.cursor + n);
        std::memcpy(m.bytes.data() + m.cursor, p, n);
        m.cursor += n;
        return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
    } catch (...) {
        m.failed = true;
        return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
    }
}
FLAC__StreamEncoderSeekStatus seekEncoded(const FLAC__StreamEncoder *, FLAC__uint64 pos, void *opaque) {
    auto &m = *static_cast<MemoryFile *>(opaque);
    if (pos > m.bytes.size())
        return FLAC__STREAM_ENCODER_SEEK_STATUS_ERROR;
    m.cursor = pos;
    return FLAC__STREAM_ENCODER_SEEK_STATUS_OK;
}
FLAC__StreamEncoderTellStatus tellEncoded(const FLAC__StreamEncoder *, FLAC__uint64 *pos, void *opaque) {
    *pos = static_cast<MemoryFile *>(opaque)->cursor;
    return FLAC__STREAM_ENCODER_TELL_STATUS_OK;
}
std::vector<uint8_t> compress(const std::vector<char> &pcm, uint32_t rate) {
    MemoryFile memory;
    auto encoder = std::unique_ptr<FLAC__StreamEncoder, decltype(&FLAC__stream_encoder_delete)>(
        FLAC__stream_encoder_new(), FLAC__stream_encoder_delete);
    if (!encoder)
        throw std::bad_alloc();
    auto *e = encoder.get();
    bool ok =
        FLAC__stream_encoder_set_verify(e, true) && FLAC__stream_encoder_set_channels(e, 2) &&
        FLAC__stream_encoder_set_bits_per_sample(e, 24) && FLAC__stream_encoder_set_sample_rate(e, rate) &&
        FLAC__stream_encoder_set_compression_level(e, 5) && FLAC__stream_encoder_set_blocksize(e, 4096) &&
        FLAC__stream_encoder_set_do_mid_side_stereo(e, false) &&
        FLAC__stream_encoder_set_total_samples_estimate(e, pcm.size() / frameBytes);
    if (!ok || FLAC__stream_encoder_init_stream(e, encoded, seekEncoded, tellEncoded, nullptr, &memory) !=
                   FLAC__STREAM_ENCODER_INIT_STATUS_OK)
        throw std::runtime_error("history FLAC init failed");
    std::vector<FLAC__int32> samples(pcm.size() / 3);
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto *p = reinterpret_cast<const unsigned char *>(pcm.data() + i * 3);
        uint32_t n = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16;
        samples[i] = int32_t(n & 0x800000 ? int64_t(n) - 0x1000000 : n);
    }
    ok = FLAC__stream_encoder_process_interleaved(e, samples.data(), pcm.size() / frameBytes);
    ok = FLAC__stream_encoder_finish(e) && ok;
    if (!ok || memory.failed)
        throw std::runtime_error("history FLAC encode failed");
    return std::move(memory.bytes);
}
struct Decoded {
    std::vector<char> bytes;
    size_t expected;
    uint32_t rate;
    bool failed = false;
};
FLAC__StreamDecoderWriteStatus decoded(const FLAC__StreamDecoder *, const FLAC__Frame *f,
                                       const FLAC__int32 *const channels[], void *opaque) {
    auto &d = *static_cast<Decoded *>(opaque);
    if (f->header.channels != 2 || f->header.bits_per_sample != 24 || f->header.sample_rate != d.rate ||
        f->header.blocksize * frameBytes > d.expected - d.bytes.size()) {
        d.failed = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    try {
        for (unsigned i = 0; i < f->header.blocksize; ++i)
            for (unsigned c = 0; c < 2; ++c)
                for (unsigned b = 0; b < 3; ++b)
                    d.bytes.push_back(char(uint32_t(channels[c][i]) >> (8 * b)));
    } catch (...) {
        d.failed = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}
void decodeError(const FLAC__StreamDecoder *, FLAC__StreamDecoderErrorStatus, void *opaque) {
    static_cast<Decoded *>(opaque)->failed = true;
}
std::vector<char> decompress(FILE *file, size_t frames, uint32_t rate) {
    Decoded data{{}, frames * frameBytes, rate};
    data.bytes.reserve(data.expected);
    auto decoder = std::unique_ptr<FLAC__StreamDecoder, decltype(&FLAC__stream_decoder_delete)>(
        FLAC__stream_decoder_new(), FLAC__stream_decoder_delete);
    if (!decoder) {
        fclose(file);
        throw std::bad_alloc();
    }
    FLAC__stream_decoder_set_md5_checking(decoder.get(), true);
    if (FLAC__stream_decoder_init_FILE(decoder.get(), file, decoded, nullptr, decodeError, &data) !=
        FLAC__STREAM_DECODER_INIT_STATUS_OK)
        throw std::runtime_error("history FLAC open failed");
    bool ok = FLAC__stream_decoder_process_until_end_of_stream(decoder.get());
    ok = FLAC__stream_decoder_finish(decoder.get()) && ok;
    if (!ok || data.failed || data.bytes.size() != data.expected)
        throw std::runtime_error("history FLAC corrupt");
    return std::move(data.bytes);
}
} // namespace
LengthFault::LengthFault(uint64_t e, uint64_t a)
    : std::runtime_error("item length fault expected=" + std::to_string(e) + " actual=" + std::to_string(a)),
      expected(e), actual(a) {}
Config Config::environment() {
    Config c;
    if (const char *directory = std::getenv("STATE_DIRECTORY")) {
        std::filesystem::path root(directory);
        if (!root.is_absolute() || std::string(directory).find(':') != std::string::npos)
            throw std::invalid_argument("invalid queue STATE_DIRECTORY");
        c.root = root / "queue";
    }
    if (const char *p = std::getenv("YENEY_QUEUE_DISK_MIB")) {
        std::string s(p);
        size_t used = 0;
        if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
            throw std::invalid_argument("invalid YENEY_QUEUE_DISK_MIB");
        auto mib = std::stoull(s, &used);
        if (!mib || used != s.size() || mib > UINT64_MAX / (1024 * 1024))
            throw std::invalid_argument("invalid YENEY_QUEUE_DISK_MIB");
        c.diskBytes = mib * 1024 * 1024;
        c.estimatedDiskBytes = c.diskBytes;
    }
    return c;
}
struct RamChunk {
    uint64_t first;
    std::vector<char> bytes;
};
struct HistoryChunk {
    uint64_t first;
    size_t frames;
    std::filesystem::path path;
    uint64_t bytes;
};
struct ItemState {
    const Descriptor descriptor;
    const uint64_t serial;
    uint64_t produced = 0;
    bool evicted = false;
    bool finished = false, protectedItem = false, preferredItem = false, interrupted = false, parked = false;
    unsigned responses = 0;
    std::exception_ptr fault;
    std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();
    int64_t producedMs = -1;
    std::array<std::shared_ptr<PackedSlot>, 2> packed;
    std::optional<size_t> packedDistance;
    std::array<bool, 2> remakeRequested{};
    std::array<Item::PackStatus, 2> packStatus{Item::PackStatus::Waiting, Item::PackStatus::Waiting};
    std::array<PackFailure, 2> packFailure{PackFailure::Other, PackFailure::Other};
    std::array<bool, 2> packAsked{};
    unsigned packedDepth = 0;
    std::array<int64_t, 2> packedMs{-1, -1};
    int64_t elapsedMs() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - created).count();
    }
    // Pending checks must not extend an abandoned row's lifetime.
    std::vector<std::shared_ptr<ReaderProof>> pending;
    std::deque<RamChunk> ram;
    std::vector<HistoryChunk> history;
    ItemState(Descriptor d, uint64_t id) : descriptor(std::move(d)), serial(id) {}
};
struct StoreState {
    mutable std::mutex mutex;
    std::mutex producer; // one storage writer; never held by readers/cancellation
    std::condition_variable changed;
    Config config;
    std::filesystem::path directory;
    std::map<std::string, std::shared_ptr<ItemState>> items;
    uint64_t serial = 0, disk = 0, encodedReserved = 0;
    size_t ram = 0;
    bool stopped = false;
    std::deque<std::weak_ptr<ItemState>> packJobs;
    std::deque<std::pair<std::weak_ptr<ItemState>, unsigned>> remakes;
    std::list<std::weak_ptr<PackedSlot>> packedSlots;
    std::shared_ptr<std::atomic<uint64_t>> packedBytes = std::make_shared<std::atomic<uint64_t>>(0);
    // A single lazy worker keeps history decompression off both production paths.
    std::thread verifier;
    std::deque<std::pair<std::weak_ptr<ItemState>, std::shared_ptr<ReaderProof>>> checks;
    void verifyRows(const std::shared_ptr<StoreState> &owner) {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopped) {
            changed.wait(lock, [&] { return stopped || !checks.empty(); });
            if (stopped) break;
            auto job = std::move(checks.front());
            checks.pop_front();
            const auto row = job.first.lock();
            if (!row || row->fault) continue;
            lock.unlock();
            try {
                Reader reader(owner, row, job.second->pcmOffset());
                reader.diagnostic = true;
                job.second->compare(reader);
            } catch (const std::exception &) {
                // Storage may disappear while checking. The destructor reports unknown.
            }
            lock.lock();
        }
    }
    void schedule(const std::shared_ptr<ItemState> &row) noexcept {
        try {
            for (auto &proof : row->pending) checks.emplace_back(row, std::move(proof));
        } catch (const std::bad_alloc &) {
            // Diagnostics must not fail the audio writer under memory pressure.
        }
        row->pending.clear();
        changed.notify_all();
    }
    int lockFd = -1;
    ~StoreState() {
        if (lockFd >= 0)
            close(lockFd);
    }
    // Called by the single packer's encoder before extending its file.
    bool admitPacked(uint64_t length) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped || length > config.diskBytes) return false;
        while (packedBytes->load() > config.diskBytes - length) {
            std::shared_ptr<PackedSlot> victim;
            auto victimAt = packedSlots.end();
            for (auto i = packedSlots.begin(); i != packedSlots.end();) {
                auto slot = i->lock();
                if (!slot) {
                    i = packedSlots.erase(i);
                    continue;
                }
                if (slot->distance && slot->file && slot->file.use_count() == 1 &&
                    (!victim || *slot->distance > *victim->distance)) {
                    victim = std::move(slot);
                    victimAt = i;
                }
                ++i;
            }
            if (!victim) return false;
            const auto bytes = victim->file->size();
            victim->file.reset();
            packedSlots.erase(victimAt);
            std::printf("yeney: queue packed released occurrence=%s bits=%u bytes=%llu distance=%zu\n",
                        victim->occurrence.c_str(), victim->bits, static_cast<unsigned long long>(bytes),
                        *victim->distance);
        }
        return true;
    }
    void check(const ItemState &item) const {
        if (item.fault)
            std::rethrow_exception(item.fault);
        if (stopped)
            throw std::runtime_error("item store closed");
    }
    void fail(ItemState &item, std::exception_ptr fault) {
        item.fault = std::move(fault);
        item.pending.clear();
        for (const auto &chunk : item.ram)
            ram -= chunk.bytes.capacity();
        item.ram.clear();
        item.packed = {};
        changed.notify_all();
    }
    void space(uint64_t amount, const ItemState *writing) {
        while (disk + encodedReserved > config.diskBytes || amount > config.diskBytes - disk - encodedReserved) {
            std::shared_ptr<ItemState> oldest;
            for (const auto &pair : items) {
                const auto &i = pair.second;
                if (i.get() != writing && (i->finished || i->fault || i->parked) && !i->protectedItem && !i->responses &&
                    !i->history.empty() && (!oldest ||
                        std::tie(i->preferredItem, i->serial) < std::tie(oldest->preferredItem, oldest->serial)))
                    oldest = i;
            }
            if (!oldest)
                throw std::runtime_error("queue disk quota exhausted: current/next retained");
            for (const auto &h : oldest->history) {
                if (!std::filesystem::remove(h.path))
                    throw std::runtime_error("history eviction failed");
                disk -= h.bytes;
            }
            oldest->history.clear();
            oldest->evicted = true;
            fail(*oldest, std::make_exception_ptr(ItemCancelled("item history evicted; LMS re-render required")));
        }
    }
    void spill(ItemState &item, std::unique_lock<std::mutex> &lock) {
        // Snapshot RAM under the metadata lock, then encode/write without it.
        // The single writer owns producer; cancellation may still wake readers.
        auto snapshot = item.ram.front();
        lock.unlock();
        std::vector<uint8_t> flac;
        try {
            flac = compress(snapshot.bytes, item.descriptor.rate);
        } catch (...) {
            lock.lock();
            throw;
        }
        lock.lock();
        check(item);
        auto &r = item.ram.front();
        space(flac.size(), &item);
        const auto path = directory / (std::to_string(item.serial) + "-" + std::to_string(r.first) + ".flac");
        // FLAC is fully encoded in bounded temporary RAM before quota admission.
        // No WAV or raw PCM file is ever written.
        if (item.history.size() == item.history.capacity())
            item.history.reserve(item.history.capacity() ? item.history.capacity() * 2 : 16);
        HistoryChunk record{r.first, r.bytes.size() / frameBytes, path, flac.size()};
        lock.unlock();
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char *>(flac.data()), flac.size());
        file.close();
        if (!file) {
            lock.lock();
            std::filesystem::remove(path);
            throw std::runtime_error("history write failed");
        }
        lock.lock();
        try {
            check(item);
        } catch (...) {
            std::filesystem::remove(path);
            throw;
        }
        item.history.push_back(std::move(record));
        disk += flac.size();
        ram -= r.bytes.capacity();
        item.ram.pop_front();
    }
    void trimRam(size_t reserve, std::unique_lock<std::mutex> &lock) {
        while (reserve > config.ramBytes - ram) {
            std::shared_ptr<ItemState> oldest;
            for (const auto &pair : items)
                if (!pair.second->ram.empty() && (!oldest || pair.second->serial < oldest->serial))
                    oldest = pair.second;
            spill(*oldest, lock);
        }
    }
};
PackedSlot::PackedSlot(const std::shared_ptr<StoreState> &owner, std::string occurrence, unsigned bits)
    : store(owner), occurrence(std::move(occurrence)), bits(bits) {}
std::shared_ptr<const PackedFlac> PackedSlot::open() const {
    auto owner = store.lock();
    if (!owner) return {};
    std::lock_guard<std::mutex> lock(owner->mutex);
    return file;
}
void PackedSlot::setDistance(std::optional<size_t> value) {
    auto owner = store.lock();
    if (!owner) return;
    std::lock_guard<std::mutex> lock(owner->mutex);
    distance = value;
    owner->changed.notify_all();
}
Store::Store(const std::string &room, Config c) : state(std::make_shared<StoreState>()) {
    if (room.empty() || room == "." || room == ".." || room.find('/') != std::string::npos ||
        room.find('\0') != std::string::npos || c.ramBytes < frameBytes || !c.diskBytes)
        throw std::invalid_argument("invalid queue store configuration");
    state->config = std::move(c);
    state->directory = state->config.root / room;
    if (std::filesystem::is_symlink(state->config.root) || std::filesystem::is_symlink(state->directory))
        throw std::runtime_error("queue storage directory is a symlink");
    std::filesystem::create_directories(state->directory);
    std::filesystem::permissions(state->directory, std::filesystem::perms::owner_all);
    state->lockFd =
        open((state->directory / ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (state->lockFd < 0 || flock(state->lockFd, LOCK_EX | LOCK_NB))
        throw std::runtime_error("queue room store already open or unavailable");
    for (const auto &entry : std::filesystem::directory_iterator(state->directory))
        if (entry.path().filename() != ".lock")
            std::filesystem::remove_all(entry.path());
    if (state->config.packRows) packer = std::thread([this] { packRows(); });
}
void Store::packRows() {
    std::unique_lock<std::mutex> lock(state->mutex);
    struct Retry {
        std::weak_ptr<ItemState> item;
        unsigned bits;
        uint64_t allowance;
    };
    std::vector<Retry> retries;
    const auto budget = state->packedBytes;
    const auto allowance = [&] {
        const auto cap = state->config.diskBytes;
        uint64_t available = cap - std::min(cap, budget->load());
        for (const auto &entry : state->packedSlots)
            if (const auto slot = entry.lock(); slot && slot->distance && slot->file && slot->file.use_count() == 1)
                available += slot->file->size();
        return available;
    };
    const auto pack = [&](const std::shared_ptr<ItemState> &target, unsigned bits) {
        const auto index = bits == 16 ? 0 : 1;
        if (target->fault || state->stopped || (target->packedDepth && target->packedDepth != bits))
            return;
        const auto cap = state->config.diskBytes;
        const auto &description = target->descriptor;
        target->packStatus[index] = Item::PackStatus::Running;
        lock.unlock();
        std::shared_ptr<const PackedFlac> copy;
        PackFailure cause = PackFailure::Other;
        try {
            auto item = std::shared_ptr<Item>(new Item(state, target));
            auto reader = item->reader(44);
            auto data = PackedFlac::encode(state->directory, target->produced, description.rate, bits,
                [&](char *output, size_t size) { return reader.read(output, size); }, cap,
                [&](uint64_t length) {
                    return length <= cap - std::min(cap, budget->load()) || state->admitPacked(length);
                });
            const auto size = data->size();
            budget->fetch_add(size);
            copy = std::shared_ptr<const PackedFlac>(data.get(),
                [backing = data, budget, size](const PackedFlac *) mutable {
                    backing.reset();
                    budget->fetch_sub(size);
                });
        } catch (const std::exception &error) {
            const auto *packError = dynamic_cast<const PackError *>(&error);
            if (packError) cause = packError->cause;
            std::fprintf(stderr, "yeney: queue packed unavailable occurrence=%s bits=%u reason=%s cause=%s\n",
                description.occurrence.c_str(), bits, error.what(), packFailureReason(cause));
        }
        lock.lock();
        state->changed.notify_all();
        target->remakeRequested[index] = false;
        if (state->stopped || target->fault) return;
        if (copy) {
            try {
                auto slot = std::shared_ptr<PackedSlot>(new PackedSlot(state, description.occurrence, bits));
                state->packedSlots.emplace_back(slot);
                slot->distance = target->packedDistance;
                slot->file = std::move(copy);
                target->packed[index] = std::move(slot);
            } catch (const std::bad_alloc &) {
                target->packStatus[index] = Item::PackStatus::Refused;
                target->packFailure[index] = PackFailure::Other;
                return;
            }
            target->packedMs[index] = target->elapsedMs();
            target->packStatus[index] = Item::PackStatus::Ready;
        } else {
            target->packStatus[index] = Item::PackStatus::Refused;
            target->packFailure[index] = cause;
            if (cause == PackFailure::Allowance && !target->packAsked[index]) {
                try { retries.push_back({target, bits, allowance()}); }
                catch (const std::bad_alloc &) { }
            }
        }
    };
    while (!state->stopped) {
        if (!state->remakes.empty()) {
            const auto job = state->remakes.front();
            state->remakes.pop_front();
            if (auto target = job.first.lock()) pack(target, job.second);
            continue;
        }
        if (!state->packJobs.empty()) {
            auto target = state->packJobs.front().lock();
            state->packJobs.pop_front();
            if (!target || target->fault) continue;
            if (target->descriptor.bits == 16) pack(target, 16);
            pack(target, 24);
            continue;
        }
        bool attempted = false;
        for (auto i = retries.begin(); i != retries.end();) {
            auto target = i->item.lock();
            const auto index = i->bits == 16 ? 0 : 1;
            if (!target || target->fault || target->packAsked[index] ||
                (target->packedDepth && target->packedDepth != i->bits)) {
                i = retries.erase(i);
            } else if (allowance() > i->allowance) {
                const auto bits = i->bits;
                retries.erase(i);
                pack(target, bits);
                attempted = true;
                break;
            } else {
                ++i;
            }
        }
        if (attempted) continue;
        // A response may own the last reference after its route was retired.
        // Check for that release only while there is an allowance refusal.
        if (retries.empty()) state->changed.wait(lock);
        else state->changed.wait_for(lock, std::chrono::milliseconds(50));
    }
}
Store::~Store() {
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stopped = true;
        state->packJobs.clear();
        state->changed.notify_all();
    }
    if (state->verifier.joinable()) state->verifier.join();
    if (packer.joinable()) packer.join();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->lockFd >= 0) {
        close(state->lockFd);
        state->lockFd = -1;
    }
}
std::shared_ptr<Item> Store::create(Descriptor descriptor) {
    if (descriptor.occurrence.empty() || descriptor.occurrence.find('\0') != std::string::npos ||
        !descriptor.rate || descriptor.rate > 655350 || descriptor.channels != 2 ||
        (descriptor.bits != 24 && (descriptor.bits != 16 || descriptor.kind != PromiseKind::Exact)))
        throw std::invalid_argument("invalid item descriptor");
    if (descriptor.kind == PromiseKind::UpperBound && !descriptor.promisedFrames)
        throw std::invalid_argument("upper-bound item needs declared frames");
    if (descriptor.promisedFrames)
        wavLength(*descriptor.promisedFrames);
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto key = std::to_string(descriptor.generation) + ":" + descriptor.occurrence;
    if (state->items.count(key))
        throw std::invalid_argument("duplicate occurrence/generation");
    if (descriptor.kind == PromiseKind::UpperBound)
        state->config.diskBytes = std::max(state->config.diskBytes, state->config.estimatedDiskBytes);
    auto item = std::make_shared<ItemState>(std::move(descriptor), ++state->serial);
    state->items.emplace(key, item);
    return std::shared_ptr<Item>(new Item(state, item));
}
std::shared_ptr<Item> Store::publish(const std::shared_ptr<Item> &pending, uint64_t promised, PromiseKind kind) {
    wavLength(promised);
    std::lock_guard<std::mutex> writer(state->producer);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!pending || pending->store != state)
        throw std::invalid_argument("foreign pending item");
    auto &old = *pending->state;
    state->check(old);
    if (old.descriptor.promisedFrames || old.finished || old.produced > promised)
        throw std::invalid_argument("publication conflicts with produced frames");
    auto descriptor = old.descriptor;
    descriptor.promisedFrames = promised;
    if (descriptor.bits == 16 && kind != PromiseKind::Exact)
        throw std::invalid_argument("16-bit queue row requires an exact promise");
    descriptor.kind = kind;
    ++descriptor.generation;
    const auto key = std::to_string(descriptor.generation) + ":" + descriptor.occurrence;
    if (state->items.count(key))
        throw std::invalid_argument("duplicate publication generation");
    auto item = std::make_shared<ItemState>(descriptor, old.serial);
    item->produced = old.produced;
    item->ram = std::move(old.ram);
    item->history = std::move(old.history);
    item->protectedItem = old.protectedItem;
    item->preferredItem = old.preferredItem;
    old.fault = std::make_exception_ptr(PublicationSuperseded());
    state->items.emplace(key, item);
    state->changed.notify_all();
    return std::shared_ptr<Item>(new Item(state, item));
}
void Store::protect(const std::shared_ptr<Item> &current, const std::shared_ptr<Item> &next) {
    protect(std::vector<std::shared_ptr<Item>>{current, next});
}
void Store::protect(const std::vector<std::shared_ptr<Item>> &items,
                    const std::vector<std::shared_ptr<Item>> &preferred) {
    std::lock_guard<std::mutex> lock(state->mutex);
    for (const auto *group : {&items, &preferred})
        for (const auto &item : *group)
            if (item && item->store != state)
                throw std::invalid_argument("foreign protected item");
    for (auto &pair : state->items) {
        pair.second->protectedItem = false;
        pair.second->preferredItem = false;
    }
    for (const auto &item : items)
        if (item)
            item->state->protectedItem = true;
    for (const auto &item : preferred)
        if (item)
            item->state->preferredItem = true;
}
std::optional<yeney::EncodedSpool> Store::reserveEncoded(bool enabled) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->encodedReserved = 0;
    if (!enabled) return std::nullopt;
    state->config.diskBytes = std::max(state->config.diskBytes,state->config.estimatedDiskBytes);
    const auto bytes = std::min<uint64_t>(state->config.diskBytes / 2,UINT32_MAX-65536ull);
    if (!bytes) throw std::runtime_error("queue disk quota cannot reserve encoded input");
    return yeney::EncodedSpool{state->directory.string(),bytes,[held=state](uint64_t allocated) {
        std::lock_guard<std::mutex> lock(held->mutex);
        if (held->stopped) throw std::runtime_error("encoded spool store closed");
        if (allocated > held->encodedReserved) held->space(allocated-held->encodedReserved,nullptr);
        held->encodedReserved = allocated;
    }};
}
uint64_t Store::diskBytes() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->disk + state->encodedReserved;
}
size_t Store::ramBytes() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->ram;
}
Item::Item(std::shared_ptr<StoreState> s, std::shared_ptr<ItemState> i)
    : store(std::move(s)), state(std::move(i)) {}
std::shared_ptr<Item> Item::retainAudio(const std::shared_ptr<Item> &item) {
    if (!item) return {};
    struct Lease {
        std::shared_ptr<Item> owner;
        std::shared_ptr<StoreState> store;
        std::shared_ptr<ItemState> state;
        bool active = false;
        ~Lease() {
            if (!active) return;
            std::lock_guard<std::mutex> lock(store->mutex);
            --state->responses;
            store->changed.notify_all();
        }
    };
    auto lease = std::make_shared<Lease>();
    lease->owner = item;
    lease->store = item->store;
    lease->state = item->state;
    std::lock_guard<std::mutex> lock(item->store->mutex);
    if (item->state->evicted) return {};
    item->store->check(*item->state);
    ++item->state->responses;
    lease->active = true;
    return std::shared_ptr<Item>(lease, item.get());
}
const Descriptor &Item::descriptor() const { return state->descriptor; }
std::string Item::room() const { return store->directory.filename().string(); }
std::optional<uint64_t> Item::contentLength() const {
    std::lock_guard<std::mutex> lock(store->mutex);
    store->check(*state);
    if (state->descriptor.promisedFrames)
        return wavLength(*state->descriptor.promisedFrames);
    return state->finished ? std::optional<uint64_t>(wavLength(state->produced)) : std::nullopt;
}
Item::WireState Item::wireState(unsigned bits, bool firstRequest) const {
    std::lock_guard<std::mutex> lock(store->mutex);
    const auto index = bits == 16 ? 0 : 1;
    const auto &slot = state->packed[index];
    if (firstRequest) state->packAsked[index] = true;
    return {slot ? slot->file : nullptr, slot, state->producedMs >= 0, state->packStatus[index],
            state->packFailure[index], state->producedMs, state->packedMs[index]};
}
void Item::setPackedDepth(unsigned bits) {
    const auto &description = state->descriptor;
    if (bits != 24 && (bits != 16 || description.bits != 16)) return;
    std::lock_guard<std::mutex> lock(store->mutex);
    // A previously published depth may still have another address.
    if (state->packStatus[0] != PackStatus::Waiting || state->packStatus[1] != PackStatus::Waiting ||
        (state->packedDepth && state->packedDepth != bits) || state->packAsked[bits == 16 ? 1 : 0])
        return;
    state->packedDepth = bits;
}
void Item::setPackedDistance(std::optional<size_t> distance) {
    std::lock_guard<std::mutex> lock(store->mutex);
    state->packedDistance = distance;
    for (auto &slot : state->packed)
        if (slot) slot->distance = distance;
    store->changed.notify_all();
}

std::shared_ptr<const PackedFlac> Item::waitForPacked(unsigned bits,
        std::chrono::steady_clock::time_point deadline, const std::function<bool()> &cancelled) {
    const auto index = bits == 16 ? 0 : 1;
    std::unique_lock<std::mutex> lock(store->mutex);
    while (!store->stopped && !state->fault && !cancelled()) {
        const auto &slot = state->packed[index];
        if (slot && slot->file) return slot->file;
        if (std::chrono::steady_clock::now() >= deadline || state->packStatus[index] == PackStatus::Refused)
            return {};
        if (slot && state->packStatus[index] != PackStatus::Running && !state->remakeRequested[index]) {
            store->remakes.emplace_back(state, bits);
            state->remakeRequested[index] = true;
            store->changed.notify_all();
        }
        store->changed.wait_until(lock, std::min(deadline,
            std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
    }
    return {};
}
bool Item::finished() const {
    std::lock_guard<std::mutex> lock(store->mutex);
    store->check(*state);
    return state->finished;
}
uint64_t Item::producedFrames() const {
    std::lock_guard<std::mutex> lock(store->mutex);
    return state->produced;
}
void Item::append(const yeney::Frame *frames, size_t count, bool processed) {
    std::lock_guard<std::mutex> writer(store->producer);
    std::unique_lock<std::mutex> lock(store->mutex);
    store->check(*state);
    if (state->finished || (!frames && count))
        throw std::invalid_argument("invalid item append");
    state->parked = false;
    try {
        if (count && state->descriptor.bits == 16) {
            if (processed)
                throw SampleDepthFault("16-bit queue row received processed PCM");
            for (size_t i = 0; i < count; ++i) {
                if ((uint32_t(frames[i].left) | uint32_t(frames[i].right)) & 0xffff)
                    throw SampleDepthFault("16-bit queue row contains a non-zero low byte");
            }
        }
        if (count > UINT64_MAX - state->produced)
            throw std::overflow_error("frame count overflow");
        auto actual = state->produced + count;
        if (state->descriptor.promisedFrames && actual > *state->descriptor.promisedFrames)
            throw LengthFault(*state->descriptor.promisedFrames, actual);
        wavLength(actual);
        PcmDither unused;
        while (count) {
            const size_t allocation = std::min(chunkFrames, store->config.ramBytes / frameBytes) * frameBytes;
            if (state->ram.empty() || state->ram.back().bytes.size() == allocation) {
                store->trimRam(allocation, lock);
                RamChunk chunk{state->produced, {}};
                chunk.bytes.reserve(allocation);
                state->ram.push_back(std::move(chunk));
                store->ram += state->ram.back().bytes.capacity();
            }
            auto &bytes = state->ram.back().bytes;
            const size_t n = std::min(count, (bytes.capacity() - bytes.size()) / frameBytes);
            const auto base = bytes.size();
            bytes.resize(base + n * frameBytes);
            for (size_t i = 0; i < n; ++i) {
                packSonosSample(bytes.data() + base + i * 6, frames[i].left, 3, processed, unused);
                packSonosSample(bytes.data() + base + i * 6 + 3, frames[i].right, 3, processed, unused);
            }
            state->produced += n;
            count -= n;
            frames += n;
        }
    } catch (...) {
        store->fail(*state, std::current_exception());
        throw;
    }
    store->changed.notify_all();
}
// Completion and HTTP close can occur in either order.
void Item::verify(std::shared_ptr<ReaderProof> proof) const noexcept {
    try {
        std::lock_guard<std::mutex> lock(store->mutex);
        if (store->stopped || state->fault || state->interrupted) return;
        if (!store->verifier.joinable())
            store->verifier = std::thread([owner=store] { owner->verifyRows(owner); });
        state->pending.push_back(std::move(proof));
        if (state->finished) store->schedule(state);
    } catch (const std::exception &) {
        // Failure to start a diagnostic leaves the result unknown.
    }
}

void Item::finish() {
    std::lock_guard<std::mutex> writer(store->producer);
    std::unique_lock<std::mutex> lock(store->mutex);
    store->check(*state);
    if (state->finished)
        return;
    try {
        if (state->descriptor.kind == PromiseKind::Exact && state->descriptor.promisedFrames &&
            state->produced != *state->descriptor.promisedFrames)
            throw LengthFault(*state->descriptor.promisedFrames, state->produced);
        while (!state->ram.empty())
            store->spill(*state, lock);
        state->finished = true;
        state->producedMs = state->elapsedMs();
        if (!state->pending.empty()) store->schedule(state);
        std::printf("yeney: queue row complete occurrence=%s frames=%llu produced_ms=%lld\n",
                    state->descriptor.occurrence.c_str(), static_cast<unsigned long long>(state->produced),
                    static_cast<long long>(state->producedMs));
        if (store->config.packRows && state->descriptor.kind == PromiseKind::Exact &&
            state->descriptor.promisedFrames && FlacLayout::supportsRate(state->descriptor.rate)) {
            try { store->packJobs.emplace_back(state); }
            catch (const std::bad_alloc &) {
                state->packStatus.fill(PackStatus::Refused);
                std::fprintf(stderr, "yeney: queue packed unavailable occurrence=%s bits=%u reason=job allocation failed cause=other\n",
                    state->descriptor.occurrence.c_str(), state->descriptor.bits);
            }
        } else {
            state->packStatus.fill(PackStatus::Refused);
        }
    } catch (...) {
        store->fail(*state, std::current_exception());
        throw;
    }
    store->changed.notify_all();
}
void Item::park() {
    std::lock_guard<std::mutex> lock(store->mutex);
    if (!state->fault) state->parked = true;
}
void Item::interrupt() {
    std::lock_guard<std::mutex> writer(store->producer);
    std::unique_lock<std::mutex> lock(store->mutex);
    store->check(*state);
    if (state->finished) return;
    while (!state->ram.empty()) store->spill(*state, lock);
    state->pending.clear();
    state->interrupted = true;
    state->finished = true;
    store->changed.notify_all();
}
void Item::cancel(const std::string &reason) {
    std::lock_guard<std::mutex> lock(store->mutex);
    if (!state->fault)
        store->fail(*state, std::make_exception_ptr(ItemCancelled(reason)));
}
void Item::releaseAudio() {
    std::lock_guard<std::mutex> lock(store->mutex);
    store->fail(*state, std::make_exception_ptr(ItemCancelled("item left queue window")));
    while (!state->history.empty()) {
        const auto &chunk = state->history.back();
        std::filesystem::remove(chunk.path);
        store->disk -= chunk.bytes;
        state->history.pop_back();
    }
    state->protectedItem = false;
    state->preferredItem = false;
}
bool Item::evicted() const {
    std::lock_guard<std::mutex> lock(store->mutex);
    return state->evicted;
}
Reader Item::reader(uint64_t pos) const { return Reader(store, state, pos); }
Reader::Reader(std::shared_ptr<StoreState> s, std::shared_ptr<ItemState> i, uint64_t pos)
    : store(std::move(s)), state(std::move(i)), offset(pos) {}
size_t Reader::read(char *output, size_t capacity, std::chrono::milliseconds timeout) {
    if (!capacity)
        return 0;
    if (!output)
        throw std::invalid_argument("null read buffer");
    std::unique_lock<std::mutex> lock(store->mutex);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        store->check(*state);
        auto frames = state->descriptor.promisedFrames;
        if (!frames && state->finished)
            frames = state->produced;
        if (frames) {
            const auto length = wavLength(*frames);
            if (offset > length)
                throw std::out_of_range("range beyond item");
            if (offset == length)
                return 0;
            if (offset < 44) {
                const auto h = wavHeader(state->descriptor.rate, *frames);
                const auto n = std::min<uint64_t>(capacity, 44 - offset);
                std::memcpy(output, h.data() + offset, n);
                offset += n;
                return n;
            }
            const uint64_t pcmOffset = offset - 44;
            if (state->interrupted && pcmOffset >= state->produced * frameBytes)
                throw ItemCancelled("LMS interrupted production; retained prefix only");
            if (state->finished && state->descriptor.kind == PromiseKind::UpperBound &&
                pcmOffset >= state->produced * frameBytes)
                return 0;
            if (pcmOffset < state->produced * frameBytes) {
                auto history =
                    std::upper_bound(state->history.begin(), state->history.end(), pcmOffset / frameBytes,
                                     [](uint64_t frame, const HistoryChunk &h) { return frame < h.first; });
                if (history != state->history.begin()) {
                    const auto h = *--history;
                    if (pcmOffset < (h.first + h.frames) * frameBytes) {
                        if (decodedFirst != h.first) {
                            try {
                                // Open while indexed; an open inode survives concurrent
                                // eviction.
                                FILE *file = fopen(h.path.c_str(), "rb");
                                if (!file)
                                    throw std::runtime_error("history FLAC open failed");
                                const auto frames = h.frames;
                                lock.unlock();
                                try {
                                    decodedChunk = decompress(file, frames, state->descriptor.rate);
                                } catch (...) {
                                    lock.lock();
                                    throw;
                                }
                                lock.lock();
                                store->check(*state);
                            } catch (...) {
                                if (!diagnostic) store->fail(*state, std::current_exception());
                                throw;
                            }
                            decodedFirst = h.first;
                        }
                        const auto start = pcmOffset - h.first * frameBytes;
                        const auto n = std::min<uint64_t>(capacity, decodedChunk.size() - start);
                        std::memcpy(output, decodedChunk.data() + start, n);
                        offset += n;
                        return n;
                    }
                }
                for (const auto &r : state->ram) {
                    if (pcmOffset >= r.first * frameBytes &&
                        pcmOffset < r.first * frameBytes + r.bytes.size()) {
                        const auto start = pcmOffset - r.first * frameBytes;
                        const auto n = std::min<uint64_t>(capacity, r.bytes.size() - start);
                        std::memcpy(output, r.bytes.data() + start, n);
                        offset += n;
                        return n;
                    }
                }
                throw std::runtime_error("missing produced history");
            }
        }
        if (store->changed.wait_until(lock, deadline) == std::cv_status::timeout) {
            store->check(*state);
            throw ReadTimeout();
        }
    }
}
} // namespace queue_audio
