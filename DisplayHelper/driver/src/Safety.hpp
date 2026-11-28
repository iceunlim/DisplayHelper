#pragma once

// Pure boot policy so the fail-safe gates can be unit-tested on the host.
// Default-enabled: active unless Safe Mode (-x) or -dhoff is passed.
// Brightness and audio can each be disabled independently.
namespace dhpolicy {
inline bool active(bool safeMode, bool disabled) {
    return !safeMode && !disabled;
}

inline bool brightnessEnabled(bool active, bool noBrightnessArgument) {
    return active && !noBrightnessArgument;
}

inline bool audioEnabled(bool active, bool noAudioArgument) {
    return active && !noAudioArgument;
}
}
