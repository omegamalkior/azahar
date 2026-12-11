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
    {
        std::scoped_lock lock{entries_mutex};
        video.clear();
        video_bytes = 0;
    }
    capture_registered = false;
    mode = Mode::Off;
    shown = nullptr;
    finishing = false;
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
        if (shadow || !entries.empty() || !video.empty()) {
            Clear(true);
        }
        return false;
    }

    const double dt = last_tick.time_since_epoch().count() != 0
                          ? std::min(0.1, std::chrono::duration<double>(now - last_tick).count())
                          : 0.0;
    last_tick = now;
    if (!rewinding) {
        play_time += dt;
        if (!capture_registered) {
            RegisterCapture();
        }
    }

    if (held && !rewinding) {
        bool have_video = false;
        {
            std::scoped_lock lock{entries_mutex};
            have_video = !video_broken && video.size() >= 2 && !entries.empty();
        }
        mode = have_video ? Mode::Video : Mode::Steps;
        if (mode == Mode::Video) {
            rewinding = true;
            finishing = false;
            shown = nullptr;
            shown_count = 0;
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
    entry->t = play_time;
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
    // The video gets up to 60 % of the cap, the snapshots the rest.
    const std::size_t video_cap = cap / 10 * 6;
    const double oldest_t = play_time - static_cast<double>(max_age.count());
    while (video.size() > 2 && (video_bytes > video_cap || video.front()->t < oldest_t)) {
        video_bytes -= video.front()->data.size();
        video.pop_front();
    }
    const std::size_t snap_cap = cap - std::min(video_bytes, video_cap);
    std::size_t total = 0;
    for (const auto& e : entries) {
        total += e->Bytes();
    }
    while (entries.size() > 1 && (total > snap_cap || now - entries.front()->time > max_age)) {
        total -= entries.front()->Bytes();
        entries.pop_front();
    }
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
    WaitIdle();
    const auto t0 = Clock::now();
    while (entries.size() - 1 > index) {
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
    capture_registered = false; // the load made a new renderer
    if (!ok) {
        Clear(false);
        return false;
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
    // Game frames come at up to 120 a second in this build; every 4th is plenty for 3x playback.
    system.GPU().Renderer().SetRewindCapture(
        [this](const u8* pixels, u32 width, u32 height) { OnVideoFrame(pixels, width, height); },
        480, 4);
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

void Rewind::OnVideoFrame(const u8* pixels, u32 width, u32 height) {
    if (rewinding || !Settings::values.rewind_enabled.GetValue() || width < 2 || height < 2 || (width & 1) || (height & 1)) {
        return;
    }
    auto vf = std::make_shared<VideoFrame>();
    vf->t = play_time;
    vf->width = width;
    vf->height = height;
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
        std::vector<u8> raw, planes;
        {
            std::scoped_lock lock{entries_mutex};
            if (vf->encoded) {
                return;
            }
            raw = std::move(vf->data);
        }
        EncodeFrame(raw.data(), vf->width, vf->height, planes);
        auto z = Common::Compression::CompressDataZSTD(planes, 1);
        {
            std::scoped_lock lock{entries_mutex};
            // Still in the list? (the byte count only tracks listed frames)
            const bool listed =
                std::find(video.begin(), video.end(), vf) != video.end();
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

bool Rewind::ShowVideoAt(double pos) {
    std::shared_ptr<VideoFrame> vf;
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
        if (vf.get() == shown) {
            return true;
        }
        if (!vf->encoded) {
            return true; // the worker still has it; next tick
        }
    }
    const auto planes = Common::Compression::DecompressDataZSTD(vf->data);
    const std::size_t need =
        std::size_t(vf->width) * vf->height + std::size_t(vf->width / 2) * (vf->height / 2) * 2;
    if (planes.size() < need) {
        return false;
    }
    show_buf.resize(std::size_t(vf->width) * vf->height * 4);
    DecodeFrame(planes.data(), vf->width, vf->height, decode_buf, show_buf.data());
    shown = vf.get();
    shown_count++;
    return system.GPU().Renderer().ShowRewindFrame(show_buf.data(), vf->width, vf->height);
}

bool Rewind::TickVideoRewind(bool held, Clock::time_point now) {
    // dt of this tick, at 3x, backwards.
    const double dt = last_step.time_since_epoch().count() != 0 && shown_count != 0
                          ? std::min(0.1, std::chrono::duration<double>(now - last_step).count())
                          : 0.0;
    last_step = now;
    double floor_t = 0;
    {
        std::scoped_lock lock{entries_mutex};
        floor_t = std::max(entries.empty() ? 0.0 : entries.front()->t,
                           video.empty() ? 0.0 : video.front()->t);
    }
    if (!held && !finishing) {
        // Stop at the snapshot at or just before the frame shown, and keep playing down to it.
        finishing = true;
        std::size_t index = 0;
        for (std::size_t i = 0; i < entries.size(); i++) {
            if (entries[i]->t <= play_pos) {
                index = i;
            }
        }
        play_floor = entries.empty() ? play_pos : entries[index]->t;
    }
    const double stop_at = finishing ? play_floor : floor_t;
    play_pos = std::max(stop_at, play_pos - dt * 3.0);
    if (!ShowVideoAt(play_pos)) {
        LOG_WARNING(Core, "Rewind: the renderer cannot show recorded frames; stepping instead");
        mode = Mode::Steps;
        video_broken = true;
        rewinding = false;
        return false;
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
        const bool ok = LoadEntry(index);
        if (ok || entries.empty()) {
            if (ok) {
                play_time = entries.back()->t;
                std::scoped_lock lock{entries_mutex};
                while (!video.empty() && video.back()->t > play_time) {
                    video_bytes -= std::min(video_bytes, video.back()->data.size());
                    video.pop_back();
                }
            }
            rewinding = false;
            finishing = false;
            loaded_this_hold = false;
            shown = nullptr;
            mode = Mode::Off;
            last_snapshot = Clock::now();
            last_tick = {};
            LOG_INFO(Core,
                     "Rewind: off, resumed {:.2f} s back ({} video frames shown, {} snapshots "
                     "left)",
                     from - play_time, frames, entries.size());
            return false;
        }
        // Async operations pending: try again next tick.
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
