// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: a GPU clock floor on Qualcomm's own Vulkan driver (VK_QCOM_queue_perf_hint).
//
// The GPU's governor follows its busy time. The game keeps the GPU idle while the CPU prepares the
// start of a frame, so the governor lowers the clock and every frame's GPU work then takes longer
// than it has to. The hint tells the kernel the lowest clock this queue's work may run at.
//
// BB_GPU_FLOOR=<percent of the highest clock> (default 100; 0: off, the driver's governor). The
// floor follows the device's temperature (AThermal, bbport_adpf.cpp): it is lifted from status
// "moderate" or a headroom of 0.95 up, and set again below "moderate" with a headroom under 0.85.
// Without a thermal readout (BB_ADPF=0, Android < 11) it stays off unless BB_GPU_FLOOR is set.
//
// Turnip has no such extension: the launcher (run-bionic.sh) passes BB_GPU_FLOOR on as
// TU_KGSL_PWR_CONSTRAINT when it is set, for a Turnip built with mesa-patches/0006 (not the bundled
// V39 driver). That one is fixed for the session: no thermal gate.

#pragma once

#include <vulkan/vulkan_core.h>

namespace BbGpuFloor {
/// After the device is made: vkQueueSetPerfHintQCOM (vkGetDeviceProcAddr), or null where the
/// extension is not enabled.
void Configure(PFN_vkVoidFunction set_perf_hint);
/// A thermal reading (bbport_adpf.cpp): AThermal status (0 none .. 6 shutdown), headroom (NaN:
/// unknown).
void NoteThermal(int status, float headroom);
/// True while a thermal readout is wanted for the floor (bbport_adpf.cpp starts its loop then).
bool WantsThermal();
/// Before a submission to `queue`, with the queue's submit lock held (Scheduler::submit_mutex):
/// applies a changed floor. Cheap when nothing changed.
void ApplyBeforeSubmit(VkQueue queue);
} // namespace BbGpuFloor
