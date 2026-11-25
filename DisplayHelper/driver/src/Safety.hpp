#pragma once

// Pure boot policy so the fail-safe gates can be unit-tested on the host.
namespace dhpolicy {
inline bool active(bool safeMode, bool enabled) {
    return !safeMode && enabled;
}

inline bool audioEnabled(bool active, bool audioArgument, bool noAudioArgument) {
    return active && audioArgument && !noAudioArgument;
}
}
