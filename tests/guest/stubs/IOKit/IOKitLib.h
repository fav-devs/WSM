/* Linux stand-in for <IOKit/IOKitLib.h>: just enough declarations to type-check libwsmbus (tests/memory/run.sh).
 * Never linked: the real library is only built on macOS. */
#ifndef WSM_STUB_IOKITLIB_H
#define WSM_STUB_IOKITLIB_H
#include <stddef.h>
#include <stdint.h>
#include <mach/mach.h>
typedef mach_port_t io_object_t, io_service_t, io_connect_t;
typedef const void *CFMutableDictionaryRef;
#define IO_OBJECT_NULL ((io_object_t)0)
#define kIOMainPortDefault ((mach_port_t)0)
#define kIOReturnNotFound ((kern_return_t)0xe00002f0)
#define kIOReturnBusy ((kern_return_t)0xe00002d5)
#define kIOReturnNotPermitted ((kern_return_t)0xe00002e2)
#define kIOReturnNotPrivileged ((kern_return_t)0xe00002c1)
#define kIOReturnNotReady ((kern_return_t)0xe00002d8)
#define kIOReturnBadArgument ((kern_return_t)0xe00002c2)
#define kIOReturnUnsupported ((kern_return_t)0xe00002c7)
CFMutableDictionaryRef IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t main, CFMutableDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, mach_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
                                        uint64_t *output, uint32_t *outputCnt);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
                                        size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
                                  const void *inputStruct, size_t inputStructCnt, uint64_t *output, uint32_t *outputCnt,
                                  void *outputStruct, size_t *outputStructCnt);
#endif
