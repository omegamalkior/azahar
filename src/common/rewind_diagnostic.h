#pragma once
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <cstdint>

// Optional companion to AZAHAR_REWIND_TEST. Only a parent-provided, bounded
// in-memory trace can enable this mode. Never open a sound device in this mode.
namespace RewindDiagnostic {
inline bool Enabled() {
    static const bool on = std::getenv("AZAHAR_REWIND_TEST") &&
                           std::getenv("AZAHAR_REWIND_QA");
    return on;
}
inline bool VirtualOnly() {
    static const bool active = Enabled() || std::getenv("AZAHAR_NO_DEVICES");
    return active;
}
unsigned char* Buffer();
inline void Emit(unsigned int tag, std::uint64_t index = 0, const void* data = nullptr,
                 unsigned int bytes = 0) {
    if (!Enabled()) return;
    static std::mutex guard;
    std::scoped_lock lock{guard};
    auto* base = Buffer();
    auto& pos = *reinterpret_cast<unsigned int*>(base);
    if (pos < 64 || bytes > (1u<<22) || pos > (64u<<20) - 24 - bytes)
        std::_Exit(76);
    const auto when = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    auto* out = base + pos;
    std::memcpy(out, &tag, 4);
    std::memcpy(out+4, &bytes, 4);
    std::memcpy(out+8, &when, 8);
    std::memcpy(out+16, &index, 8);
    if (bytes) std::memcpy(out+24, data, bytes);
    pos += 24 + bytes;
}
}
