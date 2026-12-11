// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Local change (2026-12-11): rewind. While the "Rewind" hotkey is held, the emulation steps back
// through in-memory snapshots taken every Settings::values.rewind_interval_ms.
//
// Cost on the emulation thread is kept small:
//  - FCRAM (256 MB in New 3DS mode) is not serialized. It is allocated with write watching
//    (Windows), and a shadow copy holds FCRAM as it was at the newest snapshot. At each snapshot
//    only the pages written since the previous one are copied: their old contents become that
//    snapshot's "undo" record, their new contents go into the shadow.
//  - The rest of the state (kernel, services, VRAM, ...) is serialized raw, without the
//    rasterizer flush a normal save state does.
//  - zstd compression runs on a worker thread.
// To step back, the undo records are applied to the shadow in order, and the snapshot is loaded
// with FCRAM taken from the shadow.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "common/common_types.h"

namespace Core {

class System;

/// FCRAM allocation with write tracking (Windows: VirtualAlloc MEM_WRITE_WATCH).
namespace RewindMem {
u8* AllocTracked(std::size_t size);
void FreeTracked(u8* ptr);
/// Fills `pages` with the indices of the 4 KiB pages of [base, base+size) written since the last
/// call, and resets the tracking. Returns false if tracking is not available.
bool TakeDirtyPages(u8* base, std::size_t size, std::vector<u32>& pages);

/// Set by Rewind around (de)serialization; read by MemorySystem::serialize.
extern bool skip_fcram_on_save;
extern const u8* fcram_load_source;
} // namespace RewindMem

class Rewind {
public:
    explicit Rewind(System& system);
    ~Rewind();

    void SetHeld(bool held) {
        held_request = held;
    }

    /// Called by System::RunLoop on the emulation thread. Returns true when the CPU should not
    /// run this slice (rewind is showing a restored frame).
    bool Tick();

    /// Drops all snapshots (boot, reset, stop, manual state load).
    void Clear(bool free_memory);

private:
    struct Entry {
        std::chrono::steady_clock::time_point time;
        double t = 0; // play time (seconds of emulation that ran), see `play_time`
        std::vector<u8> archive; // zstd once `archive_compressed`
        bool archive_compressed = false;
        std::vector<u32> undo_pages; // pages restored by `undo` (FCRAM state of this snapshot)
        std::vector<u8> undo;        // zstd once `undo_compressed`
        bool undo_compressed = false;
        bool has_undo = false;
        std::size_t Bytes() const {
            return archive.size() + undo.size() + undo_pages.size() * 4;
        }
    };

    void TakeSnapshot(std::chrono::steady_clock::time_point now);
    bool Baseline(u8* fcram);
    void Step();
    bool LoadEntry(std::size_t index);

    // Rewind video: small copies of the picture, recorded as the game runs, played backwards at
    // 3x while rewinding (like The Oracles Project). The state is loaded once, when rewinding
    // stops, from the snapshot at or just before the frame shown.
    struct VideoFrame {
        double t = 0;
        u32 width = 0, height = 0;
        std::vector<u8> data; // raw pixels until `encoded`
        bool encoded = false;
    };
    void OnVideoFrame(const u8* pixels, u32 width, u32 height);
    bool ShowVideoAt(double pos);
    bool TickVideoRewind(bool held, std::chrono::steady_clock::time_point now);
    void RegisterCapture();
    std::deque<std::shared_ptr<VideoFrame>> video; // guarded by entries_mutex
    std::size_t video_bytes = 0;                   // guarded by entries_mutex
    std::vector<std::vector<u8>> pixel_pool;       // guarded by queue_mutex
    std::vector<u8> decode_buf, show_buf;
    bool capture_registered = false;
    double play_time = 0; // seconds of emulation since boot, not counting rewinds and pauses
    std::chrono::steady_clock::time_point last_tick{};
    enum class Mode { Off, Video, Steps } mode = Mode::Off;
    double play_pos = 0, play_floor = 0;
    const VideoFrame* shown = nullptr;
    bool finishing = false;
    bool video_broken = false;
    u32 shown_count = 0;
    void EnforceLimits();
    void PacingSample(std::chrono::steady_clock::time_point now);

    void WorkerLoop();
    void Enqueue(std::function<void()> job);
    void WaitIdle();

    System& system;
    std::atomic_bool held_request{false};
    bool rewinding = false;
    bool loaded_this_hold = false;

    std::deque<std::shared_ptr<Entry>> entries;
    std::mutex entries_mutex; // guards Entry contents shared with the worker

    std::unique_ptr<u8[]> shadow;
    const u8* tracked_fcram = nullptr;
    std::vector<u32> dirty;
    std::vector<u8> raw_archive;
    std::vector<std::vector<u8>> buffer_pool; // touched buffers returned by the worker (guarded by queue_mutex)

    std::chrono::steady_clock::time_point last_snapshot{};
    std::chrono::steady_clock::time_point last_step{};
    u64 last_frame_count = 0;
    u64 frame_at_load = 0;

    // stats
    u32 snapshot_count = 0;
    double snapshot_ms_max = 0, snapshot_ms_sum = 0;

    // pacing log (AZAHAR_PACING_LOG=1)
    bool pacing_log = false;
    std::vector<float> frame_intervals;
    std::chrono::steady_clock::time_point pacing_last_frame{}, pacing_window_start{};

    // test hook (AZAHAR_REWIND_TEST=start_s,hold_s[,repeat_every_s])
    double test_start = -1, test_hold = 0, test_every = 0;
    std::chrono::steady_clock::time_point created;
    bool test_holding = false;

    std::thread worker;
    std::mutex queue_mutex;
    std::condition_variable queue_cv, idle_cv;
    std::deque<std::function<void()>> jobs;
    bool busy = false;
    bool stop_worker = false;
};

} // namespace Core
