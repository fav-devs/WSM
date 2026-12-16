// Syntax-check shim (tests/guest/check_objc.sh): the ScreenCaptureKit API the guest's Objective-C uses, with the
// SDK's signatures (macOS 12.3+).
#pragma once
#import <Foundation/Foundation.h>
#include <CoreMedia/CoreMedia.h>
#ifndef API_AVAILABLE
#define API_AVAILABLE(...)
#endif
typedef NSInteger SCStreamOutputType;
enum { SCStreamOutputTypeScreen = 0 };
typedef NSInteger SCFrameStatus;
enum { SCFrameStatusComplete = 0, SCFrameStatusIdle = 1 };
extern NSString *const SCStreamFrameInfoStatus;
@interface SCWindow : NSObject
@property(readonly) CGWindowID windowID;
@property(readonly) CGRect frame;
@end
@interface SCShareableContent : NSObject
@property(readonly) NSArray<SCWindow *> *windows;
+ (void)getShareableContentExcludingDesktopWindows:(BOOL)x onScreenWindowsOnly:(BOOL)o
                                 completionHandler:(void (^)(SCShareableContent *c, NSError *e))h;
@end
@interface SCContentFilter : NSObject
- (instancetype)initWithDesktopIndependentWindow:(SCWindow *)w;
@end
@interface SCStreamConfiguration : NSObject
@property size_t width, height;
@property CMTime minimumFrameInterval;
@property NSInteger queueDepth;
@property BOOL showsCursor;
@property uint32_t pixelFormat;
@end
@class SCStream;
@protocol SCStreamOutput <NSObject>
@optional
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type;
@end
@protocol SCStreamDelegate <NSObject>
@optional
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error;
@end
@interface SCStream : NSObject
- (instancetype)initWithFilter:(SCContentFilter *)f configuration:(SCStreamConfiguration *)c delegate:(id<SCStreamDelegate>)d;
- (BOOL)addStreamOutput:(id<SCStreamOutput>)o type:(SCStreamOutputType)t sampleHandlerQueue:(dispatch_queue_t)q error:(NSError **)e;
- (void)startCaptureWithCompletionHandler:(void (^)(NSError *e))h;
- (void)stopCaptureWithCompletionHandler:(void (^)(NSError *e))h;
@end
