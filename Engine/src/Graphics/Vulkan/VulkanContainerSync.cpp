#include "VulkanContainerSync.hpp"

namespace Cori {
	namespace Graphics {
		void VulkanContainerSync::Init() {
			CORI_CORE_ASSERT(!s_Instance, "VulkanScatterUploader is already initialized.");
			s_Instance = std::unique_ptr<VulkanContainerSync>(new VulkanContainerSync());
		}

		void VulkanContainerSync::Shutdown() {
			s_Instance.reset();
		}

		VulkanContainerSync& VulkanContainerSync::Get() {
			CORI_CORE_ASSERT(s_Instance, "Calling VulkanScatterUploader::Get but it was already destroyed or not yet created.");
			return *s_Instance;
		}

		void VulkanContainerSync::RegisterContainer(void* thisPtr, std::function_ref<void()> gatherFn, std::function_ref<void(vk::CommandBuffer)> copyFn, std::function_ref<void(vk::CommandBuffer)> scatterFn) {
			Get().m_RegisteredContainerCallbacks.insert_or_assign(reinterpret_cast<uint64_t>(thisPtr), Funcs{ .gatherFn = gatherFn, .copyFn = copyFn, .scatterFn = scatterFn });
		}

		void VulkanContainerSync::DeregisterContainer(void* thisPtr) {
			Get().m_RegisteredContainerCallbacks.erase(reinterpret_cast<uint64_t>(thisPtr));
		}

		void VulkanContainerSync::RunGathers() {
			for (auto& funcs : Get().m_RegisteredContainerCallbacks | std::ranges::views::values) {
				funcs.gatherFn();
			}
		}

		void VulkanContainerSync::RunCopies(vk::CommandBuffer cmb) {
			for (auto& funcs : Get().m_RegisteredContainerCallbacks | std::ranges::views::values) {
				funcs.copyFn(cmb);
			}
		}

		void VulkanContainerSync::RunScatterDispatches(vk::CommandBuffer cmb) {
			for (auto& funcs : Get().m_RegisteredContainerCallbacks | std::ranges::views::values) {
				funcs.scatterFn(cmb);
			}
		}

		VulkanContainerSync::VulkanContainerSync() = default;

		VulkanContainerSync::~VulkanContainerSync() = default;
	}
}