// Syntax-check shim (tests/guest/check_objc.sh): GNUstep wants this header; a declaration is enough.
#pragma once
void *_Block_copy(const void *);
void _Block_release(const void *);
#define Block_copy(x) ((__typeof(x))_Block_copy((const void *)(x)))
#define Block_release(x) _Block_release((const void *)(x))
