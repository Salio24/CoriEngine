#include "GPUBurn.hpp"

#include "Graphics/Vulkan/VulkanLayoutManager.hpp"
#include "Graphics/Vulkan/DeletionQueue.hpp"

namespace Cori {
	namespace Bench {
		void GPUBurn::Record(const vk::CommandBuffer cmb) {
			Graphics::GPUBurnSettings settings = Graphics::VulkanEngine::GetFrameSettings().burn;
			if (settings.TargetFps <= 0.0f) {
				return;
			}

			auto device = Graphics::VulkanEngine::GetLogicalDevice();
			if (!s_Queries) {
				auto [result, queries] = device.createQueryPool(vk::QueryPoolCreateInfo{ 
					.queryType = vk::QueryType::eTimestamp, 
					.queryCount = FRAMES_IN_FLIGHT * 2 
				});

				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to create the GPU burn query pool. Error: {}", vk::to_string(result));
				s_Queries = queries;
				Graphics::VulkanEngine::SetDebugName(s_Queries, "GPU burn timestamps");

				vk::BufferCreateInfo scratchInfo{
					.size = 16 * 1024,
					.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
					.sharingMode = vk::SharingMode::eExclusive
				};

				vma::AllocationCreateInfo scratchAlloc{
					.usage = vma::MemoryUsage::eAutoPreferDevice
				};

				s_Scratch = Graphics::VulkanBuffer::Create(Graphics::VulkanBuffer::CreateInfo{
					.bufferCreateInfo = &scratchInfo, 
					.allocationCreateInfo = &scratchAlloc, 
					.name = "GPU burn scratch"
				});

				s_Shader = Core::AssetManager2::Load<Graphics::ComputeShader>("enginedata://shaders/GPUBurn.json");

				s_TimestampPeriod = Graphics::VulkanEngine::GetPhysicalDeviceProperties().limits.timestampPeriod;

				CORI_CORE_INFO_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::Renderer }, "GPU burn pass on, burn.TargetFps {:.0f}.", settings.TargetFps);
			}

			uint32_t slot = Graphics::VulkanEngine::GetCurrentFrameInFlight();
			if (s_Pending[slot]) {
				std::array<uint64_t, 2> stamps{};
				auto result = device.getQueryPoolResults(s_Queries, slot * 2, 2, sizeof(stamps), stamps.data(), sizeof(uint64_t), vk::QueryResultFlagBits::e64);
				if (result == vk::Result::eSuccess) {
					double measuredMs = static_cast<double>(stamps[1] - stamps[0]) * s_TimestampPeriod * 1.0e-6;
					if (!settings.Freeze && measuredMs > 0.001) {
						double ratio = std::clamp(1000.0 / settings.TargetFps / measuredMs, 0.5, 2.0);
						s_Iterations = std::clamp(s_Iterations * std::sqrt(ratio), 16.0, 1.0e8);
					}

					CORI_PROFILER_PLOT("GPU burn (ms)", measuredMs);
				}
			}

			PC pc{
				.scratch = s_Scratch.GetBDA(), 
				.iterations = static_cast<uint32_t>(s_Iterations) 
			};

			device.resetQueryPool(s_Queries, slot * 2, 2);
			cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, s_Queries, slot * 2);
			{
				CORI_PROFILE_GPU_ZONE_C(Graphics::VulkanEngine::GetGraphicsGPUProfilerContext(), cmb, "GPU Burn", Cori::ProfileColors::GPUPass);
				Graphics::VulkanShaderManager::Bind(s_Shader.GetHandle(), cmb);
				cmb.pushConstants(Graphics::VulkanGlobalLayoutManager::GetGlobalPipelineLayout(), vk::ShaderStageFlagBits::eAll, 0, sizeof(PC), &pc);
				cmb.dispatch(settings.Groups, 1, 1);
			}
			cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, s_Queries, slot * 2 + 1);

			s_Pending[slot] = true;
		}

		void GPUBurn::Shutdown() {
			if (!s_Queries) {
				return;
			}

			Graphics::DeletionQueue::PushDeleter([queries = s_Queries] {
				Graphics::VulkanEngine::GetLogicalDevice().destroyQueryPool(queries);
			});
			Graphics::DeletionQueue::PushBuffer(s_Scratch);
			s_Shader = Core::AssetRef<Graphics::ComputeShader>(Core::Internal::EmptyRef);
			s_Scratch = {};
			s_Queries = nullptr;
			s_Pending = {};
		}
	}
}
