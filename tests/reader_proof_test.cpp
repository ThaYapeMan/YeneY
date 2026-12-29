// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "reader_proof.h"
#include "queue_item_store.h"
#include <cassert>
#include <ctime>
#include <iostream>

using namespace queue_audio;

// Start and end inside frames, split sends and change one transmitted byte only.
static std::shared_ptr<ReaderProof> response(const FlacLayout &layout, bool corrupt) {
    auto proof = std::make_shared<ReaderProof>("1", layout, 3, layout.offset(3)+29);
    std::array<char, FlacLayout::blockSize*6> silence{};
    for (unsigned k = 3; k < 67; ++k) {
        auto frame = layout.frame(k, silence.data());
        if (corrupt && k == 35) frame[80] ^= 1;
        const auto skip = k == 3 ? 29 : 0;
        const auto end = frame.size() - (k == 66 ? 21 : 0);
        proof->sent(k, frame.data()+skip, 47);
        proof->sent(k, frame.data()+skip+47, end-skip-47);
    }
    return proof;
}

// The weak pointer expires only after the worker has released its result.
static void awaitComparison(std::weak_ptr<ReaderProof> proof) {
    const auto until = std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!proof.expired() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(proof.expired());
}

int main(int argc, char **argv) {
    assert(argc == 3);
    Config config;
    config.root = argv[1];
    Store store("Study", config);
    constexpr unsigned samples = 70 * FlacLayout::blockSize;
    FlacLayout layout(samples, 48000);
    auto item = store.create({"1", 48000, samples, 1});
    std::vector<yeney::Frame> zeros(samples);
    item->append(zeros.data(), samples, false);
    const std::string mode(argv[2]);
    const auto start = std::clock();
    auto proof = response(layout, mode == "corrupt");
    std::weak_ptr<ReaderProof> pending = proof;
    if (mode == "corrupt") item->finish();
    item->verify(std::move(proof));
    if (mode == "release") item->releaseAudio();
    if (mode == "correct") item->finish();
    awaitComparison(pending);
    std::cout << "CPU_us=" << 1000000.0*(std::clock()-start)/CLOCKS_PER_SEC << std::endl;
}
