// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <atomic>
#include <utility>
#include <vector>
#include "common/common_types.h"

namespace Core::RewindMem {

// Valid for the duration of one synchronous save. Neither byte vector can be
// modified while the guest is frozen. Do not reuse a result across snapshots.
class ImageComparison {
    using Bytes = std::vector<u8>;

public:
    ImageComparison(const Bytes* program, const Bytes* saved)
        : source(program), reference(saved), previous(std::exchange(active, this)) {}
    ~ImageComparison() {
        active = previous;
    }
    ImageComparison(const ImageComparison&) = delete;
    ImageComparison& operator=(const ImageComparison&) = delete;

    void Compare() {
        if (source && reference && *source == *reference) {
            equal.store(true, std::memory_order_release);
        }
    }

    static bool Verified(const Bytes& program, const Bytes& saved) {
        return active && active->source == &program && active->reference == &saved &&
               active->equal.load(std::memory_order_acquire);
    }

private:
    const Bytes* const source;
    const Bytes* const reference;
    const ImageComparison* const previous;
    std::atomic_bool equal{false};
    inline static thread_local const ImageComparison* active = nullptr;
};

} // namespace Core::RewindMem
