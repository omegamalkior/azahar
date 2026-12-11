// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Local change (2026-12-11): rewind. See rewind.h.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/perf_stats.h"
#include "core/rewind.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Core {

namespace RewindMem {

bool skip_fcram_on_save = false;
bool compact_archive = false;
const u8* fcram_load_source = nullptr;

constexpr std::size_t PageSize = 4096;

u8* AllocTracked(std::size_t size) {
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                           PAGE_READWRITE);
    if (!p) {
        p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!p) {
        throw std::bad_alloc();
    }
    return static_cast<u8*>(p);
#else
    return new u8[size]();
#endif
}

void FreeTracked(u8* ptr) {
    if (!ptr) {
        return;
    }
#ifdef _WIN32
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    delete[] ptr;
#endif
}

bool TakeDirtyPages(u8* base, std::size_t size, std::vector<u32>& pages) {
    pages.clear();
#ifdef _WIN32
    static std::vector<void*> addrs;
    addrs.resize(size / PageSize);
    ULONG_PTR count = addrs.size();
    ULONG granularity = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, base, size, addrs.data(), &count, &granularity) !=
            0 ||
        granularity != PageSize) {
        return false;
    }
    pages.reserve(count);
    for (ULONG_PTR i = 0; i < count; i++) {
        pages.push_back(
            static_cast<u32>((static_cast<u8*>(addrs[i]) - base) / static_cast<ptrdiff_t>(PageSize)));
    }
    return true;
#else
    return false;
#endif
}

} // namespace RewindMem

using Clock = std::chrono::steady_clock;
using RewindMem::PageSize;
constexpr std::size_t FcramSize = Memory::FCRAM_N3DS_SIZE;

static double Ms(Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

Rewind::Rewind(System& system_) : system{system_}, created{Clock::now()} {
    if (const char* p = std::getenv("AZAHAR_PACING_LOG"); p && *p && *p != '0') {
        pacing_log = true;
    }
    if (const char* t = std::getenv("AZAHAR_REWIND_TEST"); t && *t) {
        double a = -1, b = 0, c = 0;
        if (std::sscanf(t, "%lf,%lf,%lf", &a, &b, &c) >= 2) {
            test_start = a;
            test_hold = b;
            test_every = c;
            LOG_INFO(Core, "Rewind test hook: hold at {} s for {} s, every {} s", a, b, c);
        }
    }
    worker = std::thread([this] { WorkerLoop(); });
}

Rewind::~Rewind() {
    {
        std::scoped_lock lock{queue_mutex};
        stop_worker = true;
    }
    queue_cv.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
}

void Rewind::WorkerLoop() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock{queue_mutex};
            queue_cv.wait(lock, [this] { return stop_worker || !jobs.empty(); });
            if (stop_worker && jobs.empty()) {
                return;
            }
            job = std::move(jobs.front());
            jobs.pop_front();
            busy = true;
        }
        job();
        {
            std::scoped_lock lock{queue_mutex};
            busy = false;
        }
        idle_cv.notify_all();
    }
}

void Rewind::Enqueue(std::function<void()> job) {
    {
        std::scoped_lock lock{queue_mutex};
        jobs.push_back(std::move(job));
    }
    queue_cv.notify_one();
}

void Rewind::WaitIdle() {
    std::unique_lock lock{queue_mutex};
    idle_cv.wait(lock, [this] { return jobs.empty() && !busy; });
}

void Rewind::Clear(bool free_memory) {
    WaitIdle();
    {
        std::scoped_lock lock{entries_mutex};
        entries.clear();
    }
    rewinding = false;
    loaded_this_hold = false;
    tracked_fcram = nullptr;
    if (free_memory) {
        shadow.reset();
        raw_archive = {};
        std::scoped_lock lock{queue_mutex};
        buffer_pool.clear();
    }
}

bool Rewind::Tick() {
    const auto now = Clock::now();
    if (!system.perf_stats) {
        return false;
    }
    const u64 frame = system.perf_stats->GetGameFrameCount();
    const bool new_frame = frame != last_frame_count;
    last_frame_count = frame;
    if (pacing_log && new_frame) {
        PacingSample(now);
    }

    bool held = held_request;
    if (test_start >= 0) {
        const double t = std::chrono::duration<double>(now - created).count();
        bool holding = false;
        if (t >= test_start) {
            holding = test_every > 0 ? std::fmod(t - test_start, test_every) < test_hold
                                     : t < test_start + test_hold;
        }
        if (holding != test_holding) {
            test_holding = holding;
            LOG_INFO(Core, "Rewind test hook: {} at {:.1f} s (game frame {})",
                     holding ? "HOLD" : "RELEASE", t, frame);
        }
        held = held || holding;
    }

    if (!Settings::values.rewind_enabled.GetValue()) {
        if (shadow || !entries.empty()) {
            Clear(true);
        }
        return false;
    }

    if (held) {
        if (!rewinding) {
            rewinding = true;
            loaded_this_hold = false;
            last_step = {};
            LOG_INFO(Core, "Rewind: held ({} snapshots)", entries.size());
        }
        if (now - last_step >= std::chrono::milliseconds(200) &&
            (!loaded_this_hold || frame >= frame_at_load + 2)) {
            Step();
            last_step = Clock::now();
        }
        if (loaded_this_hold && system.perf_stats &&
            system.perf_stats->GetGameFrameCount() >= frame_at_load + 2) {
            // Show the restored frame and wait for the next step.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }
        return false;
    }
    if (rewinding) {
        rewinding = false;
        loaded_this_hold = false;
        last_snapshot = now;
        LOG_INFO(Core, "Rewind: released, resuming ({} snapshots left)", entries.size());
        return false;
    }

    const auto interval =
        std::chrono::milliseconds(std::max<u32>(100, Settings::values.rewind_interval_ms.GetValue()));
    if (new_frame && now - last_snapshot >= interval) {
        last_snapshot = now;
        TakeSnapshot(now);
    }
    return false;
}

bool Rewind::Baseline(u8* fcram) {
    WaitIdle();
    {
        std::scoped_lock lock{entries_mutex};
        entries.clear();
    }
    const auto t0 = Clock::now();
    if (!shadow) {
        shadow.reset(new (std::nothrow) u8[FcramSize]);
        if (!shadow) {
            LOG_ERROR(Core, "Rewind: cannot allocate the {} MB shadow", FcramSize >> 20);
            return false;
        }
    }
    std::memcpy(shadow.get(), fcram, FcramSize);
    RewindMem::TakeDirtyPages(fcram, FcramSize, dirty);
    tracked_fcram = fcram;
    LOG_INFO(Core, "Rewind: baseline copy of FCRAM took {:.1f} ms", Ms(Clock::now() - t0));
    return true;
}

void Rewind::TakeSnapshot(Clock::time_point now) {
    if (system.Kernel().AreAsyncOperationsPending()) {
        return;
    }
    const auto t0 = Clock::now();
    u8* fcram = system.Memory().GetFCRAMPointer(0);
    std::size_t dirty_count = 0, changed = 0;
    if (fcram != tracked_fcram || !shadow || entries.empty()) {
        if (!Baseline(fcram)) {
            return;
        }
    } else {
        if (!RewindMem::TakeDirtyPages(fcram, FcramSize, dirty)) {
            // No write tracking: compare every page.
            dirty.clear();
            for (u32 p = 0; p < FcramSize / PageSize; p++) {
                if (std::memcmp(fcram + p * PageSize, shadow.get() + p * PageSize, PageSize) != 0) {
                    dirty.push_back(p);
                }
            }
        }
        dirty_count = dirty.size();
        std::vector<u32> pages;
        std::vector<u8> undo;
        pages.reserve(dirty.size());
        undo.reserve(dirty.size() * PageSize);
        for (const u32 p : dirty) {
            u8* cur = fcram + p * PageSize;
            u8* sh = shadow.get() + p * PageSize;
            if (std::memcmp(cur, sh, PageSize) == 0) {
                continue;
            }
            pages.push_back(p);
            undo.insert(undo.end(), sh, sh + PageSize);
            std::memcpy(sh, cur, PageSize);
        }
        changed = pages.size();
        auto prev = entries.back();
        {
            std::scoped_lock lock{entries_mutex};
            prev->undo_pages = std::move(pages);
            prev->undo = std::move(undo);
            prev->undo_compressed = false;
            prev->has_undo = true;
        }
        Enqueue([this, prev] {
            std::vector<u8> raw;
            {
                std::scoped_lock lock{entries_mutex};
                if (prev->undo_compressed || !prev->has_undo) {
                    return;
                }
                raw = std::move(prev->undo);
            }
            auto z = Common::Compression::CompressDataZSTD(raw, 1);
            std::scoped_lock lock{entries_mutex};
            if (prev->has_undo) {
                prev->undo = std::move(z);
                prev->undo_compressed = true;
            }
        });
    }
    const auto t1 = Clock::now();

    {
        std::scoped_lock lock{queue_mutex};
        if (!buffer_pool.empty()) {
            raw_archive = std::move(buffer_pool.back());
            buffer_pool.pop_back();
        }
    }
    if (raw_archive.capacity() < (32u << 20)) {
        raw_archive.reserve(32u << 20);
    }
    RewindMem::skip_fcram_on_save = true;
    RewindMem::compact_archive = true;
    system.rewind_serializing = true;
    try {
        system.SerializeRaw(raw_archive);
    } catch (const std::exception& e) {
        RewindMem::compact_archive = false;
        RewindMem::skip_fcram_on_save = false;
        system.rewind_serializing = false;
        LOG_ERROR(Core, "Rewind: snapshot failed: {}", e.what());
        Clear(false);
        return;
    }
    RewindMem::compact_archive = false;
    RewindMem::skip_fcram_on_save = false;
    system.rewind_serializing = false;

    auto entry = std::make_shared<Entry>();
    entry->time = now;
    const std::size_t archive_size = raw_archive.size();
    entry->archive = std::move(raw_archive);
    raw_archive = {};
    {
        std::scoped_lock lock{entries_mutex};
        entries.push_back(entry);
    }
    Enqueue([this, entry] {
        std::vector<u8> raw;
        {
            std::scoped_lock lock{entries_mutex};
            raw = std::move(entry->archive);
        }
        auto z = Common::Compression::CompressDataZSTD(raw, 1);
        {
            std::scoped_lock lock{entries_mutex};
            entry->archive = std::move(z);
            entry->archive_compressed = true;
        }
        // Give the (already touched) buffer back for the next snapshot.
        raw.clear();
        std::scoped_lock lock{queue_mutex};
        if (buffer_pool.size() < 2) {
            buffer_pool.push_back(std::move(raw));
        }
    });
    const auto t2 = Clock::now();
    EnforceLimits();

    const double ms = Ms(t2 - t0);
    snapshot_count++;
    snapshot_ms_sum += ms;
    snapshot_ms_max = std::max(snapshot_ms_max, ms);
    if (snapshot_count <= 5 || snapshot_count % 30 == 0) {
        std::size_t total = 0;
        {
            std::scoped_lock lock{entries_mutex};
            for (const auto& e : entries) {
                total += e->Bytes();
            }
        }
        LOG_INFO(Core,
                 "Rewind: snapshot #{} took {:.2f} ms on the emu thread (FCRAM {:.2f} ms, {} "
                 "dirty / {} changed pages; archive {:.2f} ms, {:.1f} MB). {} snapshots, {:.0f} "
                 "MB. Avg {:.2f} ms, max {:.2f} ms",
                 snapshot_count, ms, Ms(t1 - t0), dirty_count, changed, Ms(t2 - t1),
                 archive_size / 1048576.0, entries.size(), total / 1048576.0,
                 snapshot_ms_sum / snapshot_count, snapshot_ms_max);
        const double* s = system.rewind_section_ms;
        LOG_INFO(Core,
                 "Rewind: archive sections ms: head {:.2f}, timing+cpu {:.2f}, services {:.2f}, "
                 "archives {:.2f}, dsp {:.2f}, memory {:.2f}, kernel {:.2f}, gpu {:.2f}",
                 s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]);
    }
}

void Rewind::EnforceLimits() {
    const std::size_t cap =
        static_cast<std::size_t>(std::max<u32>(64, Settings::values.rewind_memory_mb.GetValue()))
        << 20;
    const auto max_age =
        std::chrono::seconds(std::max<u32>(2, Settings::values.rewind_max_seconds.GetValue()));
    const auto now = Clock::now();
    std::scoped_lock lock{entries_mutex};
    std::size_t total = 0;
    for (const auto& e : entries) {
        total += e->Bytes();
    }
    while (entries.size() > 1 && (total > cap || now - entries.front()->time > max_age)) {
        total -= entries.front()->Bytes();
        entries.pop_front();
    }
}

void Rewind::Step() {
    if (entries.empty() || system.Kernel().AreAsyncOperationsPending()) {
        return;
    }
    WaitIdle();
    const auto t0 = Clock::now();
    // After the first load each step goes back two snapshots (a load takes most of a second).
    for (int jump = 0; loaded_this_hold && jump < 2; jump++) {
        if (entries.size() < 2) {
            if (jump == 0) {
                return; // the oldest snapshot is shown: stay there
            }
            break;
        }
        const auto& older = entries[entries.size() - 2];
        if (older->has_undo && !older->undo_pages.empty()) {
            std::vector<u8> raw = older->undo_compressed
                                      ? Common::Compression::DecompressDataZSTD(older->undo)
                                      : older->undo;
            const std::size_t n = std::min(older->undo_pages.size(), raw.size() / PageSize);
            for (std::size_t i = 0; i < n; i++) {
                std::memcpy(shadow.get() + older->undo_pages[i] * PageSize,
                            raw.data() + i * PageSize, PageSize);
            }
        }
        entries.pop_back();
    }
    auto target = entries.back();
    target->has_undo = false;
    target->undo.clear();
    target->undo_pages.clear();
    std::vector<u8> arc = target->archive_compressed
                              ? Common::Compression::DecompressDataZSTD(target->archive)
                              : target->archive;
    const auto t1 = Clock::now();
    RewindMem::fcram_load_source = shadow.get();
    RewindMem::compact_archive = true;
    system.rewind_loading = true;
    bool ok = true;
    try {
        system.DeserializeRaw(arc.data(), arc.size());
        system.Memory().RewindUncacheAll();
    } catch (const std::exception& e) {
        LOG_ERROR(Core, "Rewind: load failed: {}", e.what());
        ok = false;
    }
    system.rewind_loading = false;
    RewindMem::fcram_load_source = nullptr;
    RewindMem::compact_archive = false;
    if (!ok) {
        Clear(false);
        return;
    }
    tracked_fcram = system.Memory().GetFCRAMPointer(0);
    RewindMem::TakeDirtyPages(system.Memory().GetFCRAMPointer(0), FcramSize, dirty);
    frame_at_load = system.perf_stats ? system.perf_stats->GetGameFrameCount() : 0;
    loaded_this_hold = true;
    LOG_INFO(Core, "Rewind: restored the snapshot from {:.1f} s ago ({} left), {:.1f} ms "
             "(decompress {:.1f} ms, load {:.1f} ms)",
             std::chrono::duration<double>(Clock::now() - target->time).count(), entries.size(),
             Ms(Clock::now() - t0), Ms(t1 - t0), Ms(Clock::now() - t1));
}

void Rewind::PacingSample(Clock::time_point now) {
    if (pacing_last_frame.time_since_epoch().count() != 0) {
        frame_intervals.push_back(static_cast<float>(Ms(now - pacing_last_frame)));
    } else {
        pacing_window_start = now;
    }
    pacing_last_frame = now;
    if (now - pacing_window_start < std::chrono::seconds(10) || frame_intervals.empty()) {
        return;
    }
    auto v = frame_intervals;
    std::sort(v.begin(), v.end());
    const auto pct = [&](double q) { return v[std::min(v.size() - 1, std::size_t(q * v.size()))]; };
    double sum = 0;
    std::size_t over12 = 0, over17 = 0;
    for (float x : v) {
        sum += x;
        over12 += x > 12.5f;
        over17 += x > 17.0f;
    }
    LOG_INFO(Core,
             "Pacing: {} game frames in {:.1f} s, mean {:.2f} ms, p50 {:.2f}, p99 {:.2f}, p99.9 "
             "{:.2f}, max {:.2f}, >12.5 ms: {}, >17 ms: {} (rewind {}, rewinding {})",
             v.size(), sum / 1000.0, sum / v.size(), pct(0.5), pct(0.99), pct(0.999), v.back(),
             over12, over17, Settings::values.rewind_enabled.GetValue() ? "on" : "off",
             rewinding ? "yes" : "no");
    frame_intervals.clear();
    pacing_window_start = now;
}

} // namespace Core
