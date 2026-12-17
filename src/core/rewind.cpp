// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Local change (2026-12-11): rewind. See rewind.h.

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <new>
#include <span>
#include <string>
#include "common/arch.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/rewind_diagnostic.h"
#include "common/rewind_preferences.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/perf_stats.h"
#include "audio_core/audio_types.h"
#include "audio_core/dsp_interface.h"
#include "audio_core/hle/hle.h"
#include "core/rewind.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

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

// Write-watch tracks writes since the last successful snapshot. Separately
// mark every undo page between that snapshot and the requested one.
constexpr std::size_t FcramPages = Memory::FCRAM_N3DS_SIZE / PageSize;
static_assert(FcramPages * PageSize == Memory::FCRAM_N3DS_SIZE);
struct RestoreDelta {
    const u8* tracked = nullptr;
    bool retained = false;
    std::bitset<FcramPages> undo;
};
static thread_local RestoreDelta restore;

void RetainFcram(u8* base) {
    restore.retained = base && base == restore.tracked;
}

void RestoreFcram(u8* base) {
    constexpr auto size = Memory::FCRAM_N3DS_SIZE;
    std::vector<u32> writes;
    if (!restore.retained || base != restore.tracked ||
        !TakeDirtyPages(base, size, writes)) {
        std::memcpy(base, fcram_load_source, size);
        return;
    }
    for (const auto page : writes) {
        restore.undo.set(page);
    }
    // Coalesce consecutive pages. The bitset also bounds long restores to
    // at most one copy of each page regardless of the number of undo steps.
    for (std::size_t page = 0; page < FcramPages;) {
        if (!restore.undo[page]) {
            ++page;
            continue;
        }
        const auto start = page;
        while (++page < FcramPages && restore.undo[page]) {}
        std::memcpy(base + start * PageSize, fcram_load_source + start * PageSize,
                    (page - start) * PageSize);
    }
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
#ifdef _WIN32
    // Keep compression low priority unless uncompressed data starts
    // displacing history. Use hysteresis to avoid toggling on every frame.
    bool catching_up = false;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock{queue_mutex};
            queue_cv.wait(lock, [this] { return stop_worker || !jobs.empty(); });
            if (stop_worker && jobs.empty()) {
                return;
            }
#ifdef _WIN32
            const bool backlog = PerfStats::vblank_rate_multiplier.load() == 2 &&
                                 jobs.size() >= (catching_up ? 3u : 8u);
            if (backlog != catching_up) {
                catching_up = backlog;
                SetThreadPriority(GetCurrentThread(), backlog ? THREAD_PRIORITY_NORMAL
                                                            : THREAD_PRIORITY_LOWEST);
            }
#endif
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
    if (rewind_handoff && !system.rewind_loading && system.IsPoweredOn()) {
        system.DSP().AdoptForward(std::move(rewind_handoff));
    }
    WaitIdle();
    {
        std::scoped_lock lock{entries_mutex};
        entries.clear();
    }
    rewinding = false;
    loaded_this_hold = false;
    tracked_fcram = nullptr;
    std::vector<u8>().swap(program_image);
    {
        std::scoped_lock lock{entries_mutex};
        video.clear();
        video_bytes = 0;
    }
    {
        std::scoped_lock lock{audio_mutex};
        audio_first = audio_total = 0;
    }
    capture_registered = false;
    mode = Mode::Off;
    shown = nullptr;
    finishing = false;
    prepared.reset();
    preparing_entry.reset();
    restore_textures = {};
    next_step.reset();
    preparing = pump_archive = can_prepare = picture_failed = false;
    if (free_memory) {
        shadow.reset();
        raw_archive = {};
        std::scoped_lock lock{queue_mutex};
        buffered_entry.reset();
        buffer_pool.clear();
        undo_spare = {};
    }
}

// A 120 Hz frame has only 8.36 ms. Use the tail of the existing limiter
// wait for a due snapshot. Serialize only after returning to the normal
// CPU slice boundary. The limiter carries unused sleep into the next frame.
Clock::time_point Rewind::SnapshotWaitDeadline(Clock::time_point deadline) {
    snapshot_deadline = {};
    if (PerfStats::vblank_rate_multiplier.load() != 2 || rewinding || held_request ||
        !Settings::values.rewind_enabled.GetValue() || Settings::GetFrameLimit() != 100 ||
        !shadow || !system.perf_stats) {
        return deadline;
    }
    const auto interval =
        std::chrono::milliseconds(std::max<u32>(100, Settings::values.rewind_interval_ms.GetValue()));
    if (deadline - last_snapshot < interval ||
        (!entries.empty() && play_time >= entries.back()->t &&
         play_time - entries.back()->t < std::chrono::duration<double>(interval).count() / 2)) {
        return deadline;
    }
    snapshot_deadline = deadline;
    return deadline - std::chrono::microseconds(7600);
}

bool Rewind::Tick() {
    const auto scheduled = snapshot_deadline;
    snapshot_deadline = {};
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
    if (RewindDiagnostic::Enabled()) {
        held = held || *reinterpret_cast<volatile u8*>(RewindDiagnostic::Buffer() + 8) != 0;
        if (new_frame) RewindDiagnostic::Emit('J', frame);
        if (new_frame && frame % 30 == 0)
            RewindDiagnostic::Emit('F', frame);
    }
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
        if (held_request) {
            system.SetRewindHeld(false);
        }
        if (rewinding && mode == Mode::Video) {
            // The sink can still be pulling the reverse FIFO. Perform the
            // normal handoff while the selected snapshot and PCM are valid.
            // Clear the history on the next tick after the restore finishes.
            return TickVideoRewind(false, now);
        }
        if (shadow || !entries.empty() || !video.empty()) {
            Clear(true);
        }
        return false;
    }

    if (!rewinding) {
        // Match saved frame times to the DSP's emulated timeline. Renderer
        // warmup and restore stalls must not add seconds of fictitious history.
        play_time = std::chrono::duration<double>(system.CoreTiming().GetGlobalTimeUs()).count();
        if (!capture_registered) {
            RegisterCapture();
        }
    }

    if (held && !rewinding) {
        // An async IPC completes on an emulated thread wakeup. Freezing the
        // guest here would leave LoadEntry waiting for that wakeup forever.
        if (system.Kernel().AreAsyncOperationsPending()) {
            if (RewindDiagnostic::Enabled()) {
                static thread_local u64 deferred_frame = ~u64{0};
                if (deferred_frame != frame) {
                    deferred_frame = frame;
                    RewindDiagnostic::Emit('W', frame);
                }
            }
            return false;
        }
        bool have_video = false;
        {
            std::scoped_lock lock{entries_mutex};
            have_video = !video_broken && video.size() >= 2 && !entries.empty();
        }
        mode = have_video ? Mode::Video : Mode::Steps;
        if (mode == Mode::Video) {
            rewinding = true;
            finishing = false;
            prepared.reset();
            next_step.reset();
            preparing_entry.reset();
            picture_failed = false;
            can_prepare = PerfStats::vblank_rate_multiplier.load() == 2 &&
                          system.GPU().SupportsRewindPreparation() &&
                          dynamic_cast<AudioCore::DspHle*>(&system.DSP()) &&
                          system.DSP().RewindUsesFifo() && test_start < 0;
            shown = nullptr;
            shown_count = 0;
            gran_left = 0;
            audio_cursor = audio_pushed = audio_nonzero = 0;
            RewindDiagnostic::Emit('B', audio_total);
            // For queued output, switch direction with the first actual
            // reverse block so an intervening callback never sees an empty FIFO.
            if (!system.DSP().RewindUsesFifo()) system.DSP().RewindOutput(true);
            play_pos = play_time;
            LOG_INFO(Core, "Rewind: on, playing back from {:.2f} s ({} video frames, {} snapshots)",
                     play_time, video.size(), entries.size());
        }
    }
    if (rewinding && mode == Mode::Video) {
        return TickVideoRewind(held, now);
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
    const auto due = std::max(now, scheduled);
    // At severe slowdown a wall-clock interval can contain only a handful
    // of frames. Keep at most two snapshots per configured game interval,
    // retaining the usual cadence at normal speed and during fast-forward.
    // A game's top buffer swap and the VBlank limiter can be in different
    // slices. If the swap arrives first, let the limiter donate its slack.
    // When the game is already late, prefer the next limiter wait over
    // adding more load to a missed frame. Bound this to 50 ms or a quarter
    // of the requested interval so a sustained GPU bottleneck still records.
    const auto grace = std::min(interval / 4, std::chrono::milliseconds(50));
    const bool paced = shadow && PerfStats::vblank_rate_multiplier.load() == 2 &&
                       Settings::GetFrameLimit() == 100;
    const bool in_wait = scheduled.time_since_epoch().count() != 0;
    if ((in_wait || (new_frame && (!paced || due - last_snapshot >=
                                             interval + grace))) &&
        due - last_snapshot >= interval &&
        (entries.empty() || play_time < entries.back()->t ||
         play_time - entries.back()->t >= std::chrono::duration<double>(interval).count() / 2)) {
        if (RewindDiagnostic::Enabled()) {
            const double lead_ms = in_wait ? Ms(scheduled - now) : 0.0;
            RewindDiagnostic::Emit('D', frame, &lead_ms, sizeof(lead_ms));
        }
        last_snapshot = due;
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
    std::vector<u32> pages;
    std::vector<u8> undo;
    std::future<void> delta;
    const bool baseline = fcram != tracked_fcram || !shadow || entries.empty();
    const auto collect = [this, fcram, &pages, &undo, &changed, &dirty_count] {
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
        pages.reserve(dirty.size());
        {
            std::scoped_lock lock{queue_mutex};
            undo.swap(undo_spare);
        }
        undo.clear();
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
    };
    if (baseline) {
        if (!Baseline(fcram)) {
            return;
        }
    } else if (PerfStats::vblank_rate_multiplier.load() == 2) {
        // Both tasks see the same frozen guest. The archive does not touch
        // FCRAM or the private undo shadow. Publish only after both finish.
        try {
            delta = std::async(std::launch::async, collect);
        } catch (const std::system_error&) {
            collect();
        }
    } else {
        collect();
    }
    const auto t1 = Clock::now();

    constexpr std::size_t ArchiveReserve = 32u << 20;
    {
        std::scoped_lock lock{queue_mutex};
        if (!buffer_pool.empty()) {
            buffered_entry.reset();
            // A decoded snapshot has exact size. Prefer the other, already
            // provisioned output buffer to avoid faulting a new allocation
            // on the first regular capture after a long rewind.
            if (buffer_pool.size() == 2 && buffer_pool.back().capacity() < ArchiveReserve &&
                buffer_pool.front().capacity() > buffer_pool.back().capacity()) {
                buffer_pool.front().swap(buffer_pool.back());
            }
            raw_archive = std::move(buffer_pool.back());
            buffer_pool.pop_back();
        }
    }
    const auto old_capacity = raw_archive.capacity();
    // SerializeRaw overwrites all bytes. Never relocate the old archive
    // during a reserve, even when there was only one buffer available.
    raw_archive.clear();
    raw_archive.reserve(ArchiveReserve);
    RewindMem::skip_fcram_on_save = true;
    RewindMem::compact_archive = true;
    Memory::RewindTableSet page_tables;
    page_tables.program_image = &program_image;
    Memory::rewind_tables = &page_tables;
    system.rewind_serializing = true;
    try {
        system.SerializeRaw(raw_archive);
        if (delta.valid()) {
            delta.get();
        }
    } catch (const std::exception& e) {
        if (delta.valid()) {
            delta.wait();
        }
        RewindMem::compact_archive = false;
        RewindMem::skip_fcram_on_save = false;
        Memory::rewind_tables = nullptr;
        system.rewind_serializing = false;
        LOG_ERROR(Core, "Rewind: snapshot failed: {}", e.what());
        Clear(false);
        return;
    }
    RewindMem::compact_archive = false;
    RewindMem::skip_fcram_on_save = false;
    system.rewind_serializing = false;

    Memory::rewind_tables = nullptr;
    if (!baseline) {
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
            {
                std::scoped_lock lock{entries_mutex};
                if (prev->has_undo) {
                    prev->undo = std::move(z);
                    prev->undo_compressed = true;
                }
            }
            // Keep an ordinary working set resident but release large scene changes.
            if (raw.capacity() <= (8u << 20)) {
                std::scoped_lock lock{queue_mutex};
                if (raw.capacity() > undo_spare.capacity()) {
                    undo_spare.swap(raw);
                }
            }
        });
    }
    auto entry = std::make_shared<Entry>();
#if CITRA_ARCH(x86_64)
    if (Settings::values.use_cpu_jit && system.GPU().SupportsRewindPreparation()) {
        entry->tables = std::move(page_tables.original);
    }
#endif
    entry->time = now;
    entry->t = play_time;
    {
        std::scoped_lock lock{audio_mutex};
        entry->audio_pos = audio_total;
    }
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
        // The existing recycling pool can also serve the most recent snapshot.
        // The next SerializeRaw clears the vector before writing to it.
        std::scoped_lock lock{queue_mutex};
        if (buffer_pool.size() < 2) {
            buffered_entry = entry;
            buffer_pool.push_back(std::move(raw));
        }
    });
    const auto t2 = Clock::now();
    EnforceLimits();
    // Re-evaluate the capture rate once per snapshot, outside the renderer callback.
    if (Settings::GetWorkingGraphicsAPI() == Settings::GraphicsAPI::Vulkan) {
        capture_registered = false;
    }

    const double ms = Ms(t2 - t0);
    if (RewindDiagnostic::Enabled()) {
        const auto& sections = system.rewind_section_ms;
        const double times[] = {Ms(t1 - t0), Ms(t2 - t1), Ms(Clock::now() - t2),
                                static_cast<double>(old_capacity), static_cast<double>(archive_size),
                                sections[0], sections[1], sections[2], sections[3],
                                sections[4], sections[5], sections[6], sections[7]};
        RewindDiagnostic::Emit('d', snapshot_count + 1, times, sizeof(times));
    }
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
    // Expiring a second of history can free dozens of large allocations.
    // Detach only unshared payloads. The entry, its index and its weak
    // references still expire here on the emulation thread.
    std::vector<std::vector<u8>> retired;
    const std::size_t budget = PerfStats::vblank_rate_multiplier.load() == 2
                                   ? std::min<std::size_t>(cap / 32, 12u << 20)
                                   : 0;
    std::size_t detached = 0;
    const auto retire = [&](std::vector<u8>& data) {
        const auto size = data.capacity();
        if (size >= (16u << 10) && size <= budget - detached && retired.size() < 48) {
            retired.push_back(std::move(data));
            detached += size;
        }
    };
    std::unique_lock lock{entries_mutex};
    // The video gets up to 60 % of the cap, the snapshots the rest.
    const std::size_t video_cap = cap / 10 * 6;
    const double oldest_t = play_time - static_cast<double>(max_age.count());
    while (video.size() > 2 && (video_bytes > video_cap || video.front()->t < oldest_t)) {
        video_bytes -= video.front()->data.size();
        if (budget && video.front().use_count() == 1) {
            retire(video.front()->data);
        }
        video.pop_front();
    }
    const std::size_t snap_cap = cap - std::min(video_bytes, video_cap);
    std::size_t total = 0;
    for (const auto& e : entries) {
        total += e->Bytes();
        // make_shared can put a page table and its weak control block in
        // the same allocation. Do not pin a retired process's large table
        // for the entire recording. Preserve indices for deserialization.
        for (auto& table : e->tables) {
            if (table.expired()) table.reset();
        }
    }
    // Restoring or pausing advances wall time while game history stands still.
    // Expire snapshots on the same timeline as the recorded video.
    while (entries.size() > 1 && (total > snap_cap || entries.front()->t < oldest_t)) {
        total -= entries.front()->Bytes();
        if (budget && entries.front().use_count() == 1) {
            retire(entries.front()->archive);
            retire(entries.front()->undo);
        }
        entries.pop_front();
    }

    const bool spare = total + video_bytes + detached <= cap;
    lock.unlock();
    if (retired.empty() || !spare) {
        return;
    }
    {
        std::scoped_lock queue_lock{queue_mutex};
        if (jobs.size() > 3 || stop_worker) {
            return;
        }
        // This job owns bytes only. Keep compression order intact and
        // release the memory before accepting more work on a busy queue.
        jobs.emplace_front([buffers = std::move(retired)]() mutable { buffers.clear(); });
    }
    queue_cv.notify_one();
    RewindDiagnostic::Emit('x', detached);
}

void Rewind::Step() {
    if (entries.empty() || system.Kernel().AreAsyncOperationsPending()) {
        return;
    }
    // After the first load each step goes back two snapshots (a load takes most of a second).
    std::size_t index = entries.size() - 1;
    if (loaded_this_hold) {
        if (index == 0) {
            return; // the oldest snapshot is shown: stay there
        }
        index -= std::min<std::size_t>(index, 2);
    }
    LoadEntry(index);
}

bool Rewind::LoadEntry(std::size_t index) {
    if (entries.empty() || system.Kernel().AreAsyncOperationsPending()) {
        return false;
    }
    index = std::min(index, entries.size() - 1);
    // Only an in-flight encoder can hold a moved-out archive or undo buffer.
    // Keep waiting work in FIFO order, but read the available raw snapshots
    // before spending time compressing them. The worker is the only consumer.
    std::unique_lock queue_lock{queue_mutex};
    if (busy) {
        decltype(jobs) pending;
        pending.swap(jobs);
#ifdef _WIN32
        const auto handle = worker.native_handle();
        const auto priority = GetThreadPriority(handle);
        const bool raised = priority < THREAD_PRIORITY_NORMAL &&
                            SetThreadPriority(handle, THREAD_PRIORITY_NORMAL);
#endif
        idle_cv.wait(queue_lock, [this] { return !busy; });
#ifdef _WIN32
        if (raised) {
            SetThreadPriority(handle, priority);
        }
#endif
        // Preserve any frames submitted while the worker was finishing.
        while (!jobs.empty()) {
            pending.push_back(std::move(jobs.front()));
            jobs.pop_front();
        }
        pending.swap(jobs);
        queue_cv.notify_one();
    }
    const auto t0 = Clock::now();
    RewindMem::restore = {};
    RewindMem::restore.tracked = tracked_fcram;
    // The worker is idle and cannot start a new job while we own queue_mutex.
    auto ready = std::move(next_step);
    if (ready && (!ready->valid || index + 2 != entries.size() ||
                  ready->upper.lock() != entries.back() ||
                  ready->lower.lock() != entries[index])) {
        ready.reset();
    }
    while (entries.size() - 1 > index) {
        const auto& older = entries[entries.size() - 2];
        if (older->has_undo && !older->undo_pages.empty()) {
            std::vector<u8> raw;
            if (ready) {
                raw = std::move(ready->undo);
            } else {
                raw = older->undo_compressed
                          ? Common::Compression::DecompressDataZSTD(older->undo)
                          : older->undo;
            }
            const std::size_t n = std::min(older->undo_pages.size(), raw.size() / PageSize);
            for (std::size_t i = 0; i < n; i++) {
                RewindMem::restore.undo.set(older->undo_pages[i]);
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
    std::vector<u8> arc;
    if (ready) {
        arc = std::move(ready->archive);
    } else if (!buffer_pool.empty() && buffered_entry.lock() == target) {
        arc = std::move(buffer_pool.back());
        buffer_pool.pop_back();
        buffered_entry.reset();
    } else {
        arc = target->archive_compressed
                  ? Common::Compression::DecompressDataZSTD(target->archive)
                  : target->archive;
    }
    // Decode one step ahead during the current load. Never queue a chain,
    // wait on future input, or decompress unbounded data in the background.
    bool queued = false;
    if (preparing && !finishing && index > 0 && jobs.empty()) {
        const auto& lower = entries[index - 1];
        if (lower->has_undo && lower->archive_compressed && lower->undo_compressed) {
            const auto bytes = Common::Compression::GetDecompressedSize(lower->archive);
            const auto undo_bytes = Common::Compression::GetDecompressedSize(lower->undo);
            if (bytes > 0 && bytes <= (32u << 20) && undo_bytes <= (12u << 20) &&
                undo_bytes == lower->undo_pages.size() * PageSize &&
                lower->archive.size() + lower->undo.size() <= (12u << 20)) {
                next_step = std::make_shared<DecodedStep>();
                next_step->upper = target;
                next_step->lower = lower;
                jobs.emplace_back([weak = std::weak_ptr{next_step}, data = lower->archive,
                                   undo = lower->undo, bytes, undo_bytes] {
                    if (const auto slot = weak.lock()) {
                        try {
                            slot->archive = Common::Compression::DecompressDataZSTD(data);
                            slot->undo = Common::Compression::DecompressDataZSTD(undo);
                            slot->valid = slot->archive.size() == bytes &&
                                          slot->undo.size() == undo_bytes;
                        } catch (const std::bad_alloc&) {
                            slot->valid = false;
                        }
                    }
                });
                queued = true;
            }
        }
    }
    queue_lock.unlock();
    if (queued) queue_cv.notify_one();

    const auto t1 = Clock::now();
    RewindMem::fcram_load_source = shadow.get();
    RewindMem::compact_archive = true;
    Memory::RewindTableSet page_tables;
    page_tables.program_image = &program_image;
    page_tables.original = target->tables;
    Memory::rewind_tables = &page_tables;
    system.rewind_loading = true;
    bool ok = true;
    try {
        system.DeserializeRaw(arc.data(), arc.size());
        system.Memory().RewindUncacheAll();
        if (restore_textures) {
            auto restore = std::move(restore_textures);
            restore_textures = {};
            restore();
        }
    } catch (const std::exception& e) {
        LOG_ERROR(Core, "Rewind: load failed: {}", e.what());
        ok = false;
    }
    Memory::rewind_tables = nullptr;
    system.rewind_loading = false;
    RewindMem::fcram_load_source = nullptr;
    RewindMem::restore = {};
    RewindMem::compact_archive = false;
    capture_registered = false; // old readbacks were retired during load
    if (!ok) {
        Clear(false);
        return false;
    }
    // A short second rewind can select this same snapshot before a new
    // one is made. Keep its original bytes in the existing two-buffer pool.
    // The identity is only valid for the pool's last element, under the
    // queue lock. A displaced buffer can be large, retire it off the CPU.
    {
        std::scoped_lock lock{queue_mutex};
        if (buffer_pool.size() == 2) {
            // Retain the larger spare across a chain of decoded snapshots.
            if (buffer_pool.front().capacity() < buffer_pool.back().capacity()) {
                buffer_pool.front().swap(buffer_pool.back());
            }
            auto drop = std::make_shared<std::vector<u8>>(std::move(buffer_pool.back()));
            buffer_pool.pop_back();
            jobs.emplace_back([drop = std::move(drop)]() mutable { drop.reset(); });
            queue_cv.notify_one();
        }
        buffered_entry = target;
        buffer_pool.push_back(std::move(arc));
    }
    tracked_fcram = system.Memory().GetFCRAMPointer(0);
    RewindMem::TakeDirtyPages(system.Memory().GetFCRAMPointer(0), FcramSize, dirty);
    frame_at_load = system.perf_stats ? system.perf_stats->GetGameFrameCount() : 0;
    loaded_this_hold = true;
    LOG_INFO(Core, "Rewind: restored the snapshot from {:.1f} s ago ({} left), {:.1f} ms "
             "(decompress {:.1f} ms, load {:.1f} ms)",
             std::chrono::duration<double>(Clock::now() - target->time).count(), entries.size(),
             Ms(Clock::now() - t0), Ms(t1 - t0), Ms(Clock::now() - t1));
    return true;
}

// ---- Rewind video ----

void Rewind::RegisterCapture() {
    capture_registered = true;
    u32 stride = 6;
    if (PerfStats::vblank_rate_multiplier.load() == 2 &&
        Settings::GetWorkingGraphicsAPI() == Settings::GraphicsAPI::Vulkan) {
        // At 2x reverse, a picture every two guest frames gives 120 pictures per second.
        // Reserve half the history budget for state data and encoding in progress.
        const auto seconds = std::max<u32>(2, Settings::values.rewind_max_seconds.GetValue());
        const double budget = Settings::values.rewind_memory_mb.GetValue() * 524288.0;
        std::scoped_lock lock{entries_mutex};
        std::size_t samples = 0, bytes = 0, pending = 0;
        for (auto it = video.rbegin(); it != video.rend() && samples + pending < 32; ++it) {
            if ((*it)->encoded) {
                bytes += (*it)->data.capacity();
                ++samples;
            } else {
                ++pending;
            }
        }
        if (samples >= 8 && pending <= 3 && bytes && video_bytes < budget) {
            const double projected = (seconds + 1.0) * 60.0 * bytes / samples;
            if (projected <= budget) {
                stride = 2;
            }
        }
    }
    system.GPU().Renderer().SetRewindCapture(
        [this](const u8* pixels, u32 width, u32 height) { OnVideoFrame(pixels, width, height); },
        360, stride);
}

// Pixels are stored as a luma plane and two half-size chroma planes, each row as differences
// from the pixel to the left, then zstd. The channel order does not matter (c1 is green).
static void EncodeFrame(const u8* px, u32 w, u32 h, std::vector<u8>& out) {
    const u32 cw = w / 2, ch = h / 2;
    out.resize(std::size_t(w) * h + std::size_t(cw) * ch * 2);
    u8* yp = out.data();
    u8* cop = yp + std::size_t(w) * h;
    u8* cgp = cop + std::size_t(cw) * ch;
    for (u32 y = 0; y < h; y++) {
        const u8* row = px + std::size_t(y) * w * 4;
        u8 prev = 0;
        for (u32 x = 0; x < w; x++) {
            const u8 v = static_cast<u8>((row[x * 4] + 2 * row[x * 4 + 1] + row[x * 4 + 2]) >> 2);
            *yp++ = static_cast<u8>(v - prev);
            prev = v;
        }
    }
    for (u32 y = 0; y < ch; y++) {
        const u8* r0 = px + std::size_t(y) * 2 * w * 4;
        const u8* r1 = r0 + std::size_t(w) * 4;
        u8 pco = 128, pcg = 128;
        for (u32 x = 0; x < cw; x++) {
            const u8* a = r0 + x * 8;
            const u8* b = r1 + x * 8;
            const int s0 = a[0] + a[4] + b[0] + b[4];
            const int s1 = a[1] + a[5] + b[1] + b[5];
            const int s2 = a[2] + a[6] + b[2] + b[6];
            const u8 co = static_cast<u8>(((s0 - s2) >> 3) + 128);
            const u8 cg = static_cast<u8>(((2 * s1 - s0 - s2) >> 4) + 128);
            *cop++ = static_cast<u8>(co - pco);
            *cgp++ = static_cast<u8>(cg - pcg);
            pco = co;
            pcg = cg;
        }
    }
}

static void DecodeFrame(const u8* in, u32 w, u32 h, std::vector<u8>& chroma, u8* px) {
    const u32 cw = w / 2, ch = h / 2;
    const u8* yp = in;
    const u8* cop = yp + std::size_t(w) * h;
    const u8* cgp = cop + std::size_t(cw) * ch;
    chroma.resize(std::size_t(cw) * 2);
    const auto clamp = [](int v) { return static_cast<u8>(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (u32 y = 0; y < h; y++) {
        if ((y & 1) == 0 && y / 2 < ch) {
            u8 pco = 128, pcg = 128;
            for (u32 x = 0; x < cw; x++) {
                pco = static_cast<u8>(pco + *cop++);
                pcg = static_cast<u8>(pcg + *cgp++);
                chroma[x * 2] = pco;
                chroma[x * 2 + 1] = pcg;
            }
        }
        u8* row = px + std::size_t(y) * w * 4;
        u8 prev = 0;
        for (u32 x = 0; x < w; x++) {
            prev = static_cast<u8>(prev + *yp++);
            const u32 cx = std::min(x / 2, cw - 1);
            const int co = static_cast<int>(chroma[cx * 2]) - 128;
            const int cg = static_cast<int>(chroma[cx * 2 + 1]) - 128;
            const int lum = prev;
            row[x * 4] = clamp(lum - cg + co);
            row[x * 4 + 1] = clamp(lum + cg);
            row[x * 4 + 2] = clamp(lum - cg - co);
            row[x * 4 + 3] = 255;
        }
    }
}

void Rewind::OnAudio(const std::array<s16, 2>* samples, std::size_t count) {
    if (rewinding || !Settings::values.rewind_enabled.GetValue()) {
        return;
    }
    std::scoped_lock lock{audio_mutex};
    if (audio_ring.empty()) {
        audio_ring.resize(std::size_t(AudioCore::native_sample_rate) * 64);
    }
    if (!count) {
        return;
    }
    // The final ring contents need at most two contiguous copies, even if
    // the incoming batch alone is larger than the history capacity.
    const auto kept = std::min(count, audio_ring.size());
    const auto skipped = count - kept;
    const auto index = static_cast<std::size_t>((audio_total + skipped) % audio_ring.size());
    const auto first = std::min(kept, audio_ring.size() - index);
    std::copy_n(samples + skipped, first, audio_ring.begin() + index);
    std::copy_n(samples + skipped + first, kept - first, audio_ring.begin());
    if (RewindDiagnostic::Enabled())
        RewindDiagnostic::Emit('A', audio_total, samples, static_cast<u32>(count*4));
    audio_total += count;
    if (audio_total > audio_ring.size()) {
        audio_first = std::max<u64>(audio_first, audio_total - audio_ring.size());
    }
}

void Rewind::TruncateAudio(u64 cursor) {
    std::scoped_lock lock{audio_mutex};
    RewindDiagnostic::Emit('T', cursor);
    audio_total = std::min(audio_total, cursor);
    // Moving the write position back cannot recover overwritten samples.
    // A restore before the retained portion starts an empty timeline.
    audio_first = std::min(audio_first, audio_total);
}

void Rewind::ReleaseAudio(u64 start, bool allow_stretch) {
    if (!system.DSP().RewindUsesFifo()) {
        system.DSP().RewindOutput(false);
        return;
    }
    // Only copy retained forward PCM, at most eight seconds. The destination
    // is independent of ring rewrites while the restored game restarts.
    std::vector<std::array<s16, 2>> forward;
    const u64 resume = start;
    std::size_t lead = 0;
    {
        std::scoped_lock lock{audio_mutex};
        if (!allow_stretch && start >= audio_first && start <= audio_total) {
            // The DSP has already generated samples which the output queue
            // has not played yet. Start at the original audible position.
            lead = static_cast<std::size_t>(std::min<u64>(
                system.DSP().RewindLatency(), start - audio_first));
            start -= lead;
        }
        if (start >= audio_first && start < audio_total) {
            const auto count = static_cast<std::size_t>(
                std::min<u64>(audio_total - start, 8 * AudioCore::native_sample_rate));
            const auto index = static_cast<std::size_t>(start % audio_ring.size());
            const auto first = std::min(count, audio_ring.size() - index);
            forward.reserve(count);
            const auto begin = audio_ring.begin() + index;
            forward.insert(forward.end(), begin, begin + first);
            forward.insert(forward.end(), audio_ring.begin(), audio_ring.begin() + (count - first));
        }
    }
    RewindDiagnostic::Emit('R', resume);
    rewind_handoff = system.DSP().ReleaseForward(std::move(forward), allow_stretch, lead);
}

// Both clocks use game seconds per second of rewind.
static constexpr u32 RewindSpeed = 2;

void Rewind::PlayAudio(double stop_at, double elapsed) {
    constexpr u32 Rate = AudioCore::native_sample_rate;
    constexpr u32 Granule = Rate / 20; // 50 ms, read at native pitch
    constexpr u32 Fade = 96;
    // Preserve push-only timing. A queued sink may have to bridge a
    // cold present. Leave one block free in the existing 8192-frame FIFO.
    // ReleaseForward detaches the sink and discards the unused lookahead.
    constexpr u32 Block = 1024;
    constexpr u32 TickFrames = (Rate + 9) / 10;
    constexpr u32 Reserve = ((TickFrames + Block - 1) / Block) * Block;
    constexpr u32 QueuedReserve = 7 * Block;
    static_assert(Reserve <= QueuedReserve && QueuedReserve < 8192);
    if (!shown_count) {
        return;
    }
    auto& dsp = system.DSP();
    const bool buffered = dsp.RewindUsesFifo();
    const auto queued = dsp.RewindFifoFill();
    const auto frames = [](double seconds) {
        return static_cast<u64>(std::llround(std::max(0.0, seconds) * Rate / RewindSpeed));
    };
    // A queued sink needs future audio. A push-only frontend instead needs
    // the samples since the last tick, including the final partial tick.
    // Count the history once in source-clock units. Subtracting the changing
    // FIFO fill from the wall-clock time left can move the end past a block
    // already faded to zero and restart sound at the history floor.
    const u64 span = frames(play_time - stop_at);
    const u64 target = buffered ? QueuedReserve : frames(play_time - play_pos);
    // After a stall longer than our entire reserve, do not replay missed
    // history late. Never discard queued samples from the producer thread.
    // The callback itself can stall with the renderer. A nonempty FIFO
    // then hides lost wall time. Count frames already queued once, and
    // seek only when a complete grain has fallen behind the video clock.
    const u64 next_cursor = frames(play_time - play_pos) + queued;
    const bool drained = buffered && ((!queued && elapsed * Rate > QueuedReserve) ||
                                      next_cursor > audio_cursor + Granule);
    if (drained) {
        audio_cursor = next_cursor;
    }
    const bool skip = !buffered && target > audio_cursor + Reserve;
    if (skip) {
        audio_cursor = target - Reserve;
    }
    const u64 consumed = buffered ? queued : audio_cursor;
    if (span <= audio_cursor) {
        return;
    }
    const u64 available = span - audio_cursor;
    if (target <= consumed) {
        return;
    }
    const auto budget = static_cast<u32>(
        std::min<u64>({buffered ? QueuedReserve : Reserve, available, target - consumed}));

    std::array<std::array<s16, 2>, QueuedReserve> chunk;
    std::unique_lock lock{audio_mutex};
    if (audio_ring.empty()) {
        return;
    }
    // A single clock for all grains. Reusing the displayed frame for each
    // grain repeats the same sound when one tick replenishes several grains.
    bool seed = audio_pushed == 0 || drained || skip;
    if (seed) {
        gran_left = 0;
    }
    u32 written = 0;
    while (written < budget) {
        if (gran_left == 0) {
            if (seed) {
                seed = false;
                const double anchor = buffered ? play_pos :
                    play_time - static_cast<double>(audio_cursor) * RewindSpeed / Rate;
                const double ahead = std::max(0.0, anchor - shown_t);
                gran_pos = std::min<u64>(audio_total, shown_audio_pos +
                    static_cast<u64>(std::llround(ahead * Rate)));
                if (buffered) {
                    gran_pos -= std::min<u64>(gran_pos, queued * RewindSpeed);
                }
            } else {
                gran_pos -= std::min<u64>(gran_pos, RewindSpeed * Granule);
            }
            RewindDiagnostic::Emit('G', gran_pos);
            gran_left = Granule;
        }
        const u32 n = std::min(gran_left, budget - written);
        for (u32 k = 0; k < n; k++) {
            const u32 p = Granule - gran_left + k;
            std::array<s16, 2> v{};
            if (gran_pos > p && gran_pos - 1 - p < audio_total &&
                gran_pos - 1 - p >= audio_first) {
                v = audio_ring[(gran_pos - 1 - p) % audio_ring.size()];
                const auto end_distance = available - written - k - 1;
                const auto edge = std::min<u64>(std::min(p, Granule - 1 - p), end_distance);
                if (edge < Fade) {
                    v[0] = static_cast<s16>(v[0] * static_cast<int>(edge) / static_cast<int>(Fade));
                    v[1] = static_cast<s16>(v[1] * static_cast<int>(edge) / static_cast<int>(Fade));
                }
            }
            chunk[written + k] = v;
            audio_nonzero += (v[0] != 0 || v[1] != 0);
        }
        audio_pushed += n;
        audio_cursor += n;
        gran_left -= n;
        written += n;
    }
    lock.unlock();
    if (RewindDiagnostic::Enabled())
        RewindDiagnostic::Emit('P', audio_pushed-written, chunk.data(), written*4);
    dsp.RewindPush({chunk.data(), written});
}

// "<< REWIND" at the top of the frame shown.
static void DrawRewindText(u8* px, u32 w, u32 h) {
    static constexpr u8 Glyphs[][7] = {
        {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, // <
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, // R
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, // W
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F}, // I
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, // N
        {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, // D
    };
    static constexpr int Text[] = {0, 0, -1, 1, 2, 3, 4, 5, 6};
    const u32 s = std::max<u32>(2, h / 160);
    const u32 text_w = static_cast<u32>(std::size(Text)) * 6 * s;
    if (w < text_w + 2 * s || h < 12 * s) {
        return;
    }
    const u32 x0 = (w - text_w) / 2, y0 = s * 4; // top centre, clear of the game's HUD corners
    const auto block = [&](u32 bx, u32 by, u8 c) {
        for (u32 y = by; y < by + s; y++) {
            u8* row = px + (std::size_t(y) * w + bx) * 4;
            for (u32 x = 0; x < s; x++) {
                row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = c;
            }
        }
    };
    for (int pass = 0; pass < 2; pass++) { // shadow, then white
        const u32 off = pass == 0 ? std::max<u32>(1, s / 2) : 0;
        for (std::size_t i = 0; i < std::size(Text); i++) {
            if (Text[i] < 0) {
                continue;
            }
            for (u32 r = 0; r < 7; r++) {
                for (u32 c = 0; c < 5; c++) {
                    if (Glyphs[Text[i]][r] & (0x10 >> c)) {
                        block(x0 + static_cast<u32>(i) * 6 * s + c * s + off, y0 + r * s + off,
                              pass == 0 ? 0 : 255);
                    }
                }
            }
        }
    }
}

void Rewind::OnVideoFrame(const u8* pixels, u32 width, u32 height) {
    if (rewinding || !Settings::values.rewind_enabled.GetValue() || width < 2 || height < 2 || (width & 1) || (height & 1)) {
        return;
    }
    auto vf = std::make_shared<VideoFrame>();
    vf->t = play_time;
    {
        std::scoped_lock lock{audio_mutex};
        vf->audio_pos = audio_total;
    }
    vf->width = width;
    vf->height = height;
    if (RewindDiagnostic::Enabled()) {
        u64 hash = 14695981039346656037ull;
        u64 brightness = 0;
        for (size_t y = 0; y < height; y += 5) {
            for (size_t x = 0; x < width; x += 5) {
                const auto* rgb = pixels + (y * width + x) * 4;
                for (size_t c = 0; c < 3; ++c) {
                    hash = (hash ^ rgb[c]) * 1099511628211ull;
                    brightness += rgb[c];
                }
            }
        }
        const u64 sample[] = {vf->audio_pos, brightness, width, height};
        RewindDiagnostic::Emit('C', hash, sample, sizeof(sample));
    }
    {
        std::scoped_lock lock{queue_mutex};
        if (!pixel_pool.empty()) {
            vf->data = std::move(pixel_pool.back());
            pixel_pool.pop_back();
        }
    }
    vf->data.resize(std::size_t(width) * height * 4);
    std::memcpy(vf->data.data(), pixels, vf->data.size());
    {
        std::scoped_lock lock{entries_mutex};
        video_bytes += vf->data.size();
        video.push_back(vf);
    }
    Enqueue([this, vf] {
        // The single encoder owns the only write after publication. Let
        // rewind read the original pixels until the compressed copy is ready.
        std::vector<u8> raw, planes;
        EncodeFrame(vf->data.data(), vf->width, vf->height, planes);
        auto z = Common::Compression::CompressDataZSTD(planes, 1);
        // Release unused input-sized storage before publishing the compressed picture.
        if (PerfStats::vblank_rate_multiplier.load() == 2 && z.capacity() - z.size() > 16384) {
            z.shrink_to_fit();
        }
        {
            std::scoped_lock lock{entries_mutex};
            raw = std::move(vf->data);
            // Still in the list? (the byte count only tracks listed frames)
            const bool listed =
                std::find(video.rbegin(), video.rend(), vf) != video.rend();
            if (listed) {
                video_bytes -= raw.size();
                video_bytes += z.size();
            }
            vf->data = std::move(z);
            vf->encoded = true;
        }
        std::scoped_lock lock{queue_mutex};
        if (pixel_pool.size() < 4) {
            pixel_pool.push_back(std::move(raw));
        }
    });
}

bool Rewind::ShowVideoAt(double pos, double stop_at, double elapsed) {
    const bool indicator = !finishing && Settings::rewind_indicator.load();
    std::shared_ptr<VideoFrame> vf;
    bool compressed;
    {
        std::scoped_lock lock{entries_mutex};
        // Newest frame at or before `pos`.
        auto it = std::upper_bound(video.begin(), video.end(), pos,
                                   [](double p, const auto& f) { return p < f->t; });
        if (it == video.begin()) {
            if (video.empty()) {
                return false;
            }
        } else {
            --it;
        }
        vf = *it;
        // Release and preference changes must redraw even at the history floor.
        if (vf.get() == shown && shown_indicator == indicator) {
            return true;
        }
        // Copy under the same lock used to swap in the compressed data.
        // Skipping pending frames would jump back by the encoder backlog.
        compressed = vf->encoded;
        if (!compressed) {
            show_buf = vf->data;
        }
    }
    if (compressed) {
        const auto planes = Common::Compression::DecompressDataZSTD(vf->data);
        const std::size_t need =
            std::size_t(vf->width) * vf->height + std::size_t(vf->width / 2) * (vf->height / 2) * 2;
        if (planes.size() < need) {
            return false;
        }
        show_buf.resize(std::size_t(vf->width) * vf->height * 4);
        DecodeFrame(planes.data(), vf->width, vf->height, decode_buf, show_buf.data());
    }
    const bool changed_frame = shown != vf.get();
    shown = vf.get();
    shown_indicator = indicator;
    shown_t = vf->t;
    shown_audio_pos = vf->audio_pos;
    if (changed_frame) {
        ++shown_count;
    }
    // A slow present may consume most of the FIFO reserve. Feed it at
    // the selected picture's timestamp, before blocking on the renderer.
    if (changed_frame && !finishing && system.DSP().RewindUsesFifo()) {
        PlayAudio(stop_at, elapsed);
        if (audio_pushed == 0) system.DSP().RewindOutput(true);
    }
    if (indicator) {
        DrawRewindText(show_buf.data(), vf->width, vf->height);
    }
    if (changed_frame && shown_count == 60) {
        // Test aid (AZAHAR_REWIND_DUMP=path): the 60th frame shown, as "width height" + raw pixels.
        if (const char* path = std::getenv("AZAHAR_REWIND_DUMP"); path && *path) {
            if (std::FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "%u %u\n", vf->width, vf->height);
                std::fwrite(show_buf.data(), 1, show_buf.size(), f);
                std::fclose(f);
            }
        }
    }
    const bool presented = system.GPU().Renderer().ShowRewindFrame(show_buf.data(), vf->width, vf->height);
    if (RewindDiagnostic::Enabled() && presented) {
        const double info[] = {pos, shown_t, static_cast<double>(shown_audio_pos),
                               static_cast<double>(vf->width), static_cast<double>(vf->height)};
        RewindDiagnostic::Emit(indicator ? 'I' : 'N', shown_count, info, sizeof(info));
        if (shown_count == 1 || (!indicator && finishing && !changed_frame))
            RewindDiagnostic::Emit('V', shown_count, show_buf.data(), static_cast<u32>(show_buf.size()));
    }
    return presented;
}

std::size_t Rewind::SnapshotAt(double pos) const {
    std::size_t index = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i]->t <= pos) {
            index = i;
        } else {
            // The prior floor-only choice could skip almost an extra second
            // on release. The nearest recorded state minimizes that jump.
            if (can_prepare && i && entries[i]->t - pos < pos - entries[i - 1]->t) {
                index = i;
            }
            break;
        }
    }
    return index;
}

void Rewind::OnRelease(double pos) {
    finishing = true;
    const auto target = entries.empty() ? nullptr : entries[SnapshotAt(pos)];
    play_floor = target ? target->t : play_pos;
    const bool ready = target && (prepared.lock() == target || preparing_entry.lock() == target);
    ReleaseAudio(target ? target->audio_pos : shown_audio_pos, !ready && !can_prepare);
}

// Called on the emulation thread only, between independent archive sections.
// The CPU is stopped, the Vulkan window and the host audio stream are still live.
void Rewind::ServiceArchive(bool held) {
    if (pump_archive) PumpDuringRestore(held);
}

void Rewind::PumpDuringRestore(bool held) {
    if (!preparing || finishing || picture_failed) return;
    if (RewindDiagnostic::Enabled()) {
        held = held || *reinterpret_cast<volatile u8*>(RewindDiagnostic::Buffer() + 8) != 0;
    }
    const auto now = Clock::now();
    const double dt = std::chrono::duration<double>(now - last_step).count();
    if (held && dt < 0.001) return;
    last_step = now;
    play_pos = std::max(preparing_floor, play_pos - dt * RewindSpeed);
    if (!held) {
        OnRelease(play_pos);
        play_pos = play_floor;
    }
    const auto previous = shown_count;
    if (!ShowVideoAt(play_pos, finishing ? play_floor : preparing_floor, dt)) {
        picture_failed = true;
        return;
    }
    if (!finishing && shown_count == previous) PlayAudio(preparing_floor, dt);
}

bool Rewind::TickVideoRewind(bool held, Clock::time_point now) {
    // dt of this tick, at 2x, backwards.
    const double dt = last_step.time_since_epoch().count() != 0 && shown_count != 0
                          ? std::chrono::duration<double>(now - last_step).count()
                          : 0.0;
    last_step = now;
    double floor_t = 0;
    {
        std::scoped_lock lock{entries_mutex};
        floor_t = std::max(entries.empty() ? 0.0 : entries.front()->t,
                           video.empty() ? 0.0 : video.front()->t);
    }
    if (!held && !finishing) {
        // Include the final tick. The first presentation may have blocked
        // until release, leaving play_pos at the original game position.
        const double release_pos = std::max(floor_t, play_pos - dt * RewindSpeed);
        OnRelease(release_pos);
    }
    const double stop_at = finishing ? play_floor : floor_t;
    // On release the audio is already playing from the selected snapshot.
    // Present its picture now instead of continuing backwards over that audio.
    play_pos = finishing ? play_floor : std::max(stop_at, play_pos - dt * RewindSpeed);
    const auto previous_count = shown_count;
    if (!ShowVideoAt(play_pos, stop_at, dt)) {
        LOG_WARNING(Core, "Rewind: the renderer cannot show recorded frames; stepping instead");
        mode = Mode::Steps;
        video_broken = true;
        if (rewind_handoff) {
            system.DSP().AdoptForward(std::move(rewind_handoff));
        } else {
            system.DSP().RewindOutput(false);
        }
        rewinding = false;
        return false;
    }
    // No new picture, or a push-only sink: account for this tick here.
    if (!finishing && (shown_count == previous_count || !system.DSP().RewindUsesFifo())) {
        PlayAudio(stop_at, dt);
    }
    // The nearest selected state can only move backwards during a hold.
    // Prime it only while there is time left before the next midpoint.
    if (can_prepare && held && !finishing && !entries.empty() && !picture_failed) {
        const auto index = SnapshotAt(play_pos);
        const auto target = entries[index];
        const double edge = index == 0 ? floor_t : (target->t + entries[index - 1]->t) * 0.5;
        const double until_change = (play_pos - edge) / RewindSpeed;
        if (prepared.lock() != target && (index == 0 || until_change > 0.060) &&
            !system.Kernel().AreAsyncOperationsPending()) {
            preparing_floor = floor_t;
            preparing_entry = target;
            preparing = true;
            const bool loaded = LoadEntry(index);
            pump_archive = preparing = false;
            preparing_entry.reset();
            if (!loaded) {
                can_prepare = false;
                if (entries.empty()) return false;
            } else {
                prepared = target;
            }
        }
    }
    if (finishing && play_pos <= play_floor) {
        std::size_t index = 0;
        for (std::size_t i = 0; i < entries.size(); i++) {
            if (entries[i]->t <= play_floor) {
                index = i;
            }
        }
        const double from = play_time;
        const u32 frames = shown_count;
        const bool ready = !entries.empty() && prepared.lock() == entries[index];
        if (ready && rewind_handoff) {
            system.DSP().AdoptForward(std::move(rewind_handoff));
        }
        const bool ok = ready || LoadEntry(index);
        if (ok || entries.empty()) {
            rewind_handoff.reset();
            if (ok) {
                // Timing::ResetForRewind uses the user's ordinary speed. The
                // loaded mode can differ from the one at the start of rewind.
                // Apply the title handshake now, not one presentation later.
                system.GPU().UpdateFrameTiming();
                play_time = entries.back()->t;
                // Several seconds of compressed frames may be retired at
                // once. Remove them immediately, free their storage on the
                // existing compression worker, outside both queue locks.
                std::vector<std::shared_ptr<VideoFrame>> retired;
                {
                    std::scoped_lock lock{entries_mutex};
                    while (!video.empty() && video.back()->t > play_time) {
                        video_bytes -= std::min(video_bytes, video.back()->data.size());
                        retired.emplace_back(std::move(video.back()));
                        video.pop_back();
                    }
                }
                // A decoded hint can own another full archive. Its generation
                // ends here, but releasing those pages must not delay the CPU.
                if (!retired.empty() || next_step) {
                    Enqueue([retired = std::move(retired),
                             unused = std::move(next_step)]() mutable {
                        unused.reset();
                        retired.clear();
                    });
                }
                // Snapshot audio positions are independent of video retention.
                TruncateAudio(entries.back()->audio_pos);
            }
            prepared.reset();
            next_step.reset();
            can_prepare = false;
            rewinding = false;
            finishing = false;
            loaded_this_hold = false;
            shown = nullptr;
            mode = Mode::Off;
            last_snapshot = Clock::now();
            last_tick = {};
            LOG_INFO(Core,
                     "Rewind: off, resumed {:.2f} s back ({} video frames shown, {} snapshots "
                     "left; sound: {} samples played, {} not silent)",
                     from - play_time, frames, entries.size(), audio_pushed, audio_nonzero);
            return false;
        }
        // A late pending operation also needs a guest slice before retry.
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return true;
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
