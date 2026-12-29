// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "reader_proof.h"
#include "queue_item_store.h"
#include <cstdio>

namespace queue_audio {
// Hash only bytes accepted by the HTTP writer, including partial boundary frames.
ReaderProof::Context ReaderProof::begin() {
    Context ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || !EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr))
        throw std::runtime_error("reader digest unavailable");
    return ctx;
}

ReaderProof::Digest ReaderProof::digest(EVP_MD_CTX *ctx) {
    Digest result;
    if (!EVP_DigestFinal_ex(ctx, result.data(), nullptr))
        throw std::runtime_error("reader digest failed");
    return result;
}

ReaderProof::ReaderProof(std::string id, const FlacLayout &format, uint64_t index, uint64_t offset)
    : occurrence(std::move(id)), layout(format), first(index), last(index),
      start(std::max<uint64_t>(offset, FlacLayout::headerSize)), total(begin()), block(begin()) {}

void ReaderProof::sent(uint64_t index, const char *data, size_t count) {
    if (index != last) {
        hashes.push_back(digest(block.get()));
        block = begin();
        last = index;
    }
    if (!EVP_DigestUpdate(total.get(), data, count) || !EVP_DigestUpdate(block.get(), data, count))
        throw std::runtime_error("reader digest failed");
    bytes += count;
}

// Recreate the same wire format from stored 24-bit PCM, never from the seek decoder.
void ReaderProof::compare(Reader &reader) {
    if (!bytes) return;
    hashes.push_back(digest(block.get()));
    auto stored = begin();
    uint64_t mismatch = UINT64_MAX;
    for (auto k = first; k <= last; ++k) {
        std::array<char, FlacLayout::blockSize * 6> pcm;
        const auto need = layout.frameSamples(k) * 6;
        for (size_t used = 0; used < need;) {
            const auto n = reader.read(pcm.data()+used, need-used);
            if (!n) return;
            used += n;
        }
        const auto frame = layout.frame(k, pcm.data());
        const auto skip = k == first ? start - layout.offset(k) : 0;
        const auto count = std::min<uint64_t>(frame.size(), start+bytes-layout.offset(k)) - skip;
        auto part = begin();
        if (!EVP_DigestUpdate(stored.get(), frame.data()+skip, count) ||
            !EVP_DigestUpdate(part.get(), frame.data()+skip, count)) return;
        if (digest(part.get()) != hashes[k-first] && mismatch == UINT64_MAX) mismatch = k;
    }
    report(digest(total.get()) == digest(stored.get()) ? "1" : "0", mismatch);
}

// Releasing an incomplete item also releases each pending proof exactly once.
ReaderProof::~ReaderProof() {
    if (!reported) report("unknown");
}

void ReaderProof::report(const char *equal, uint64_t mismatch) {
    reported = true;
    const auto detail = mismatch == UINT64_MAX ? "" : " first_differing_block="+std::to_string(mismatch);
    std::printf("yeney: queue reader comparison occurrence=%s first=%llu last=%llu bytes=%llu equal=%s%s\n",
                occurrence.c_str(), (unsigned long long)first, (unsigned long long)last,
                (unsigned long long)bytes, equal, detail.c_str());
}
}
