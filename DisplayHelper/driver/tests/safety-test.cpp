#include "Safety.hpp"
#include <cassert>
#include <cstdio>

int main() {
    assert(!dhpolicy::active(false, false));
    assert(!dhpolicy::active(true, false));
    assert(!dhpolicy::active(true, true));
    assert(dhpolicy::active(false, true));

    assert(!dhpolicy::audioEnabled(false, true, false));
    assert(!dhpolicy::audioEnabled(true, false, false));
    assert(!dhpolicy::audioEnabled(true, true, true));
    assert(dhpolicy::audioEnabled(true, true, false));
    puts("PASS: fail-safe boot/audio policy");
}
