#pragma once
#include "VulkanEngine.hpp"

namespace Cori {
	namespace Graphics {
		enum class FrameUseBits : VkFlags {
			eNone = 0x0,
			eDramLink = 0x00000002,
			ePCIeLink = 0x00000004,
			eCoreAndCache = 0x00000008,
			eAll = eDramLink | ePCIeLink | eCoreAndCache
		};

		using FrameUseFlags = vk::Flags<FrameUseBits>;

		class FrameScheduler {
		public:
			static void AfterFenceWait();

			static void BeginFrameWriteWindow();

			static void EndFrameWriteWindow();

			[[nodiscard]] static uint32_t SetFrameUsage(const FrameUseFlags usage);

			static void LiftFrameUsage(const uint32_t ticket);

			[[nodiscard]] static uint32_t UsageEpoch();

			static void WaitUsageEpochChanged(const uint32_t old);

			[[nodiscard]] static std::atomic<uint32_t>& UsageEpochForRing();

			[[nodiscard]] static uint32_t HostCopySlotEpoch();

			static void WaitHostCopySlotEpochChanged(const uint32_t old);

			static void BumpHostCopySlotEpoch();

			static void WaitWhileFrameUsesAnyOf(const FrameUseFlags usage);

			static void WaitWhileFrameUsesAllOf(FrameUseFlags usage);

			static bool IsUsed(const FrameUseFlags usage);

		private:
			static void PublishUsage();

			static constexpr uint32_t s_MaxUsages{ 32 };

			static inline std::mutex s_UsageLock;
			static inline std::array<FrameUseFlags, s_MaxUsages> s_Usages{};
			static inline uint32_t s_TakenUsages{ 0 };

			static inline std::atomic<FrameUseFlags> s_InUse;
			static inline std::atomic<uint32_t> s_UsageEpoch;
			static inline std::atomic<uint32_t> s_HostCopySlotEpoch;

			static inline std::deque<std::pair<std::chrono::steady_clock::time_point, double>> s_WriteWindows;
			static inline std::deque<std::pair<std::chrono::steady_clock::time_point, double>> s_Frames;
			static inline std::vector<double> s_Scratch;
			static inline std::optional<std::chrono::steady_clock::time_point> s_LastFrameStart;
			static inline std::optional<std::chrono::steady_clock::time_point> s_WriteWindowStart;

			static inline std::atomic<double> m_FrameP10Ms;
			static inline std::atomic<double> m_WriteWindowP10Ms;

			static constexpr double s_AccumSecs{ 1.0 };
		};
	}
}

namespace vk {
	template<> struct FlagTraits<Cori::Graphics::FrameUseBits> {
		using WrappedType = VkFlags;
		static VULKAN_HPP_CONST_OR_CONSTEXPR bool isBitmask = true;
		static VULKAN_HPP_CONST_OR_CONSTEXPR Flags<Cori::Graphics::FrameUseBits> allFlags = Cori::Graphics::FrameUseBits::eAll;
	};
}