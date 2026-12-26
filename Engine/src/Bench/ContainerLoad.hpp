#pragma once
#include "Graphics/RendererSettings.hpp"
#include "Graphics/Vulkan/VulkanUploadSubsystem.hpp"

namespace Cori {
	namespace Bench {
		class ContainerLoad {
			template <uint32_t BYTES>
			struct alignas(16) Element {
				std::array<uint32_t, BYTES / sizeof(uint32_t)> words;
			};

			template <uint32_t BYTES>
			using Storage = Graphics::VulkanGPUSyncedSequentialStorage<Element<BYTES>, Graphics::QueueUsageFlagBits::eGraphics, vk::BufferUsageFlagBits::eShaderDeviceAddress, "Container load", false>;

		public:
			static void Write(const Graphics::ContainerLoadSettings& settings);

			static void Shutdown();

		private:
			static constexpr uint32_t s_GoldenRatioPrime{ 2654435761u };
			static constexpr uint32_t s_SlotHashPrime{ 2246822519u };

			static inline std::optional<std::tuple<Storage<16>, Storage<64>, Storage<112>, Storage<256>>> s_Containers;
			static inline uint32_t s_Frame{ 0 };
			static inline Graphics::ContainerLoadSettings s_LoggedSettings{};
		};
	}
}
