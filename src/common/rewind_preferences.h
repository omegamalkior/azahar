#pragma once

#include <atomic>

namespace Settings {
// Global Qt preferences. Keep the shared Settings::Values layout unchanged.
inline std::atomic<bool> rewind_indicator{true};
inline constexpr bool RewindAudioFadeDefault = false;
inline std::atomic<bool> rewind_audio_fade{RewindAudioFadeDefault};
inline bool rewind_audio_fade_explicit = false; // Qt configuration thread only
} // namespace Settings
