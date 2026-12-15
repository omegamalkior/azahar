// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cstddef>
#include <vector>
#include "audio_core/dsp_interface.h"
#include "audio_core/sink.h"
#include "audio_core/sink_details.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/rewind_preferences.h"
#include "core/core.h"
#include "core/dumping/backend.h"


#ifdef _WIN32
#include <windows.h>
#endif
#include <thread>
#include <SoundTouch.h>
#include "common/rewind_diagnostic.h"

unsigned char* RewindDiagnostic::Buffer() {
#ifdef _WIN32
    static auto* buffer = [] {
        const auto name = std::getenv("AZAHAR_REWIND_QA");
        if (!name || std::strncmp(name, "Local\\AzaharRewind-", 19) != 0)
            std::_Exit(77);
        auto h = OpenFileMappingA(FILE_MAP_WRITE, FALSE, name);
        if (!h) std::_Exit(78);
        auto* data = static_cast<unsigned char*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 64u<<20));
        CloseHandle(h);
        if (!data) std::_Exit(79);
        return data;
    }();
    return buffer;
#else
    std::_Exit(77);
#endif
}

namespace AudioCore {
class RewindCaptureSink final : public Sink {
public:
    unsigned int GetNativeSampleRate() const override { return native_sample_rate; }
    void SetPaused(bool value) override { paused = value; }
    void SetCallback(std::function<void(s16*, std::size_t)> cb) override {
        pump = std::jthread([this, cb = std::move(cb)](std::stop_token stop) {
            std::array<s16, 512> pcm{};
            auto tick = std::chrono::steady_clock::now();
            while (!stop.stop_requested()) {
                if (!paused.load()) {
                    cb(pcm.data(), 256);
                    RewindDiagnostic::Emit('O', 0, pcm.data(), sizeof(pcm));
                }
                tick += std::chrono::nanoseconds(256000000000LL / native_sample_rate);
                tick = std::max(tick, std::chrono::steady_clock::now());
                std::this_thread::sleep_until(tick);
            }
        });
    }
private:
    std::atomic<bool> paused{false};
    std::jthread pump;
};


namespace {
/// Amount of CSND frames to wait until they are outputted on their own
/// because DSP is not producing any output.
constexpr u32 CsndFramesBeforeDspIdle = 2;
/// Max amount of CSND pending samples.
constexpr std::size_t MaxCsndPendingSamples = samples_per_frame * 4;
} // namespace

// The sink callback outlives the old DSP during a rewind load. Never call a
// detached DSP or wait on the producer from the real-time thread.
class ForwardRoute {
public:
    using Frame = std::array<s16, 2>;
    using Pull = std::function<std::size_t(s16*, std::size_t)>;

    void Attach(Pull next) {
        std::scoped_lock lock{mutex};
        pull = std::move(next);
    }

    // Exclude Render while the emulation thread advances the FIFO read
    // cursor. A repeat rewind also supersedes any pending forward preview.
    std::unique_lock<std::mutex> BeginReverse() {
        std::unique_lock lock{mutex};
        if (waiting) {
            waiting = false;
            StartRamp();
        }
        return lock;
    }

    // Latency is captured under BeginReverse before the live FIFO is reset.
    void SaveLatency(std::size_t count) {
        latency = count;
    }
    std::size_t Latency() const {
        return latency;
    }
    std::size_t PlayedAhead() const {
        return waiting && preroll && cursor > preroll ? cursor - preroll : 0;
    }
    bool Aligned() const {
        return waiting && preroll;
    }

    void Release(std::vector<Frame> pcm, std::size_t lead) {
        std::scoped_lock lock{mutex};
        pull = {};
        history.swap(pcm);
        preroll = std::min(lead, history.size());
        cursor = 0;
        waiting = true;
        // Keep both edges inside even a very short recording. An empty
        // history must never synthesize a tail from the last reverse frame.
        clip_edge = std::min<std::size_t>(96, history.size() / 2);
        StartRamp(static_cast<int>(clip_edge));
    }

    // Producer only, after Release and before AdoptForward. The callback
    // may read history but never mutates its PCM. Preserve the original onset.
    void CoverShortRestore(bool stretch) {
        constexpr std::size_t blend = 256;
        constexpr std::size_t target = native_sample_rate * 4;
        if (RewindDiagnostic::Enabled())
            RewindDiagnostic::Emit('H', preroll, history.data(), static_cast<unsigned int>(history.size()*4));
        if (!stretch || history.size() >= target || history.size() < 1536)
            return;
        // A snapshot can fall in a quiet stretch. Expanding that silence
        // delays the first sound even when the preview starts immediately.
        const auto first = std::find_if(history.begin(), history.end(), [](const Frame& f) {
            return f[0] != 0 || f[1] != 0;
        });
        const auto audible_span = static_cast<std::size_t>(history.end() - first);
        if (audible_span < 1536) {
            return;
        }
        const auto head = history.size() - audible_span +
                          std::min<std::size_t>(native_sample_rate * 120 / 1000, audible_span / 3);
        soundtouch::SoundTouch scaler;
        scaler.setChannels(2);
        scaler.setSampleRate(native_sample_rate);
        const auto count = history.size() - head;
        // Short taps can leave less than 300 ms of PCM. At the old 0.20
        // tempo floor the clip ran out before the restored DSP was ready.
        // Feed forward lookahead instead of letting flush pad short clips
        // with zeros. Cap expansion and blend any wrapped audio in advance.
        const bool brief = count * 5 < target - head;
        const double tempo = std::max(0.05, static_cast<double>(count) / (target - head));
        scaler.setTempo(tempo);
        std::vector<soundtouch::SAMPLETYPE> input(count * 2);
        for (std::size_t i = 0; i < input.size(); ++i) {
            const auto sample = history[head + i/2][i%2];
            if constexpr (std::is_floating_point_v<soundtouch::SAMPLETYPE>)
                input[i] = static_cast<float>(sample) / 32768.0f;
            else
                input[i] = sample;
        }
        if (brief) {
            const auto needed = static_cast<std::size_t>((target - head) * tempo) + 8192;
            input.reserve(needed * 2);
            while (input.size() / 2 < needed) {
                const auto tail = input.size() / 2 - blend;
                for (std::size_t i = 0; i < blend; ++i) {
                    for (std::size_t ch = 0; ch < 2; ++ch) {
                        auto& sample = input[(tail + i) * 2 + ch];
                        const float weight = static_cast<float>(i + 1) / blend;
                        sample = static_cast<soundtouch::SAMPLETYPE>(
                            sample * (1.0f - weight) + input[i * 2 + ch] * weight);
                    }
                }
                const auto frames = std::min(count - blend, needed - input.size() / 2);
                const auto offset = input.size();
                input.resize(offset + 2 * frames);
                std::copy_n(input.begin() + 2 * blend, 2 * frames, input.begin() + offset);
            }
        }
        scaler.putSamples(input.data(), static_cast<unsigned int>(input.size() / 2));
        scaler.flush();
        std::vector<soundtouch::SAMPLETYPE> output((target - head) * 2);
        const auto frames = scaler.receiveSamples(output.data(), static_cast<unsigned int>(target-head));
        if (frames <= count) return;
        std::vector<Frame> expanded(history.begin(), history.begin()+head);
        expanded.resize(head + frames);
        for (std::size_t i = 0; i < frames; ++i) {
            for (std::size_t ch = 0; ch < 2; ++ch) {
                int value = static_cast<int>(output[i*2+ch]);
                if constexpr (std::is_floating_point_v<soundtouch::SAMPLETYPE>)
                    value = std::clamp(static_cast<int>(output[i*2+ch]*32768.0f), -32768, 32767);
                if (i < blend) {
                    const auto mix = static_cast<int>(i);
                    value = (history[head+i][ch]*(256-mix) + value*mix)/256;
                }
                expanded[head+i][ch] = static_cast<s16>(value);
            }
        }
        {
            std::scoped_lock lock{mutex};
            if (!waiting || cursor >= head) return;
            history.swap(expanded);
        }
        if (RewindDiagnostic::Enabled())
            RewindDiagnostic::Emit('E', 0, history.data(), static_cast<unsigned int>(history.size()*4));
    }

    // Called only by the pull function while Render owns the route lock.
    bool CanCover(std::size_t frames) const {
        return waiting && history.size() - cursor >= frames;
    }

    void Render(s16* dst, std::size_t frames) {
        if (!frames) return;
        std::unique_lock lock{mutex, std::try_to_lock};
        if (!lock.owns_lock()) {
            std::fill_n(dst, 2 * frames, 0);
            return;
        }
        // An arbitrary device block may straddle the precise point at which
        // the restored guest starts. Split it once without taking a second lock.
        if (waiting && preroll > cursor && preroll - cursor < frames) {
            const auto n = preroll - cursor;
            RenderLocked(dst, n);
            dst += n * 2;
            frames -= n;
        }
        RenderLocked(dst, frames);
    }

private:
    void RenderLocked(s16* dst, std::size_t frames) {
        const bool before_boundary = waiting && cursor < preroll;
        if (before_boundary && pull) {
            pull(nullptr, 0);
        }
        const auto live = !before_boundary && pull ? pull(dst, frames) : 0;
        if (waiting && live) {
            RewindDiagnostic::Emit('i', cursor);
            RewindDiagnostic::Emit('L', live);
            waiting = false;
            StartRamp();
        }
        if (waiting) {
            const float v = std::clamp(Settings::Volume(), 0.0f, 1.0f);
            const float gain = v * v * v;
            const bool fade = Settings::rewind_audio_fade.load();
            const auto n = std::min(frames, history.size() - cursor);
            for (std::size_t i = 0; i < n; ++i) {
                const auto& f = history[cursor++];
                const auto edge = std::min(clip_edge, history.size() - cursor);
                const float scale = fade && clip_edge ?
                    gain * static_cast<float>(edge) / static_cast<float>(clip_edge) : gain;
                dst[2*i] = static_cast<s16>(f[0] * scale);
                dst[2*i+1] = static_cast<s16>(f[1] * scale);
            }
            std::fill(dst + 2*n, dst + 2*frames, 0);
        }
        if (Settings::Volume() <= 0.0f) {
            remaining = 0;
            std::fill_n(dst, 2 * frames, 0);
        }
        for (std::size_t i = 0; i < frames && remaining; ++i) {
            --remaining;
            for (int c = 0; c < 2; ++c) {
                auto& value = dst[2*i+c];
                value = static_cast<s16>((origin[c]*remaining + value*(width-remaining)) / width);
            }
        }
        last = {dst[2*frames-2],dst[2*frames-1]};
    }

private:
    void StartRamp(int length = 96) {
        origin = last;
        width = length;
        remaining = Settings::rewind_audio_fade.load() ? length : 0;
    }
    std::mutex mutex;
    Pull pull;
    std::vector<Frame> history;
    std::size_t cursor = 0;
    std::size_t preroll = 0;
    std::size_t latency = 0;
    bool waiting = false;
    std::size_t clip_edge = 0;
    int width = 96;
    int remaining = 0;
    Frame origin{}, last{};
};

DspInterface::DspInterface(Core::System& system_) : system(system_) {}

DspInterface::~DspInterface() = default;

void DspInterface::SetSink(AudioCore::SinkType sink_type, std::string_view audio_device) {
    std::scoped_lock lock{sink_mutex};

    // Dispose of the current sink first to avoid contention.
    sink.reset();

    if (RewindDiagnostic::Enabled()) {
        sink = std::make_unique<RewindCaptureSink>();
    } else {
        if (RewindDiagnostic::VirtualOnly()) sink_type = SinkType::Null;
        sink = AudioCore::GetSinkDetails(sink_type).create_sink(audio_device);
    }
    route = std::make_shared<ForwardRoute>();
    route->Attach([this](s16* b, std::size_t n) { return OutputCallback(b, n); });
    sink->SetCallback([path = route](s16* b, std::size_t n) { path->Render(b, n); });
    time_stretcher.SetOutputSampleRate(sink->GetNativeSampleRate());
    if (output_paused) {
        sink->SetPaused(true);
    }
}

void DspInterface::ResetPendingCsnd() {
    std::scoped_lock lock{csnd_mutex};
    csnd_pending.clear();
    dsp_samples_since_csnd_frame = 0;
    csnd_frames_without_dsp = 0;
}

std::unique_ptr<RewindHandoff> DspInterface::ReleaseForward(
    std::vector<std::array<s16, 2>> pcm, bool allow_stretch, std::size_t lead) {
    std::scoped_lock lock{sink_mutex};
    if (!sink || !route || sink->ImmediateSubmission()) {
        RewindOutput(false);
        return {};
    }
    auto pending = std::make_unique<RewindHandoff>();
    route->Release(std::move(pcm), lead);
    route->CoverShortRestore(allow_stretch && enable_time_stretching.load());
    // No consumer can reach the old DSP now. A cancelled restore may hand
    // this same DSP back to the sink, so drop both sources of stale audio.
    fifo.Discard(fifo.Capacity());
    time_stretcher.Clear();
    rewind_output = false;
    performing_time_stretching = false;
    flushing_time_stretcher = false;
    rewind_start.store(NoEdge);
    rewind_end.store(NoEdge);
    was_direct_rewind = false;
    last_frame = {};
    stretch_input_ramp = {};
    stretch_output_ramp = {};
    pending->route = std::move(route);
    pending->sink = std::move(sink);
    pending->paused = output_paused;
    return pending;
}

void DspInterface::AdoptForward(std::unique_ptr<RewindHandoff> pending) {
    std::scoped_lock lock{sink_mutex};
    sink = std::move(pending->sink);
    route = std::move(pending->route);
    output_paused = pending->paused;
    time_stretcher.SetOutputSampleRate(sink->GetNativeSampleRate());
    route->Attach([this, priming = true, skipped = std::size_t{0}]
                  (s16* b, std::size_t n) mutable -> std::size_t {
        if (priming && route->Aligned() && !rewind_output) {
            const bool stretch = enable_time_stretching.load();
            if (stretch) {
                const auto count = fifo.Pop(stretch_pcm.data(), fifo.Capacity());
                time_stretcher.Prime(stretch_pcm.data(), count);
            }
            if (n == 0) return 0;
            const auto ahead = route->PlayedAhead();
            if (ahead > skipped) {
                const auto pending = ahead - skipped;
                if (stretch) {
                    skipped += time_stretcher.Skip(pending);
                } else {
                    const auto drop = std::min(pending, fifo.Size());
                    fifo.Discard(drop);
                    skipped += drop;
                }
            }
            const auto available = stretch ? time_stretcher.Ready() : fifo.Size();
            if (route->CanCover(n) && (skipped < ahead || available < n)) return 0;
            priming = false;
        }
        if (n == 0) return 0;
        if (priming) {
            const auto ready = fifo.Size();
            // Do not strand a short live prefix followed by held samples.
            // Keep its FIFO position until we can play a whole callback.
            // Stretching must continue to ingest samples while priming.
            if (!ready || (ready < n && n <= fifo.Capacity() && !enable_time_stretching &&
                           !rewind_output && route->CanCover(n))) {
                return 0;
            }
            priming = false;
        }
        return OutputCallback(b, n);
    });
}

Sink& DspInterface::GetSink() {
    ASSERT(sink);
    return *sink.get();
}

void DspInterface::EnableStretching(bool enable) {
    enable_time_stretching = enable;
}

void DspInterface::SetOutputPaused(bool paused) {
    std::scoped_lock lock{sink_mutex};
    if (output_paused == paused) {
        return;
    }
    output_paused = paused;
    if (sink) {
        sink->SetPaused(paused);
    }
}

void DspInterface::OutputFrame(StereoFrame16 frame) {
    std::scoped_lock lock{csnd_mutex};
    MixCsnd(frame);
    PushSamples(frame);
}

void DspInterface::OutputSample(std::array<s16, 2> sample) {
    std::scoped_lock lock{csnd_mutex};
    MixCsnd({&sample, 1});
    PushSamples({&sample, 1});
}

void DspInterface::OutputCsndFrame(const StereoFrame16& frame) {
    std::scoped_lock lock{csnd_mutex};

    if (dsp_samples_since_csnd_frame == 0) {
        csnd_frames_without_dsp++;
    } else {
        csnd_frames_without_dsp = 0;
    }
    dsp_samples_since_csnd_frame = 0;

    csnd_pending.insert(csnd_pending.end(), frame.begin(), frame.end());

    if (csnd_frames_without_dsp >= CsndFramesBeforeDspIdle) {
        // The DSP is not running, CSND is the only output.
        const std::vector<std::array<s16, 2>> samples(csnd_pending.begin(), csnd_pending.end());
        csnd_pending.clear();
        PushSamples(samples);
        return;
    }

    // The two clocks may drift a little, don't let CSND fall too far behind the DSP output.
    while (csnd_pending.size() > MaxCsndPendingSamples) {
        csnd_pending.pop_front();
    }
}

void DspInterface::MixCsnd(std::span<std::array<s16, 2>> samples) {
    // TODO(PabloMK7): Implement SIMD mixing here if possible.
    dsp_samples_since_csnd_frame += samples.size();
    for (auto& sample : samples) {
        if (csnd_pending.empty()) {
            break;
        }
        const auto& csnd = csnd_pending.front();
        for (std::size_t i = 0; i < 2; i++) {
            sample[i] = static_cast<s16>(std::clamp(sample[i] + csnd[i], -0x8000, 0x7FFF));
        }
        csnd_pending.pop_front();
    }
}

void DspInterface::PushSamples(std::span<const std::array<s16, 2>> samples) {
    if (!sink) {
        return;
    }

    system.RewindAudio(samples.data(), samples.size()); // local change: rewind sound
    if (sink->ImmediateSubmission()) {
        sink->PushSamples(samples.data(), samples.size());
    } else {
        fifo.Push(samples.data(), samples.size());
    }

    auto video_dumper = system.GetVideoDumper();
    if (video_dumper && video_dumper->IsDumping()) {
        for (const auto& sample : samples) {
            video_dumper->AddAudioSample(sample);
        }
    }
}

std::size_t DspInterface::RewindLatency() const {
    return route ? route->Latency() : 0;
}

void DspInterface::RewindOutput(bool on, std::span<const std::array<s16, 2>> first) {
    if (rewind_output.load() == on) {
        return;
    }
    if (on) {
        std::scoped_lock sink_lock{sink_mutex};
        if (route && sink && !sink->ImmediateSubmission()) {
            auto guard = route->BeginReverse();
            const auto buffered = fifo.Size() + (enable_time_stretching ? time_stretcher.Buffered() : 0);
            // Carry the real device pipeline forward rather than replaying the
            // same samples at the end of the bridge. Bound startup to one FIFO.
            const auto lead = std::clamp<std::size_t>(buffered,
                enable_time_stretching ? 6144 : 1536, fifo.Capacity() - 1);
            route->SaveLatency(lead);
            RewindDiagnostic::Emit('a', buffered);
            // Queued forward PCM must neither play nor consume the reverse budget.
            fifo.Discard(fifo.Capacity());
            fifo_low_fill = std::numeric_limits<std::size_t>::max();
            backlog_window_frames = 0;
            flushing_time_stretcher = false;
            performing_time_stretching = false;
            rewind_end.store(NoEdge);
            rewind_start.store(fifo.WritePosition());
            rewind_output = true;
            if (!first.empty()) fifo.Push(first.data(), first.size());
            return;
        }
        rewind_end.store(NoEdge);
        rewind_start.store(fifo.WritePosition());
    } else {
        rewind_end.store(fifo.WritePosition());
    }
    rewind_output = on;
}

// Consume only real FIFO frames. Empty callbacks must not advance a fade.
void DspInterface::FadeRewind(s16* samples, std::size_t count, std::size_t position) {
    constexpr std::size_t width = 96;
    const auto start = rewind_start.load();
    const auto end = rewind_end.load();
    if (start == NoEdge || count == 0) {
        return;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto frame = position + i;
        if (frame < start) {
            continue;
        }
        if (frame == start) {
            for (int ch = 0; ch < 2; ++ch) {
                fade_origin[ch] = i ? samples[2 * (i - 1) + ch] : last_frame[ch];
            }
        }
        if (end != NoEdge && frame >= end + width) {
            auto expected = start;
            rewind_start.compare_exchange_strong(expected, NoEdge);
            break;
        }
        for (int ch = 0; ch < 2; ++ch) {
            auto& sample = samples[2 * i + ch];
            if (frame >= end) {
                sample = static_cast<s16>(sample * static_cast<int>(frame - end + 1) / 96);
            } else {
                if (frame - start < width) {
                    const int gain = static_cast<int>(frame - start + 1);
                    sample = static_cast<s16>((fade_origin[ch] * (96 - gain) + sample * gain) / 96);
                }
                if (end - frame <= width) {
                    sample = static_cast<s16>(sample * static_cast<int>(end - frame - 1) / 96);
                }
            }
        }
    }
}

void DspInterface::RewindPush(std::span<const std::array<s16, 2>> samples) {
    if (!sink) {
        return;
    }
    if (sink->ImmediateSubmission()) {
        sink->PushSamples(samples.data(), samples.size());
    } else if (!rewind_output) {
        RewindOutput(true, samples);
    } else {
        fifo.Push(samples.data(), samples.size());
    }
}

std::size_t DspInterface::RewindFifoFill() const {
    return rewind_output ? fifo.Size() : 0;
}

bool DspInterface::RewindUsesFifo() const {
    return sink && !sink->ImmediateSubmission();
}

void DspInterface::DrainFifoBacklog(std::size_t num_frames) {
    // The emulation thread produces a video frame of audio at a time, so the FIFO only needs enough
    // headroom to smooth those bursts. Audio that stays in the FIFO for a whole window without
    // being needed remains queued during a stall or at stream start. That extra data delays all
    // later audio by its length, for the entire session.
    constexpr std::size_t window_frames = native_sample_rate;
    constexpr std::size_t kept_frames = native_sample_rate / 100;

    fifo_low_fill = std::min(fifo_low_fill, fifo.Size());
    backlog_window_frames += num_frames;
    if (backlog_window_frames < window_frames) {
        return;
    }
    if (fifo_low_fill > 2 * kept_frames) {
        const std::size_t excess = fifo_low_fill - kept_frames;
        fifo.Discard(excess);
        LOG_DEBUG(Audio, "Dropped {} frames of audio backlog", excess);
    }
    fifo_low_fill = std::numeric_limits<std::size_t>::max();
    backlog_window_frames = 0;
}

std::size_t DspInterface::OutputCallback(s16* buffer, std::size_t num_frames) {
    // Determine if we should stretch based on the current emulation speed.
    // TODO: Only activate audio stretching when emulation speed goes below 95% threshold
    //       (see #2487) -OS
    if (performing_time_stretching && !enable_time_stretching) {
        // If we just stopped stretching, flush the stretcher before returning to normal output.
        flushing_time_stretcher = true;
    }
    const bool fade = Settings::rewind_audio_fade.load();
    if (!fade) {
        stretch_input_ramp.remaining = 0;
        stretch_output_ramp.remaining = 0;
        was_direct_rewind = false;
    }
    const bool stretching = enable_time_stretching.load();
    const bool direct_rewind = rewind_output.load();
    performing_time_stretching = stretching && !direct_rewind;

    std::size_t frames_written = 0;
    if (performing_time_stretching) {
        const auto position = fifo.ReadPosition();
        auto& in = stretch_pcm;
        const auto num_in = fifo.Pop(in.data(), fifo.Capacity());
        // The stretched input and its delayed output have separate splice points.
        // Carry each ramp across callbacks, advancing only on actual samples.
        if (was_direct_rewind) {
            stretch_input_ramp.Start(last_stretch_input);
            stretch_output_ramp.Start(last_frame);
        }
        if (fade) {
            FadeRewind(in.data(), num_in, position);
            stretch_input_ramp.Apply(in.data(), num_in);
        }
        if (num_in) {
            last_stretch_input = {in[2 * num_in - 2], in[2 * num_in - 1]};
        }
        frames_written = time_stretcher.Process(in.data(), num_in, buffer, num_frames);
        if (fade) {
            stretch_output_ramp.Apply(buffer, frames_written);
        }
    } else {
        if (flushing_time_stretcher) {
            time_stretcher.Flush();
            frames_written = time_stretcher.Process(nullptr, 0, buffer, num_frames);
            flushing_time_stretcher = false;

            // Make sure any frames that did not fit are cleared from the time stretcher,
            // so that they do not bleed into the next time the stretcher is enabled.
            time_stretcher.Clear();
        }
        const auto position = fifo.ReadPosition();
        // A stretcher flush may already have written the beginning of this stereo buffer.
        const auto copied = fifo.Pop(buffer + 2 * frames_written, num_frames - frames_written);
        if (fade && frames_written == 0) {
            FadeRewind(buffer, copied, position);
        }
        frames_written += copied;
        if (!rewind_output) {
            DrainFifoBacklog(num_frames);
        }
    }

    was_direct_rewind = fade && direct_rewind && stretching;
    if (frames_written > 0) {
        std::memcpy(&last_frame[0], buffer + 2 * (frames_written - 1), 2 * sizeof(s16));
    }

    // Hold last emitted frame; this prevents popping.
    for (std::size_t i = frames_written; i < num_frames; i++) {
        std::memcpy(buffer + 2 * i, &last_frame[0], 2 * sizeof(s16));
    }

    // Implementation of the hardware volume slider
    // A cubic curve is used to approximate a linear change in human-perceived loudness
    const float linear_volume = std::clamp(Settings::Volume(), 0.0f, 1.0f);
    if (linear_volume != 1.0) {
        const float volume_scale_factor = linear_volume * linear_volume * linear_volume;
        for (std::size_t i = 0; i < num_frames; i++) {
            buffer[i * 2 + 0] = static_cast<s16>(buffer[i * 2 + 0] * volume_scale_factor);
            buffer[i * 2 + 1] = static_cast<s16>(buffer[i * 2 + 1] * volume_scale_factor);
        }
    }
    return frames_written;
}

} // namespace AudioCore
