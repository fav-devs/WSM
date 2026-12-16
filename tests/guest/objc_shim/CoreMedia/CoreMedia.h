// Syntax-check shim (tests/guest/check_objc.sh): the CoreMedia and CoreVideo names the guest's Objective-C uses.
#pragma once
#include <CoreGraphics/CoreGraphics.h>
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
CMTime CMTimeMake(int64_t, int32_t);
extern const CMTime kCMTimeZero;
typedef struct opaqueCMSampleBuffer *CMSampleBufferRef;
CFArrayRef CMSampleBufferGetSampleAttachmentsArray(CMSampleBufferRef, bool);
CFIndex CFArrayGetCount(CFArrayRef);
const void *CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
enum { kCVPixelFormatType_32BGRA = 0x42475241 };
