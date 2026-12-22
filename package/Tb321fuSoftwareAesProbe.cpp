// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS: registers the TB321FU software AES-CBC provider (UniXNU drivers/SoftwareAES,
// NativeAES compiled with -DNATIVE_AES_DARWIN26=1 for the 26C5035r IOAESAccelerator
// class layout). AppleImage4 waits for an IOAESAccelerator service without a limit;
// this board has no AES hardware node, so the software provider is published here.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
// 0 not run, 1 started (NativeAES registered itself), negative: the step that failed.
extern "C" volatile int tb321fu_software_aes_state = 0;

namespace {

void fail(int step)
{
	tb321fu_software_aes_state = -step;
	IOLog("SoftwareAES: not started (%d)\n", -step);
	thread_terminate(current_thread());
}

void worker(void *, wait_result_t)
{
	// The family has no personality on this board; loading it makes the parent class
	// before NativeAES registers.
	const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
	if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
		fail(1);
	}
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		fail(2);
	}
	native_aes_static_init();
	if (OSMetaClass::postModLoad(handle)) {
		fail(3);
	}
	OSObject *object = OSMetaClass::allocClassWithName("NativeAES");
	IOService *aes = OSDynamicCast(IOService, object);
	IOService *parent = IOService::getResourceService();
	if (!aes || !parent || !aes->init()) {
		OSSafeReleaseNULL(object);
		fail(4);
	}
	if (!aes->attach(parent)) {
		aes->release();
		fail(5);
	}
	// NativeAES::start runs the NIST known-answer tests and registers the service only when they pass.
	if (!aes->start(parent)) {
		aes->detach(parent);
		aes->release();
		fail(6);
	}
	aes->release();
	tb321fu_software_aes_state = 1;
	IOLog("SoftwareAES: IOAESAccelerator registered\n");
	thread_terminate(current_thread());
}

}  // namespace

extern "C" void tb321fu_software_aes_probe(void)
{
	thread_t thread = nullptr;
	if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		tb321fu_software_aes_state = -7;
	}
}
