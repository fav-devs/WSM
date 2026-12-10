/*
 * kmod_info.c - kext entry points for WsmFsClient.kext (C++ kext: libkmodc++ provides _start/_stop, which call
 * _realmain/_antimain after the kernel has run the C++ constructors). Start registers the "wsmfs" VFS; the IOKit
 * personality (WsmFsPCI) attaches to the device independently. Stop fails while a wsmfs volume is mounted.
 */
#include "wsmfs_kern.h"

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
kern_return_t wsmfs_kext_start(kmod_info_t *ki, void *data);
kern_return_t wsmfs_kext_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.wsm.kext.WsmFsClient, "1.1.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = wsmfs_kext_start;
__private_extern__ kmod_stop_func_t *_antimain = wsmfs_kext_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;

kern_return_t
wsmfs_kext_start(kmod_info_t *ki, void *data)
{
	int err;

	(void)ki;
	(void)data;
	err = wsmfs_chan_globals_init();
	if (err) {
		WSMFS_LOG("globals init failed: %d", err);
		return KERN_FAILURE;
	}
	err = wsmfs_vfs_register();
	if (err) {
		wsmfs_chan_globals_fini();
		return KERN_FAILURE;
	}
	WSMFS_LOG("registered file system \"wsmfs\" (selftest %d)", WSMFS_SELFTEST);
	return KERN_SUCCESS;
}

kern_return_t
wsmfs_kext_stop(kmod_info_t *ki, void *data)
{
	int err;

	(void)ki;
	(void)data;
	err = wsmfs_vfs_unregister();
	if (err) {
		WSMFS_LOG("cannot unload: vfs_fsremove %d (still mounted?)", err);
		return KERN_FAILURE;
	}
#if WSMFS_SELFTEST
	wsmfs_fake_fini();
#endif
	wsmfs_chan_globals_fini();
	WSMFS_LOG("unregistered");
	return KERN_SUCCESS;
}
