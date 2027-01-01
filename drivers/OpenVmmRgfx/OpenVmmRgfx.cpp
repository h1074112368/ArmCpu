// SPDX-License-Identifier: BSD-2-Clause-Patent
// OpenVmmRgfx: the reims-graphics Metal accelerator of the OpenVMM guest.
//
// The ported reims-vgpu guest kext accelerator (RgfxAccelerator, a second IOService on the 1234:5247 device that
// publishes IOAccelerator with MetalPluginName=reims-graphics) and the slim ReimsGraphics device core that carries
// the control ring (ReimsGraphics.hpp). package/SourceStorage.cpp calls native_openvmm_rgfx_register() once the
// storage classes are in, after native_openvmm_pcie_register() (which loads IOPCIFamily); OpenVmmPcie.cpp's report
// thread calls native_openvmm_rgfx_start(reims) once the reims device is enumerated. Boot-arg openvmm-rgfx=0
// disables both.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "ReimsGraphics.hpp"
#include "RgfxAccelerator.hpp"

extern "C" kmod_info_t g_kernel_kmod_info;

// The static initializers of the ported translation units (build-openvmm-rgfx.py globalizes each __GLOBAL__sub_I_*).
extern "C" void rgfxInitReimsGraphics(void) __asm__("__GLOBAL__sub_I_ReimsGraphics.cpp");
extern "C" void rgfxInitAccelerator(void) __asm__("__GLOBAL__sub_I_RgfxAccelerator.cpp");
extern "C" void rgfxInitUserClient(void) __asm__("__GLOBAL__sub_I_RgfxAcceleratorUserClient.cpp");

// Where the start-up got to, for the serial log and the debugger.
volatile uint32_t openvmm_rgfx_stage;

static ReimsGraphics *gReimsDevice;
static RgfxAccelerator *gRgfxAccelerator;

static bool openvmmRgfxEnabled()
{
	uint32_t enabled = 1;
	return PE_parse_boot_argn("openvmm-rgfx", &enabled, sizeof(enabled)) ? enabled != 0 : true;
}

extern "C" void native_openvmm_rgfx_register(void);

void native_openvmm_rgfx_register(void)
{
	if (openvmm_rgfx_stage != 0 || !openvmmRgfxEnabled())
		return;
	openvmm_rgfx_stage = 1;
	// The classes this driver derives from are the collection's: IOAccelerator lives in IOGraphicsFamily.
	OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
	const OSSymbol *name = OSSymbol::withCString("IOAccelerator");
	const OSMetaClass *family = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
	if (name != nullptr)
		name->release();
	if (family == nullptr) {
		IOLog("OpenVmmRgfx: IOGraphicsFamily load failed %x\n", status);
		openvmm_rgfx_stage = 0x100;
		return;
	}
	// Our classes' static constructors (the archive carries them as late objects).
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (handle == nullptr) {
		openvmm_rgfx_stage = 0x200;
		return;
	}
	rgfxInitReimsGraphics();
	rgfxInitAccelerator();
	rgfxInitUserClient();
	kern_return_t meta = OSMetaClass::postModLoad(handle);
	if (meta != KERN_SUCCESS) {
		IOLog("OpenVmmRgfx: postModLoad %x\n", meta);
		openvmm_rgfx_stage = 0x300;
		return;
	}
	openvmm_rgfx_stage = 2;
}

// Starts the core and the accelerator on the reims PCI device; true once the core owns the device's rings (the
// caller then leaves the device to this driver rather than to OpenVmmReimsProbe).
extern "C" bool native_openvmm_rgfx_start(IOPCIDevice *reims);

bool native_openvmm_rgfx_start(IOPCIDevice *reims)
{
	if (openvmm_rgfx_stage != 2 || reims == nullptr)
		return false;
	openvmm_rgfx_stage = 3;
	// The control-ring core: the device's rings, interrupt and feature negotiation, then display 0's scanout.
	ReimsGraphics *device = OSTypeAlloc(ReimsGraphics);
	const char *step = (device == nullptr || !device->init()) ? "init"
	                   : !device->attach(reims)                  ? "attach"
	                   : !device->start(reims)                   ? "start"
	                                                             : nullptr;
	if (step != nullptr) {
		IOLog("OpenVmmRgfx: ReimsGraphics %s failed\n", step);
		openvmm_rgfx_stage = 0x400;
		if (device != nullptr) {
			device->detach(reims);
			device->release();
		}
		return false;
	}
	gReimsDevice = device;
	openvmm_rgfx_stage = 4;
	// The Metal accelerator on the same PCI device; its start watches for the installed bundle and registers.
	RgfxAccelerator *accel = OSTypeAlloc(RgfxAccelerator);
	step = (accel == nullptr || !accel->init()) ? "init"
	       : !accel->attach(reims)               ? "attach"
	       : !accel->start(reims)                ? "start"
	                                             : nullptr;
	if (step != nullptr) {
		IOLog("OpenVmmRgfx: RgfxAccelerator %s failed\n", step);
		openvmm_rgfx_stage = 0x500;
		if (accel != nullptr) {
			accel->detach(reims);
			accel->release();
		}
		return true;
	}
	gRgfxAccelerator = accel;
	openvmm_rgfx_stage = 5;
	IOLog("OpenVmmRgfx: accelerator attached and started (stage %u)\n", openvmm_rgfx_stage);
	return true;
}

// Presents an IOSurface's host device texture on the reims display (RGFX_CMD_PRESENT_SURFACE); NativeLegacyDisplay calls this for
// wide-gamut swaps whose guest pages do not hold the GPU's pixels.
extern "C" bool native_openvmm_rgfx_present_surface(OSObject *surface);

bool native_openvmm_rgfx_present_surface(OSObject *surface)
{
	return gReimsDevice != nullptr && gReimsDevice->presentSurface(surface);
}
