// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>

namespace queue_audio {
enum class PackFailure { Allowance, DiskWrite, EncoderCheck, Other };
const char *packFailureReason(PackFailure);

class PackError : public std::runtime_error {
public:
    const PackFailure cause;
    PackError(PackFailure cause, const char *detail) : std::runtime_error(detail), cause(cause) {}
};

struct PackedIdentity {
    uint64_t size;
    std::array<unsigned char, 32> sha256;
    bool operator==(const PackedIdentity &other) const {
        return size == other.size && sha256 == other.sha256;
    }
};

class PackedFlac {
    struct CloseFile {
        void operator()(FILE *file) const { std::fclose(file); }
    };
    std::unique_ptr<FILE, CloseFile> file;
    std::vector<uint64_t> offsets;
    PackedIdentity entity{};
    explicit PackedFlac(FILE *file) : file(file) {}

public:
    using AdmitBytes = std::function<bool(uint64_t)>;
    using ReadPcm = std::function<size_t(char *, size_t)>;
    static std::shared_ptr<const PackedFlac> encode(const std::filesystem::path &, uint64_t samples,
                                                  unsigned rate, unsigned bits, const ReadPcm &, uint64_t limit,
                                                  const AdmitBytes & = {});
    const PackedIdentity &identity() const { return entity; }
    uint64_t size() const { return entity.size; }
    uint64_t offset(size_t index) const { return offsets.at(index); }
    size_t frames() const { return offsets.size() - 1; }
    size_t read(uint64_t offset, char *, size_t) const;
};
}
