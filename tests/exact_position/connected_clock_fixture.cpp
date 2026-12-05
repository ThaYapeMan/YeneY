// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <dlfcn.h>

namespace {
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

struct Configuration {
    const char *control = std::getenv("SEEKPOS_CLOCK_CONTROL");
    uintptr_t begin = address("SEEKPOS_CLOCK_BEGIN");
    uintptr_t end = address("SEEKPOS_CLOCK_END");

    static uintptr_t address(const char *variable) {
        const auto text = std::getenv(variable);
        return text ? std::strtoull(text, nullptr, 16) : 0;
    }
};

char request(const char *path) {
    auto *file = std::fopen(path, "r");
    if (!file) return 0;
    const auto value = std::fgetc(file);
    std::fclose(file);
    return value == EOF ? 0 : char(value);
}
}

Clock::time_point testClock() noexcept asm("_ZNSt6chrono3_V212steady_clock3nowEv");
Clock::time_point testClock() noexcept {
    using Now = decltype(&Clock::now);
    static const auto real = reinterpret_cast<Now>(
        dlsym(RTLD_NEXT, "_ZNSt6chrono3_V212steady_clock3nowEv"));
    const auto value = real();
    static const Configuration config;
    if (!config.control) return value;
    const auto caller = __builtin_return_address(0);
    Dl_info info{};
    if (!dladdr(caller, &info)) return value;
    const auto offset = uintptr_t(caller) - uintptr_t(info.dli_fbase);
    if (offset < config.begin || offset >= config.end) return value;

    static Clock::time_point first;
    static bool sampledFirst = false, presentedDuplicate = false;
    const auto stage = request(config.control);
    if (stage == 'A' && !sampledFirst) {
        sampledFirst = true;
        first = value;
        std::fprintf(stderr, "clock fixture A first_sample_ms=%u\n", unsigned(
            std::chrono::duration_cast<Milliseconds>(first.time_since_epoch()).count()));
    } else if (stage == 'B' && sampledFirst && !presentedDuplicate) {
        presentedDuplicate = true;
        std::fprintf(stderr, "clock fixture B first_sample_ms=%u\n", unsigned(
            std::chrono::duration_cast<Milliseconds>(first.time_since_epoch()).count()));
        return first;
    }
    return value;
}
