/*
 * kpi_probe_iokit.cpp - link-only probe (never loaded): IOKit / IOPCIFamily symbols a
 * kext needs to drive our own PCI device (BAR mapping, MSI, DMA buffers).
 * The function below is never called; it only makes the linker record the imports.
 */
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMemoryDescriptor.h>

extern "C" const void *wsmfs_probe_iokit_refs(OSObject *owner, IOService *provider, OSObject *any);

extern "C" const void *
wsmfs_probe_iokit_refs(OSObject *owner, IOService *provider, OSObject *any)
{
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, any);
	if (pci != nullptr) {
		(void)pci->configRead32((UInt8)0);
		(void)pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
		(void)pci->setMemoryEnable(true);
	}
	(void)IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut,
	    1024 * 1024, 0xFFFFFFFFFFFFF000ULL);
	(void)IOInterruptEventSource::interruptEventSource(owner, nullptr, provider, 0);
	(void)IOFilterInterruptEventSource::filterInterruptEventSource(owner, nullptr, nullptr,
	    provider, 0);
	(void)IOWorkLoop::workLoop();
	(void)IOMemoryDescriptor::withAddressRange(0, 4096, kIODirectionIn, kernel_task);
	IOSleep(1);
	return IOPCIDevice::metaClass;
}
