// Syntax-check shim (tests/guest/check_objc.sh): the macOS-only C APIs the guest's Objective-C uses, with
// the SDK's signatures, and AppKit/Foundation API newer than GNUstep's headers. Never used for a real build.
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFArray *CFArrayRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef const struct __CFNumber *CFNumberRef;
typedef const struct __CFBoolean *CFBooleanRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef int CFNumberType;
enum { kCFNumberIntType = 9 };
void CFRelease(CFTypeRef);
CFTypeID CFGetTypeID(CFTypeRef);
CFTypeID CFStringGetTypeID(void); CFTypeID CFArrayGetTypeID(void); CFTypeID CFNumberGetTypeID(void); CFTypeID CFBooleanGetTypeID(void);
bool CFNumberGetValue(CFNumberRef, CFNumberType, void *);
bool CFBooleanGetValue(CFBooleanRef);
typedef struct { double x, y; } CGPoint; typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
CGRect CGRectMake(double, double, double, double);
typedef struct CGImage *CGImageRef; typedef struct CGContext *CGContextRef; typedef struct CGColorSpace *CGColorSpaceRef;
extern const CFStringRef kCGColorSpaceSRGB;
CGColorSpaceRef CGColorSpaceCreateWithName(CFStringRef); void CGColorSpaceRelease(CGColorSpaceRef);
enum { kCGImageAlphaPremultipliedLast = 1, kCGBitmapByteOrder32Big = 4 << 12 };
CGContextRef CGBitmapContextCreate(void *, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t);
void *CGBitmapContextGetData(CGContextRef); size_t CGBitmapContextGetBytesPerRow(CGContextRef);
void CGContextDrawImage(CGContextRef, CGRect, CGImageRef); void CGContextRelease(CGContextRef);
size_t CGImageGetWidth(CGImageRef); size_t CGImageGetHeight(CGImageRef);
typedef uint32_t CGWindowID;
enum { kCGWindowListOptionAll = 0, kCGWindowListExcludeDesktopElements = 16, kCGNullWindowID = 0 };
CFArrayRef CGWindowListCopyWindowInfo(uint32_t, CGWindowID);
extern const CFStringRef kCGWindowLayer, kCGWindowBounds, kCGWindowOwnerPID;
typedef const struct __AXUIElement *AXUIElementRef;
typedef int AXError; enum { kAXErrorSuccess = 0 };
AXError AXUIElementCopyAttributeValue(AXUIElementRef, CFStringRef, CFTypeRef *);
AXError AXUIElementSetMessagingTimeout(AXUIElementRef, float);
AXUIElementRef AXUIElementCreateApplication(int);
AXUIElementRef AXUIElementCreateSystemWide(void);
AXError AXUIElementGetPid(AXUIElementRef, int *);
CFTypeID AXUIElementGetTypeID(void);
AXError AXUIElementPerformAction(AXUIElementRef, CFStringRef);
bool AXIsProcessTrusted(void);
bool AXIsProcessTrustedWithOptions(CFDictionaryRef options);
extern const CFStringRef kAXTrustedCheckOptionPrompt;
#define kAXTitleAttribute CFSTR("AXTitle")
#define kAXRoleAttribute CFSTR("AXRole")
#define kAXMenuRole CFSTR("AXMenu")
#define kAXMenuItemCmdModifiersAttribute CFSTR("AXMenuItemCmdModifiers")
#define kAXMenuItemCmdCharAttribute CFSTR("AXMenuItemCmdChar")
#define kAXMenuBarAttribute CFSTR("AXMenuBar")
#define kAXEnabledAttribute CFSTR("AXEnabled")
#define kAXChildrenAttribute CFSTR("AXChildren")
#define kAXPressAction CFSTR("AXPress")
#define kAXPositionAttribute CFSTR("AXPosition")
#define kAXSizeAttribute CFSTR("AXSize")
#define kAXValueAttribute CFSTR("AXValue")
#define kAXSubroleAttribute CFSTR("AXSubrole")
#define kAXDescriptionAttribute CFSTR("AXDescription")
#define kAXIdentifierAttribute CFSTR("AXIdentifier")
#define kAXFocusedAttribute CFSTR("AXFocused")
#define kAXMenuBarRole CFSTR("AXMenuBar")
typedef const struct __AXValue *AXValueRef;
typedef uint32_t AXValueType; enum { kAXValueCGPointType = 1, kAXValueCGSizeType = 2 };
bool AXValueGetValue(AXValueRef, AXValueType, void *);
AXError AXUIElementGetAttributeValueCount(AXUIElementRef, CFStringRef, CFIndex *);
CFTypeRef CFRetain(CFTypeRef);
typedef uint16_t UniChar; typedef unsigned long UniCharCount;
bool CFStringIsSurrogateHighCharacter(UniChar);
// Events.
typedef struct __CGEvent *CGEventRef; typedef struct __CGEventSource *CGEventSourceRef;
typedef uint32_t CGEventType; typedef uint32_t CGMouseButton; typedef uint32_t CGEventTapLocation;
typedef uint64_t CGEventFlags; typedef uint16_t CGKeyCode; typedef uint32_t CGEventField;
enum { kCGEventLeftMouseDown = 1, kCGEventLeftMouseUp = 2, kCGEventRightMouseDown = 3, kCGEventRightMouseUp = 4, kCGEventMouseMoved = 5 };
enum { kCGMouseButtonLeft = 0, kCGMouseButtonRight = 1 };
enum { kCGHIDEventTap = 0 };
enum { kCGMouseEventClickState = 1 };
CGEventRef CGEventCreateMouseEvent(CGEventSourceRef, CGEventType, CGPoint, CGMouseButton);
CGEventRef CGEventCreateKeyboardEvent(CGEventSourceRef, CGKeyCode, bool);
void CGEventPost(CGEventTapLocation, CGEventRef);
void CGEventSetIntegerValueField(CGEventRef, CGEventField, int64_t);
void CGEventSetFlags(CGEventRef, CGEventFlags);
void CGEventKeyboardSetUnicodeString(CGEventRef, UniCharCount, const UniChar *);
CGPoint CGPointMake(double, double);
// Displays and windows.
typedef uint32_t CGDirectDisplayID;
CGDirectDisplayID CGMainDisplayID(void);
CGRect CGDisplayBounds(CGDirectDisplayID);
bool CGPreflightScreenCaptureAccess(void);
CFDictionaryRef CGSessionCopyCurrentDictionary(void);
extern const CFStringRef kCGSessionOnConsoleKey, kCGSessionLoginDoneKey;
const void *CFDictionaryGetValue(CFDictionaryRef, const void *);
bool CGRequestScreenCaptureAccess(void);
bool CGPreflightPostEventAccess(void);
bool CGRequestPostEventAccess(void);
bool CGRectMakeWithDictionaryRepresentation(CFDictionaryRef, CGRect *);
enum { kCGWindowListOptionOnScreenOnly = 1, kCGWindowListOptionIncludingWindow = 8 };
extern const CFStringRef kCGWindowNumber, kCGWindowAlpha, kCGWindowOwnerName, kCGWindowName;
bool CGRectContainsPoint(CGRect, CGPoint);
enum { kCGEventLeftMouseDragged = 6 };
enum { kCGEventFlagMaskShift = 0x00020000 };
AXError AXUIElementSetAttributeValue(AXUIElementRef, CFStringRef, CFTypeRef);
extern const CFBooleanRef kCFBooleanTrue, kCFBooleanFalse;
#define kAXWindowsAttribute CFSTR("AXWindows")
#define kAXMainAttribute CFSTR("AXMain")
#define kAXRaiseAction CFSTR("AXRaise")
#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString(s))
// Gestures on a clock, displays, window moves (wsm_apps.m).
#define kAXFocusedWindowAttribute CFSTR("AXFocusedWindow")
#define kAXFocusedApplicationAttribute CFSTR("AXFocusedApplication")
AXValueRef AXValueCreate(AXValueType, const void *);
typedef int32_t CGError; enum { kCGErrorSuccess = 0 };
typedef struct CGDisplayMode *CGDisplayModeRef;
CGError CGGetActiveDisplayList(uint32_t, CGDirectDisplayID *, uint32_t *);
CGError CGGetDisplaysWithPoint(CGPoint, uint32_t, CGDirectDisplayID *, uint32_t *);
bool CGDisplayIsMain(CGDirectDisplayID);
CGDisplayModeRef CGDisplayCopyDisplayMode(CGDirectDisplayID);
double CGDisplayModeGetRefreshRate(CGDisplayModeRef);
void CGDisplayModeRelease(CGDisplayModeRef);
double CGRectGetMidX(CGRect); double CGRectGetMidY(CGRect);
typedef enum { QOS_CLASS_USER_INTERACTIVE = 0x21, QOS_CLASS_USER_INITIATED = 0x19, QOS_CLASS_DEFAULT = 0x15, QOS_CLASS_UTILITY = 0x11 } qos_class_t;
#include <pthread.h>
int pthread_attr_set_qos_class_np(pthread_attr_t *, qos_class_t, int);
typedef enum { CLOCK_UPTIME_RAW_SHIM = 8 } wsm_shim_clock;
#define CLOCK_UPTIME_RAW CLOCK_UPTIME_RAW_SHIM
uint64_t clock_gettime_nsec_np(int);
typedef struct dispatch_semaphore_s *dispatch_semaphore_t;
typedef uint64_t dispatch_time_t;
typedef long dispatch_once_t;
void dispatch_once(dispatch_once_t *, void (^)(void));
#define DISPATCH_TIME_NOW 0ull
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
typedef const struct __CFData *CFDataRef;
const uint8_t *CFDataGetBytePtr(CFDataRef); CFIndex CFDataGetLength(CFDataRef);
typedef struct CGDataProvider *CGDataProviderRef;
CGDataProviderRef CGImageGetDataProvider(CGImageRef); CFDataRef CGDataProviderCopyData(CGDataProviderRef);
void CGImageRelease(CGImageRef);
id CFBridgingRelease(CFTypeRef);
typedef uint32_t CGWindowListOption; typedef uint32_t CGWindowImageOption;
enum { kCGWindowImageBoundsIgnoreFraming = 1, kCGWindowImageNominalResolution = 16 };
extern const CGRect CGRectNull; extern const CGRect CGRectZero;
CGRect CGRectIntersection(CGRect, CGRect); bool CGRectIsNull(CGRect); CGRect CGRectOffset(CGRect, double, double);
double CGRectGetMaxX(CGRect); bool CGRectIntersectsRect(CGRect, CGRect);
size_t CGDisplayModeGetPixelWidth(CGDisplayModeRef);
size_t CGDisplayModeGetPixelHeight(CGDisplayModeRef);
int pthread_detach(pthread_t);
#define DISPATCH_QUEUE_SERIAL ((void *)0)
dispatch_semaphore_t dispatch_semaphore_create(long);
long dispatch_semaphore_wait(dispatch_semaphore_t, dispatch_time_t);
long dispatch_semaphore_signal(dispatch_semaphore_t);
dispatch_time_t dispatch_time(dispatch_time_t, int64_t);
typedef void *dispatch_queue_t;
dispatch_queue_t dispatch_get_main_queue(void);
void dispatch_async(dispatch_queue_t, void (^)(void));
void dispatch_after(dispatch_time_t, dispatch_queue_t, void (^)(void));
dispatch_queue_t dispatch_queue_create(const char *, void *);
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
// AppKit/Foundation API newer than GNUstep's headers.
#ifdef __OBJC__
#import <AppKit/AppKit.h>
#define NSProgressPublishingHandler WSM_NSProgressPublishingHandler
#define NSProgressUnpublishingHandler WSM_NSProgressUnpublishingHandler
#undef nil
#define nil ((void *)0)
#undef YES
#define YES __objc_yes
#undef NO
#define NO __objc_no
typedef NSString *NSPasteboardType;
extern NSString *const NSWorkspaceDidHideApplicationNotification, *const NSWorkspaceDidUnhideApplicationNotification, *const NSWorkspaceActiveSpaceDidChangeNotification;
extern NSString *const NSPasteboardNameDrag, *const NSPasteboardURLReadingFileURLsOnlyKey, *const NSPasteboardTypeFileURL;
extern NSString *const NSWorkspaceDidActivateApplicationNotification;
enum { NSCompositingOperationCopy = 1 };
enum { NSBitmapImageFileTypePNG = 4 };
@interface NSPasteboard (Shim)
- (BOOL)writeObjects:(NSArray *)objects;
- (NSInteger)clearContents;
- (NSArray *)readObjectsForClasses:(NSArray *)classes options:(NSDictionary *)options;
@end
@interface NSBitmapImageRep (Shim)
- (instancetype)initWithCGImage:(CGImageRef)cg;
@end
@interface NSImage (Shim)
- (CGImageRef)CGImageForProposedRect:(NSRect *)r context:(id)c hints:(NSDictionary *)h;
@end
@interface NSFileManager (Shim)
- (NSArray<NSURL *> *)URLsForDirectory:(NSSearchPathDirectory)d inDomains:(NSSearchPathDomainMask)m;
@end
@interface NSWorkspaceOpenConfiguration : NSObject
+ (instancetype)configuration;
@end
@interface NSWorkspace (Shim)
- (NSURL *)URLForApplicationWithBundleIdentifier:(NSString *)b;
- (void)openApplicationAtURL:(NSURL *)u configuration:(NSWorkspaceOpenConfiguration *)c completionHandler:(void (^)(id app, NSError *e))h;
@end
@interface NSTask (Shim)
@property (copy) NSURL *executableURL;
- (BOOL)launchAndReturnError:(NSError **)e;
@end
typedef void (^NSProgressUnpublishingHandler)(void);
typedef NSProgressUnpublishingHandler (^NSProgressPublishingHandler)(NSProgress *progress);
@interface NSProgress (Shim)
@property (readonly, getter=isFinished) BOOL finished;
@property (readonly, getter=isCancelled) BOOL cancelled;
@property (readonly, getter=isIndeterminate) BOOL indeterminate;
+ (id)wsm_addSubscriberForFileURL:(NSURL *)url withPublishingHandler:(NSProgressPublishingHandler)h;
#define addSubscriberForFileURL wsm_addSubscriberForFileURL
@end
#endif
