// SPDX-License-Identifier: BSD-2-Clause-Patent
// Remaining board hooks required by the shared arm64e kernel closure on macOS 27.3.
// Real Novatek NT36523N touch and SPMI/PDC hardware buttons are provided by
// Tb321fuTouchProbe.cpp and Tb321fuButtons.cpp.
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <mach/boolean.h>

extern "C" {

int nt01_sensor_snapshot(unsigned index, unsigned *generation, uint32_t values[3], uint64_t *ticks)
{
	(void)index;
	(void)generation;
	if (values != nullptr) {
		values[0] = values[1] = values[2] = 0;
	}
	if (ticks != nullptr) {
		*ticks = 0;
	}
	return 0;
}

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
