/* kmod_info.c - entry points of WsmBus.kext: a pure IOKit kext (libkmodc++ provides _start/_stop, which run the C++
 * constructors); the personality (WsmBusPCI) attaches to the device by itself, so there is nothing to do at load. */
#include <mach/mach_types.h>
#include <mach/kmod.h>
#include <libkern/libkern.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.wsm.kext.WsmBus, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
