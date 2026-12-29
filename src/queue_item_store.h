// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "third_party/yeney-core/core/sink.h"
#include "second_source.h"
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#include "packed_flac.h"

namespace queue_audio {
enum class PromiseKind { Exact, UpperBound };
constexpr unsigned remoteMarginSeconds = 5;
struct Descriptor {
    std::string occurrence;
    uint32_t rate;
    std::optional<uint64_t> promisedFrames; // Exact or UpperBound; nullopt: sealed publication
    uint64_t generation;
    unsigned channels = 2, bits = 24; // Wire depth for exact FLAC; retained PCM stays 24-bit.
    PromiseKind kind = PromiseKind::Exact;
    uint32_t gain = 0;
    bool mixed = false;
    std::shared_ptr<SecondSource> second{};
    const char *secondReason = "not-native-flac";
};
struct PublicationSuperseded : std::runtime_error {
    PublicationSuperseded() : std::runtime_error("pending item superseded by publication") {}
};
struct ItemCancelled : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct LengthFault : std::runtime_error {
    const uint64_t expected, actual;
    LengthFault(uint64_t expected, uint64_t actual);
};
struct SampleDepthFault : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct ReadTimeout : std::runtime_error {
    ReadTimeout() : std::runtime_error("item read timeout") {}
};
struct Config {
    std::filesystem::path root = "/var/lib/yeney/queue";
    size_t ramBytes = 8 * 1024 * 1024;
    uint64_t diskBytes = 256ull * 1024 * 1024;
    uint64_t estimatedDiskBytes = 8ull * 1024 * 1024 * 1024;
    bool packRows = false;
    static Config environment(); // YENEY_QUEUE_DISK_MIB; invalid values fail
};
struct StoreState;
struct ItemState;
class ReaderProof;
class Reader;
// The URL can retain this slot after quota admission drops its file.
// A response retains the file separately, so it cannot be reclaimed mid-read.
class PackedSlot {
    friend struct StoreState;
    friend class Store;
    friend class Item;
    const std::weak_ptr<StoreState> store;
    const std::string occurrence;
    const unsigned bits;
    std::shared_ptr<const PackedFlac> file;
    std::optional<size_t> distance;
    PackedSlot(const std::shared_ptr<StoreState> &, std::string, unsigned);
public:
    std::shared_ptr<const PackedFlac> open() const;
    void setDistance(std::optional<size_t>);
};
class Item {
    friend class Store;
    friend class Reader;
    std::shared_ptr<StoreState> store;
    std::shared_ptr<ItemState> state;
    Item(std::shared_ptr<StoreState>, std::shared_ptr<ItemState>);

public:
    const Descriptor &descriptor() const;
    std::string room() const;
    std::optional<uint64_t> contentLength() const;
    uint64_t producedFrames() const;
    bool finished() const;
    bool evicted() const;
    enum class PackStatus { Waiting, Running, Ready, Refused };
    struct WireState {
        std::shared_ptr<const PackedFlac> copy;
        std::shared_ptr<PackedSlot> slot;
        bool produced;
        PackStatus status;
        PackFailure failure;
        int64_t producedMs, packedMs;
    };
    WireState wireState(unsigned bits, bool firstRequest = false) const;
    void setPackedDepth(unsigned bits);
    void setPackedDistance(std::optional<size_t>);
    std::shared_ptr<const PackedFlac> waitForPacked(unsigned, std::chrono::steady_clock::time_point,
                                                    const std::function<bool()> &);
    std::shared_ptr<const PackedFlac> packed(unsigned bits) const { return wireState(bits).copy; }
    // Hold already admitted audio for one HTTP response. Automatic quota
    // eviction still applies to other history; explicit cancellation wins.
    static std::shared_ptr<Item> retainAudio(const std::shared_ptr<Item> &);
    void verify(std::shared_ptr<ReaderProof>) const noexcept;
    void append(const yeney::Frame *, size_t count, bool processed);
    void finish(); // Exact requires count; UpperBound permits short EOF; pending seals
    void interrupt(); // Retain produced audio; unavailable suffix still fails.
    void park(); // Producer stopped; retained prefix may be reused or evicted.
    void cancel(const std::string &reason = "cancelled");
    void releaseAudio(); // invalidate readers and release RAM/disk immediately
    Reader reader(uint64_t byteOffset = 0) const;
};
class Reader {
    friend class Item;
    friend struct StoreState;
    bool diagnostic = false;
    std::shared_ptr<StoreState> store;
    std::shared_ptr<ItemState> state;
    uint64_t offset;
    uint64_t decodedFirst = UINT64_MAX;
    std::vector<char> decodedChunk; // bounded 4096-frame per-reader decode scratch
    Reader(std::shared_ptr<StoreState>, std::shared_ptr<ItemState>, uint64_t);

public:
    uint64_t position() const { return offset; }
    // Partial reads are allowed. Future ranges wait; with nonzero capacity,
    // 0 means entity EOF only.
    // Cancellation, eviction, length faults and timeout throw, never fake EOF.
    size_t read(char *, size_t capacity, std::chrono::milliseconds timeout = std::chrono::seconds(15));
};
class Store {
    std::shared_ptr<StoreState> state;
    std::thread packer;
    void packRows();

public:
    explicit Store(const std::string &room, Config config = Config::environment());
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    std::shared_ptr<Item> create(Descriptor);
    std::shared_ptr<Item> publish(const std::shared_ptr<Item> &, uint64_t promisedFrames, PromiseKind kind = PromiseKind::Exact);
    void protect(const std::shared_ptr<Item> &current, const std::shared_ptr<Item> &next);
    void protect(const std::vector<std::shared_ptr<Item>> &items,
                 const std::vector<std::shared_ptr<Item>> &preferred = {});
    std::optional<yeney::EncodedSpool> reserveEncoded(bool enabled);
    uint64_t diskBytes() const;
    size_t ramBytes() const;
};
} // namespace queue_audio
