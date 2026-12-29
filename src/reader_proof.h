// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "flac_writer.h"
#include <memory>
#include <openssl/evp.h>
#include <string>

namespace queue_audio {
class Reader;

// One digest per response and one per block locate a mismatch without retaining audio.
class ReaderProof {
    using Digest = std::array<unsigned char, 32>;
    using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    static Context begin();
    static Digest digest(EVP_MD_CTX *);
    std::string occurrence;
    FlacLayout layout;
    uint64_t first, last, start, bytes = 0;
    Context total, block;
    std::vector<Digest> hashes;
    bool reported = false;
    void report(const char *, uint64_t = UINT64_MAX);
public:
    ReaderProof(std::string, const FlacLayout &, uint64_t, uint64_t);
    ~ReaderProof();
    void sent(uint64_t, const char *, size_t);
    uint64_t pcmOffset() const { return 44 + first * FlacLayout::blockSize * 6; }
    void compare(Reader &);
};
}
