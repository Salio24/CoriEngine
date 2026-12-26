#pragma once

#ifdef CORI_ENABLE_PROFILING
#include <tracy/TracyVulkan.hpp>

namespace Cori {
	using GPUProfilerContext = tracy::VkCtx*;
}

#define CORI_PROFILE_GPU_CONTEXT(physicalDevice, device, resetQueryPool, getTimeDomains, getTimestamps) TracyVkContextHostCalibrated(static_cast<VkPhysicalDevice>(physicalDevice), static_cast<VkDevice>(device), resetQueryPool, getTimeDomains, getTimestamps)
#define CORI_PROFILE_GPU_CONTEXT_NAME(ctx, name) do { if (ctx) { TracyVkContextName(ctx, name, static_cast<uint16_t>(sizeof(name) - 1)); } } while(0)
#define CORI_PROFILE_GPU_CONTEXT_DESTROY(ctx) do { if (ctx) { TracyVkDestroy(ctx); (ctx) = nullptr; } } while(0)
#define CORI_PROFILE_GPU_COLLECT(ctx) do { if (ctx) { TracyVkCollectHost(ctx); } } while(0)

#define CORI_PROFILE_GPU_ZONE(ctx, cmdbuf, name) SuppressVarShadowWarning( TracyVkNamedZone(ctx, ___cori_gpu_zone, static_cast<VkCommandBuffer>(cmdbuf), name, (ctx) != nullptr) )
#define CORI_PROFILE_GPU_ZONE_C(ctx, cmdbuf, name, color) SuppressVarShadowWarning( TracyVkNamedZoneC(ctx, ___cori_gpu_zone, static_cast<VkCommandBuffer>(cmdbuf), name, color, (ctx) != nullptr) )
#define CORI_PROFILE_GPU_ZONE_CP(part, ctx, cmdbuf, name, color) SuppressVarShadowWarning( TracyVkNamedZoneC(ctx, ___cori_gpu_zone, static_cast<VkCommandBuffer>(cmdbuf), name, color, (ctx) != nullptr && CORI_PROFILE_PART_ENABLED(part)) )
#define CORI_PROFILE_GPU_ZONE_DYNAMIC_NAME_CP(part, ctx, cmdbuf, name, color) std::string_view TracyConcat(__cori_gpu_name, TracyLine){ name }; SuppressVarShadowWarning( tracy::VkCtxScope ___cori_gpu_zone(ctx, TracyLine, TracyFile, strlen(TracyFile), TracyFunction, strlen(TracyFunction), TracyConcat(__cori_gpu_name, TracyLine).data(), TracyConcat(__cori_gpu_name, TracyLine).size(), static_cast<VkCommandBuffer>(cmdbuf), (ctx) != nullptr && CORI_PROFILE_PART_ENABLED(part)) )

namespace Cori {
	class GPUProfilerSpanZone {
	public:
		void Begin(const GPUProfilerContext ctx, const vk::CommandBuffer cmdbuf, const tracy::SourceLocationData* srcloc) {
			m_Zone.emplace(ctx, srcloc, static_cast<VkCommandBuffer>(cmdbuf), ctx != nullptr);
		}

		void End() {
			m_Zone.reset();
		}

		[[nodiscard]] bool IsOpen() const {
			return m_Zone.has_value();
		}

	private:
		std::optional<tracy::VkCtxScope> m_Zone;
	};
}

#define CORI_PROFILE_GPU_SPAN_BEGIN_C(span, ctx, cmdbuf, name, color) do { static constexpr tracy::SourceLocationData __cori_gpu_span_srcloc{ name, TracyFunction, TracyFile, static_cast<uint32_t>(TracyLine), color }; (span).Begin(ctx, cmdbuf, &__cori_gpu_span_srcloc); } while(0)
#define CORI_PROFILE_GPU_SPAN_END(span) (span).End()

#else

namespace Cori {
	using GPUProfilerContext = void*;

	class GPUProfilerSpanZone {
	public:
		[[nodiscard]] bool IsOpen() const { return false; }
	};
}

#define CORI_PROFILE_GPU_CONTEXT(physicalDevice, device, resetQueryPool, getTimeDomains, getTimestamps) nullptr
#define CORI_PROFILE_GPU_CONTEXT_NAME(ctx, name)
#define CORI_PROFILE_GPU_CONTEXT_DESTROY(ctx)
#define CORI_PROFILE_GPU_COLLECT(ctx)

#define CORI_PROFILE_GPU_ZONE(ctx, cmdbuf, name)
#define CORI_PROFILE_GPU_ZONE_C(ctx, cmdbuf, name, color)
#define CORI_PROFILE_GPU_ZONE_CP(part, ctx, cmdbuf, name, color)
#define CORI_PROFILE_GPU_ZONE_DYNAMIC_NAME_CP(part, ctx, cmdbuf, name, color)

#define CORI_PROFILE_GPU_SPAN_BEGIN_C(span, ctx, cmdbuf, name, color)
#define CORI_PROFILE_GPU_SPAN_END(span)

#endif

namespace Cori {
	namespace ProfileColors {
		inline constexpr uint32_t GPUFrame    = 0x304878; // dk blue  - whole frame command buffer
		inline constexpr uint32_t GPUPass     = 0x4878B0; // md blue  - render graph pass
		inline constexpr uint32_t GPUTransfer = 0x108848; // dk green - streaming line copy
		inline constexpr uint32_t GPUBarrier  = 0x986018; // brown    - barriers / layout transitions
		inline constexpr uint32_t GPUSync     = 0x585858; // dk grey  - per-frame sync pumps

		inline constexpr uint32_t GPURingOwn           = 0x3C8CC8; // blue     - our job on a hardware ring
		inline constexpr uint32_t GPURingOwnKernel     = 0x8C64C8; // violet   - kernel job on our behalf (VM update, clear, move)
		inline constexpr uint32_t GPURingForeign       = 0x707070; // grey     - another process's job
		inline constexpr uint32_t GPURingForeignKernel = 0x505050; // dk grey  - kernel job on another process's behalf
		inline constexpr uint32_t GPURingBlocked       = 0xE0A020; // amber    - our job held back by another job's fence
		inline constexpr uint32_t GPURingBlockedByOwn  = 0xC040C0; // magenta  - another process's job held back by ours
		inline constexpr uint32_t GPUBufferMove        = 0xD04030; // red      - buffer migrated between VRAM / GTT / system
		inline constexpr uint32_t GPUThrottle          = 0xF07020; // orange   - SMU throttler state changed
	}
}
