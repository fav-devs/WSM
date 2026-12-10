/* Linux stand-in for <mach/mach.h> (type-check only, see IOKit/IOKitLib.h). */
#ifndef WSM_STUB_MACH_H
#define WSM_STUB_MACH_H
typedef unsigned int mach_port_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
mach_port_t mach_task_self(void);
#define MACH_PORT_NULL 0
#endif
