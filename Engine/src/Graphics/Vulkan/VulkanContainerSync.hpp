#pragma once

namespace Cori {
	namespace Graphics {
		class VulkanContainerSync {
			struct Funcs {
				std::function_ref<void()> gatherFn;
				std::function_ref<void(vk::CommandBuffer)> copyFn;
				std::function_ref<void(vk::CommandBuffer)> scatterFn;
			};
		public:
			static void Init();

			static void Shutdown();

			static VulkanContainerSync& Get();

			static void RegisterContainer(void* thisPtr, std::function_ref<void()> gatherFn, std::function_ref<void(vk::CommandBuffer)> copyFn, std::function_ref<void(vk::CommandBuffer)> scatterFn);

			static void DeregisterContainer(void* thisPtr);

			static void RunGathers();

			static void RunCopies(vk::CommandBuffer cmb);

			static void RunScatterDispatches(vk::CommandBuffer cmb);

			~VulkanContainerSync();

		private:
			VulkanContainerSync();

			std::unordered_map<uint64_t, Funcs> m_RegisteredContainerCallbacks;

			static inline std::unique_ptr<VulkanContainerSync> s_Instance{ nullptr };
		};
	}
}
