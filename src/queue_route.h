// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_item_store.h"
#include "queue_format.h"
#include "upnp/stream_server.h"
#include <map>
#include <functional>
#include <mutex>
namespace queue_audio {
// One instance belongs to one room and one process session. Readers retain
// immutable assets independently; revoking an epoch prevents new readers.
class Route {
    struct State;
    std::shared_ptr<State> state;
    static bool serve(const std::shared_ptr<State> &, upnp::StreamRequest &);

public:
    using Resolver = std::function<std::shared_ptr<Item>(upnp::StreamRequest &)>;
    Route(std::string room, std::string session, Format = queueFormat());
    void registerWith(upnp::StreamServer &, std::string speakerAddress = {}, std::function<void()> activity = {});
    std::string publish(const std::string &room, uint64_t epoch, uint64_t revision,
                        const std::shared_ptr<Item> &, Resolver = {});
    // A deferred row supplies retained audio for an audio lookup and for its resolver.
    using Ready = std::function<std::shared_ptr<Item>(bool audio)>;
    using PackedMismatch = std::function<void()>;
    std::string publishDeferred(uint64_t epoch, const std::string &identity, Resolver, Ready = {},
                                PromiseKind = PromiseKind::Exact, unsigned bits = 24, unsigned rate = 0, PackedMismatch = {});
    Format formatFor(PromiseKind, unsigned rate) const;
    bool flacEnabled() const;
    bool canPack(Format rowFormat) const;
    unsigned bitsFor(const Descriptor &) const;
    void revoke(uint64_t epoch);
    void retain(const std::string &uri, bool uncertainOrigin);
    void retire(const std::string &uri);
    void setPackedDistance(const std::string &uri, const std::shared_ptr<Item> &, std::optional<size_t>);
    bool serve(upnp::StreamRequest &);
};
} // namespace queue_audio
