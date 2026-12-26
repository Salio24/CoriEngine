#pragma once

namespace Cori {
	namespace Profiling {
		/**
		 * @brief Mirrors the kernel GPU scheduler into Tracy as one GPU lane per hardware ring (gfx, compute, sdma, vcn...).
		 * @details Reads the gpu_scheduler tracepoints system-wide, so jobs from every process sharing a ring (compositor, encoder, browser) show up next to ours.
		 * \n Zone CPU start is the submit ioctl, CPU end is the moment the job was written to the ring, GPU span is ring occupancy - so Tracy's "CPU command setup time" reads as scheduler wait and "Delay to execution" as submit-to-hardware latency.
		 * \n Linux + drm_sched drivers only (amdgpu, xe, nouveau, panthor, ...). Needs kernel.perf_event_paranoid=-1 and o+r on /sys/kernel/tracing/events/gpu_scheduler. Does nothing without CORI_ENABLE_PROFILING.
		 */
		class GPUSchedulerTrace {
		public:
			static void Init();

			static void Shutdown();
		};
	}
}
