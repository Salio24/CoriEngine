#pragma once
#include "Graphics/Vulkan/VulkanBuffer.hpp"
#include "Graphics/Vulkan/VulkanShaderManager.hpp"

namespace Cori {
	namespace Bench {
		class GPUBurn {
			struct PC {
				uint64_t scratch{};
				uint32_t iterations{};
			};

		public:
			static void Record(const vk::CommandBuffer cmb);

			static void Shutdown();

		private:
			static inline Core::AssetRef<Graphics::ComputeShader> s_Shader{ Core::Internal::EmptyRef };
			static inline vk::QueryPool s_Queries{};
			static inline Graphics::VulkanBuffer s_Scratch{};
			static inline std::array<bool, FRAMES_IN_FLIGHT> s_Pending{};
			static inline double s_Iterations{ 4096.0 };
			static inline double s_TimestampPeriod{ 0.0 };
		};
	}
}
