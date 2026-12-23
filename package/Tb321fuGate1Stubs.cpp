// SPDX-License-Identifier: BSD-2-Clause-Patent
// Remaining board hooks required by the shared arm64e kernel closure on macOS 27.3.
// Real Novatek NT36523N touch, SPMI/PDC hardware buttons, and ADSP SEE sensors
// are provided by Tb321fuTouchProbe.cpp, Tb321fuButtons.cpp, and Tb321fuSensors.cpp.
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <mach/boolean.h>

extern "C" {

// ArmCpu.cpp (board startup patch) reports the local CNTKCTL snapshot and
// processor_start result through these two side-effect-free observers.
static uint32_t first_control[8];
static int32_t processor_result[8];
static unsigned processor_returned = 0;

void tb321fu_core_timebase(unsigned cpu, unsigned control)
{
	if (cpu >= 8) {
		return;
	}
	uint32_t missing = 0;
	__atomic_compare_exchange_n(&first_control[cpu], &missing,
	    (control & 0x203ffU) | 0x80000000U, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

void tb321fu_processor_result(unsigned cpu, int rc)
{
	if (cpu == 0 || cpu >= 8) {
		return;
	}
	__atomic_store_n(&processor_result[cpu], rc, __ATOMIC_RELAXED);
	__atomic_fetch_or(&processor_returned, 1u << cpu, __ATOMIC_RELEASE);
}

void (*arm64_platform_sleep_hook)(boolean_t) = nullptr;

void native_exit_trace(int pid, const char *name, int status)
{
	(void)pid;
	(void)name;
	(void)status;
}

}
