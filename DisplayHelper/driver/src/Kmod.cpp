#include <mach/mach_types.h>
#include <mach/kmod.h>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOLib.h>

extern "C" kern_return_t _start(kmod_info_t *, void *);
extern "C" kern_return_t _stop(kmod_info_t *, void *);
extern "C" kern_return_t DisplayHelper_kern_start(kmod_info_t *, void *);
extern "C" kern_return_t DisplayHelper_kern_stop(kmod_info_t *, void *);

extern "C" {
KMOD_EXPLICIT_DECL(org.displayhelper.driver, xStringify(MODULE_VERSION), _start, _stop)
__attribute__((visibility("default"))) kmod_start_func_t *_realmain = DisplayHelper_kern_start;
__attribute__((visibility("default"))) kmod_stop_func_t *_antimain = DisplayHelper_kern_stop;
__attribute__((visibility("default"))) int _kext_apple_cc = 0;
}
