#include "Safety.hpp"
#include <cassert>
#include <cstdio>

int main() {
    // Default-enabled unless Safe Mode (-x) or -dhoff
    assert(dhpolicy::active(false, false));
    assert(!dhpolicy::active(true, false));
    assert(!dhpolicy::active(false, true));
    assert(!dhpolicy::active(true, true));

    // Brightness default-enabled when active, unless -dhnobrightness
    assert(dhpolicy::brightnessEnabled(true, false));
    assert(!dhpolicy::brightnessEnabled(true, true));
    assert(!dhpolicy::brightnessEnabled(false, false));
    assert(!dhpolicy::brightnessEnabled(false, true));

    // Audio default-enabled when active, unless -dhnoaudio
    assert(dhpolicy::audioEnabled(true, false));
    assert(!dhpolicy::audioEnabled(true, true));
    assert(!dhpolicy::audioEnabled(false, false));
    assert(!dhpolicy::audioEnabled(false, true));

    puts("PASS: default-enabled fail-safe boot/brightness/audio policy");
}
