#include "VulkanTextureManager.hpp"
#include "Core/Application.hpp"
#include "Core/IO.hpp"
#include "Graphics/AssetIO.hpp"
#include <lz4.h>
#include <zstd.h>

#include "FrameScheduler.hpp"
#include "VulkanStreamingLine2.hpp"

namespace Cori {
	namespace Graphics {
		std::unique_ptr<VulkanTextureManager> VulkanTextureManager::s_Instance{ nullptr };

		namespace {
			constexpr std::array s_Rgba8ViewFormats{ vk::Format::eR8G8B8A8Srgb, vk::Format::eR8G8B8A8Unorm };

			constexpr vk::ImageFormatListCreateInfo s_Rgba8FormatList{
				.viewFormatCount = static_cast<uint32_t>(s_Rgba8ViewFormats.size()),
				.pViewFormats = s_Rgba8ViewFormats.data()
			};

			constexpr std::array s_Bc3ViewFormats{ vk::Format::eBc3SrgbBlock, vk::Format::eBc3UnormBlock };

			constexpr vk::ImageFormatListCreateInfo s_Bc3FormatList{
				.viewFormatCount = static_cast<uint32_t>(s_Bc3ViewFormats.size()),
				.pViewFormats = s_Bc3ViewFormats.data()
			};

			constexpr std::array s_Bc7ViewFormats{ vk::Format::eBc7SrgbBlock, vk::Format::eBc7UnormBlock };

			constexpr vk::ImageFormatListCreateInfo s_Bc7FormatList{
				.viewFormatCount = static_cast<uint32_t>(s_Bc7ViewFormats.size()),
				.pViewFormats = s_Bc7ViewFormats.data()
			};

			[[nodiscard]] const vk::ImageFormatListCreateInfo* FormatListFor(const vk::Format format) {
				switch (format) {
				case vk::Format::eBc3SrgbBlock: return &s_Bc3FormatList;
				case vk::Format::eBc7SrgbBlock: return &s_Bc7FormatList;
				case vk::Format::eBc3UnormBlock: return &s_Bc3FormatList;
				case vk::Format::eBc7UnormBlock: return &s_Bc7FormatList;
				default: return &s_Rgba8FormatList;
				}
			}

			[[nodiscard]] vk::Format UnormViewFormat(const vk::Format format) {
				switch (format) {
				case vk::Format::eBc3SrgbBlock: return vk::Format::eBc3UnormBlock;
				case vk::Format::eBc7SrgbBlock: return vk::Format::eBc7UnormBlock;
				case vk::Format::eBc3UnormBlock: return vk::Format::eBc3UnormBlock;
				case vk::Format::eBc7UnormBlock: return vk::Format::eBc7UnormBlock;
				default: return vk::Format::eR8G8B8A8Unorm;
				}
			}

			[[nodiscard]] bool HostCopySupports(const vk::Format format) {
				const auto properties = VulkanEngine::GetPhysicalDevice().getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(format);
				return static_cast<bool>(properties.get<vk::FormatProperties3>().optimalTilingFeatures & vk::FormatFeatureFlagBits2::eHostImageTransferEXT);
			}
		}

		VulkanTextureManager::VulkanTextureManager() {
			vk::ImageCreateInfo imageCreateInfo {
				.pNext = &s_Rgba8FormatList,
				.flags = vk::ImageCreateFlagBits::eMutableFormat,
				.imageType = vk::ImageType::e2D,
				.format = vk::Format::eR8G8B8A8Srgb,
				.extent = vk::Extent3D{ 8, 8, 1 },
				.mipLevels = 1,
				.arrayLayers = 1,
				.samples = vk::SampleCountFlagBits::e1,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};

			vma::AllocationCreateInfo allocInfo {
				.usage = vma::MemoryUsage::eAuto
			};

			VulkanImage::CreateInfo whiteTextureCreateInfo {
				.imageCreateInfo = &imageCreateInfo,
				.allocationCreateInfo = &allocInfo,
				.name = "White placeholder texture"
			};

			VulkanImage::CreateInfo missingTextureCreateInfo {
				.imageCreateInfo = &imageCreateInfo,
				.allocationCreateInfo = &allocInfo,
				.name = "Missing texture placeholder texture"
			};

			m_TexturePool.Reserve(VulkanGlobalLayoutManager::GetMaxTextures());
			m_Samplers.reserve(VulkanGlobalLayoutManager::GetMaxSamplers());

			m_GPUAssetTables.Resize(VulkanGlobalLayoutManager::GetMaxTextures());
			m_FreeTextureDescriptorSlots.resize(VulkanGlobalLayoutManager::GetMaxTextures() - 2);

			uint32_t counter = VulkanGlobalLayoutManager::GetMaxTextures() - 1;
			for (auto& index : m_FreeTextureDescriptorSlots) {
				index = counter--;
			}

			Texture2 missingTexturePlaceholder;
			Texture2 whiteTexture;

			missingTexturePlaceholder.image = VulkanImage::Create(missingTextureCreateInfo);
			whiteTexture.image = VulkanImage::Create(whiteTextureCreateInfo);

			VulkanImage::ImageViewKey viewKey{
				.type = vk::ImageViewType::e2D,
				.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 }
			};

			missingTexturePlaceholder.view = missingTexturePlaceholder.image.GetView(viewKey);
			whiteTexture.view = whiteTexture.image.GetView(viewKey);
			m_PlaceholderView = missingTexturePlaceholder.view;
			m_WhiteView = whiteTexture.view;

			VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(s_PlaceholderTextureDescriptorIndex, m_PlaceholderView);
			VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(s_WhiteTextureDescriptorIndex, m_WhiteView);

			std::vector<Byte> missingData(256);
			std::vector<Byte> whiteData(256, 0xFF);

			for (uint32_t i = 0; i < 64; i++) {
				uint32_t x =  i % 8;
				uint32_t y =  floor(i / 8);

				bool top  = y < 4;
				bool left = x < 4;

				bool isBlack = (top && left) || (!top && !left);

				missingData[i * 4] = isBlack ? 0x00 : 0xFF;
				missingData[i * 4 + 1] = 0x00;
				missingData[i * 4 + 2] = isBlack ? 0x00 : 0xFF;
				missingData[i * 4 + 3] = 0xFF;
			}

			VulkanStreamingLine::ImageUploadRange uploadRange{
				.offset = { 0, 0, 0 },
				.extent = { 8, 8, 1 },
				.subresourceLayers = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 }
			};

			std::array<VulkanStreamingLine::GenericUpload, 2> uploads;

			uploads[0] = {
				.resourceUpload = VulkanStreamingLine::ImageUpload{ whiteTexture.image, uploadRange, vk::ImageLayout::eShaderReadOnlyOptimal, VulkanEngine::GetGraphicsQueueFamilyIndex() },
				.data = whiteData
			};

			uploads[1] = {
				.resourceUpload = VulkanStreamingLine::ImageUpload{ missingTexturePlaceholder.image, uploadRange, vk::ImageLayout::eShaderReadOnlyOptimal, VulkanEngine::GetGraphicsQueueFamilyIndex() },
				.data = missingData
			};

			auto ticket = VulkanStreamingLine::SubmitUploads(uploads);

			m_PlaceholderTexture = m_HandleAllocator.Allocate();
			m_WhiteTexture = m_HandleAllocator.Allocate();

			m_HandleAllocator.AddRef(m_PlaceholderTexture);
			m_HandleAllocator.AddRef(m_WhiteTexture);

			m_TexturePool.EmplaceAt(m_PlaceholderTexture.GetIndex(), missingTexturePlaceholder);
			m_TexturePool.EmplaceAt(m_WhiteTexture.GetIndex(), whiteTexture);

			auto& table = m_GPUAssetTables[m_PlaceholderTexture.GetIndex()];
			table.descriptorIndex = s_PlaceholderTextureDescriptorIndex;
			table.version = m_PlaceholderTexture.GetVersion();

			auto& table_ = m_GPUAssetTables[m_WhiteTexture.GetIndex()];
			table_.descriptorIndex = s_WhiteTextureDescriptorIndex;
			table_.version = m_WhiteTexture.GetVersion();

			CORI_CORE_ASSERT(ticket, "Failed to submit uploads for white or placeholder texture to streaming line. Error: {}", to_string(ticket.error()));

			VulkanEngine::AddWaitTimelineSemaphore(VulkanStreamingLine::GetTimelineSemaphoreHandle(), ticket.value(), vk::PipelineStageFlagBits::eAllCommands);

			for (uint32_t i = 2; i < VulkanGlobalLayoutManager::GetMaxTextures() - 2; i++) {
				VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(i, m_PlaceholderView);
			}

			vk::SamplerCreateInfo samplerInfo{
				.magFilter = vk::Filter::eNearest,
				.minFilter = vk::Filter::eNearest,
				.mipmapMode = vk::SamplerMipmapMode::eNearest,
				.addressModeU = vk::SamplerAddressMode::eClampToEdge,
				.addressModeV = vk::SamplerAddressMode::eClampToEdge,
				.addressModeW = vk::SamplerAddressMode::eClampToEdge,
				.anisotropyEnable = vk::False
			};

			auto [result, sampler] = VulkanEngine::GetLogicalDevice().createSampler(samplerInfo);
			CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to create sampler. Error: {}", vk::to_string(result));

			VulkanGlobalLayoutManager::UpdateSamplerDescriptor(0, sampler);
			m_Samplers.push_back(sampler);
			m_SamplerMap.insert({ samplerInfo, 0 });
			m_SamplerAliases.insert({ "Default", 0 });

			LoadSamplers();

			auto canHostCopyToDstLayout = [] {
				vk::PhysicalDeviceHostImageCopyPropertiesEXT hostCopyProperties{};
				vk::PhysicalDeviceProperties2 properties{ .pNext = &hostCopyProperties };
				VulkanEngine::GetPhysicalDevice().getProperties2(&properties);

				std::vector<vk::ImageLayout> layouts(hostCopyProperties.copyDstLayoutCount);
				hostCopyProperties.pCopyDstLayouts = layouts.data();
				VulkanEngine::GetPhysicalDevice().getProperties2(&properties);
				return std::ranges::contains(layouts, s_DstLayout);
			};

			m_CanUseHostImageCopy = VulkanEngine::Get().HasReBar() && VulkanEngine::Get().HasHostImageCopy() && canHostCopyToDstLayout();
			if (!m_CanUseHostImageCopy) {
				CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Host image copy will not be used, textures will be uploaded through the streaming line. It needs resizable BAR ({}), the host image copy feature ({}) and host copies into '{}'.", VulkanEngine::Get().HasReBar(), VulkanEngine::Get().HasHostImageCopy(), vk::to_string(s_DstLayout));
			}
		}

		VulkanTextureManager::~VulkanTextureManager() {
			for (auto& texture : m_TexturePool) {
				if (texture.image.m_Image) {
					DeletionQueue::PushImage(texture.image);
				}
			}

			for (auto& sampler : m_Samplers) {
				if (sampler) {
					VulkanEngine::GetLogicalDevice().destroySampler(sampler);
				}
			}

			if (m_TextureMemoryPool) {
				DeletionQueue::PushPool(m_TextureMemoryPool);
			}
		}

		void VulkanTextureManager::Init() {
			CORI_CORE_ASSERT(!s_Instance, "VulkanTextureManager is already initialized.");
			s_Instance = std::unique_ptr<VulkanTextureManager>(new VulkanTextureManager());
		}

		void VulkanTextureManager::Shutdown() {
			s_Instance.reset();
		}

		void VulkanTextureManager::AllocateMemoryPool() {
			auto device = VulkanEngine::GetLogicalDevice();

			vk::ImageCreateInfo sampleHIC{
				.pNext = &s_Rgba8FormatList,
				.flags = vk::ImageCreateFlagBits::eMutableFormat,
				.imageType = vk::ImageType::e2D,
				.format = vk::Format::eR8G8B8A8Srgb,
				.extent = { 4096, 4096, 1 },
				.mipLevels = 1,
				.arrayLayers = 1,
				.samples = vk::SampleCountFlagBits::e1,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eHostTransferEXT | vk::ImageUsageFlagBits::eSampled,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};

			vk::ImageCreateInfo sampleReg{
				.pNext = &s_Rgba8FormatList,
				.flags = vk::ImageCreateFlagBits::eMutableFormat,
				.imageType = vk::ImageType::e2D,
				.format = vk::Format::eR8G8B8A8Srgb,
				.extent = { 4096, 4096, 1 },
				.mipLevels = 1,
				.arrayLayers = 1,
				.samples = vk::SampleCountFlagBits::e1,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};

			auto pickMemoryType = [&] -> std::optional<std::pair<uint32_t, bool>> {
				if (Get().m_CanUseHostImageCopy) {
					auto [result, memoryType] = VulkanEngine::GetAllocator().findMemoryTypeIndexForImageInfo(sampleHIC, vma::AllocationCreateInfo{
						.usage = vma::MemoryUsage::eAuto,
						.requiredFlags = vk::MemoryPropertyFlagBits::eDeviceLocal | vk::MemoryPropertyFlagBits::eHostVisible
					});

					if (result == vk::Result::eSuccess) {
						return std::make_pair(memoryType, true);
					}
				}

				auto [result, memoryType] = VulkanEngine::GetAllocator().findMemoryTypeIndexForImageInfo(sampleReg, vma::AllocationCreateInfo{
					.usage = vma::MemoryUsage::eAuto,
					.requiredFlags = vk::MemoryPropertyFlagBits::eDeviceLocal
				});

				if (result == vk::Result::eSuccess) {
					return std::make_pair(memoryType, false);
				}

				return std::nullopt;
			};

			auto memType = pickMemoryType();
			if (!memType) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to find a device local memory type for the texture memory pool, textures will be allocated without a pool.");
				return;
			}

			uint32_t blocksCanFit;

			auto blockBytes = g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB * 1024 * 1024;

			if (memType.value().second) {
				blocksCanFit = VulkanEngine::Get().GetFreeBarAmmount() / blockBytes;
			} else {
				blocksCanFit = VulkanEngine::Get().GetFreeVramAmmount() / blockBytes;
			}

			if (blocksCanFit == 0) {
				//TODO: idk do something ig
			}

			uint32_t blocksWant = std::ceil(static_cast<float>(g_GraphicsMemoryConfig.TextueMemoryPoolTotalSizeMiB * 1024 * 1024) / static_cast<float>(blockBytes));

			uint32_t blocks = std::min(blocksCanFit, blocksWant);

			auto [result, pool] = VulkanEngine::GetAllocator().createPool(vma::PoolCreateInfo{
				.memoryTypeIndex = memType.value().first,
				.blockSize = blockBytes,
				.minBlockCount = blocks
			});

			if (result != vk::Result::eSuccess) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to create the texture memory pool in memory type {} with {} blocks of {} MiB, textures will be allocated without a pool. Error: {}", memType.value().first, blocks, g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, vk::to_string(result));
				return;
			}

			Get().m_TextureMemoryPool = pool;
			Get().m_PoolMemoryType = memType.value().first;
			Get().m_PoolBlockBytes = blockBytes;

			if (!memType.value().second) {
				if (Get().m_CanUseHostImageCopy) {
					Get().m_CanUseHostImageCopy = false;
					CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "No device local and host visible memory type was found for host image copy targets, host image copy will not be used and textures will be uploaded through the streaming line.");
				}

				CORI_CORE_INFO_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Created the texture memory pool without host image copy support in memory type {}, {} blocks of {} MiB ({} MiB allocated, {} MiB requested).", memType.value().first, blocks, g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, blocks * g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, g_GraphicsMemoryConfig.TextueMemoryPoolTotalSizeMiB);
				return;
			}

			std::vector<vma::Allocation> fillers;
			std::vector<vk::DeviceMemory> memories;
			for (uint32_t i = 0; i < blocks; i++) {
				vma::AllocationInfo info;
				auto [result, allocation] = VulkanEngine::GetAllocator().allocateMemory(vk::MemoryRequirements{ .size = blockBytes, .alignment = 4096, .memoryTypeBits = 1u << memType.value().first }, vma::AllocationCreateInfo{ .pool = Get().m_TextureMemoryPool }, &info);
				if (result != vk::Result::eSuccess) {
					CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to allocate filler {} of {} ({} MiB) in the texture memory pool, the rest of the pool will not be prefaulted. Error: {}", i + 1, blocks, g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, vk::to_string(result));
					break;
				}

				fillers.push_back(allocation);
				if (std::ranges::find(memories, info.deviceMemory) == memories.end()) {
					memories.push_back(info.deviceMemory);
				}
			}

			uint64_t touched = 0;
			for (const auto memory : memories) {
				auto [mapResult, mapped] = device.mapMemory(memory, 0, VK_WHOLE_SIZE);
				if (mapResult != vk::Result::eSuccess) {
					CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to map a {} MiB block of the texture memory pool, it will not be prefaulted. Error: {}", g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, vk::to_string(mapResult));
					continue;
				}

				for (uint64_t offset = 0; offset < blockBytes; offset += 4096) {
					*(static_cast<volatile Byte*>(mapped) + offset) = Byte{ 0 };
				}

				touched += blockBytes;
			}

			for (const vma::Allocation allocation : fillers) {
				VulkanEngine::GetAllocator().freeMemory(allocation);
			}

			CORI_CORE_INFO_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Created the texture memory pool with host image copy support in memory type {}, {} blocks of {} MiB ({} MiB allocated, {} MiB requested, {} MiB prefaulted).", memType.value().first, blocks, g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, blocks * g_GraphicsMemoryConfig.TextueMemoryPoolBlockSizeMiB, g_GraphicsMemoryConfig.TextueMemoryPoolTotalSizeMiB, touched / (1024 * 1024));
		}

		VulkanTextureManager& VulkanTextureManager::Get() {
			CORI_CORE_ASSERT(s_Instance, "Calling VulkanTextureManager::Get but it was already destroyed or not yet created.");
			return *s_Instance;
		}

		void VulkanTextureManager::AllocateExtras(const Core::Handle<Texture2> handle) {
			CORI_CORE_ASSERT(handle.GetIndex() < VulkanGlobalLayoutManager::GetMaxTextures(), "Out of texture slots");
		}

		void VulkanTextureManager::BindAsset(const Core::Handle<Texture2> handle, const Core::AssetID id, const uint32_t vectorKey) {
			Get().m_HandleAllocator.BindAsset(handle, id, vectorKey);
		}

		uint32_t VulkanTextureManager::BumpGeneration(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.BumpGeneration(handle);
		}

		bool VulkanTextureManager::IsHandleValid(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.IsHandleValid(handle);
		}

		Core::AssetID VulkanTextureManager::GetAssetID(const Core::Handle<Texture2> handle) {
			CORI_CORE_ASSERT(IsHandleValid(handle), "Handle passed to GetAssetID in VulkanTextureManager is invalid.");
			return Get().m_HandleAllocator.GetBoundAssetID(handle);
		}

		bool VulkanTextureManager::TryAddRef(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.TryAddRef(handle);
		}

		void VulkanTextureManager::AddRef(const Core::Handle<Texture2> handle) {
			Get().m_HandleAllocator.AddRef(handle);
		}

		void VulkanTextureManager::RemoveRef(const Core::Handle<Texture2> handle) {
			Get().m_HandleAllocator.RemoveRef(handle);
		}

		void VulkanTextureManager::SetAssetStatus(const Core::Handle<Texture2> handle, const AssetStatus newStatus) {
			Get().m_HandleAllocator.SetAssetStatus(handle, newStatus);
		}

		AssetStatus VulkanTextureManager::GetAssetStatus(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.GetAssetStatus(handle);
		}

		uint32_t VulkanTextureManager::GetIdentityVersion(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.GetIdentityVersion(handle);
		}

		std::expected<std::pair<Core::AssetDependencySet, uint32_t>, ErrorCode> VulkanTextureManager::TryReadDependencies(const Core::Handle<Texture2> handle) {
			return Get().m_HandleAllocator.TryReadDependencies(handle);
		}

		std::expected<void, ErrorCode> VulkanTextureManager::RequestImGuiBinding(const Core::Handle<Texture2> handle) {
			if (!IsHandleValid(handle)) {
				return std::unexpected(ErrorCode::eInvalidHandle);
			}

			if (handle.GetIndex() < Get().m_ImGuiDescriptorSets.size() && Get().m_ImGuiDescriptorSets[handle.GetIndex()].load(std::memory_order_acquire) != 0) {
				return std::unexpected(ErrorCode::eRedundantCall);
			}

			std::lock_guard lk(Get().m_ImGuiBindingMutex);
			if (std::ranges::find(Get().m_PendingImGuiBindings, handle) == Get().m_PendingImGuiBindings.end()) {
				Get().m_PendingImGuiBindings.emplace_back(handle);
			}

			return {};
		}

		std::optional<ImTextureID> VulkanTextureManager::GetImGuiBinding(const Core::Handle<Texture2> handle) {
			if (handle.GetIndex() >= Get().m_ImGuiDescriptorSets.size()) {
				return std::nullopt;
			}

			const uint64_t raw = Get().m_ImGuiDescriptorSets[handle.GetIndex()].load(std::memory_order_acquire);
			if (raw == 0) {
				return std::nullopt;
			}

			return reinterpret_cast<ImTextureID>(reinterpret_cast<VkDescriptorSet>(raw));
		}

		void VulkanTextureManager::ProcessImGuiBindingRequests() {

			{
				std::lock_guard lk(Get().m_ImGuiBindingMutex);
				Get().m_ImGuiBindingScratch.swap(Get().m_PendingImGuiBindings);
			}

			if (Get().m_ImGuiBindingScratch.empty()) {
				return;
			}

			for (const Core::Handle<Texture2> handle : Get().m_ImGuiBindingScratch) {
				if (!IsHandleValid(handle)) {
					continue;
				}

				const uint32_t index = handle.GetIndex();
				if (index >= Get().m_ImGuiDescriptorSets.size()) {
					Get().m_ImGuiDescriptorSets.grow_to_at_least(Utility::GetNextPowerOfTwo(index + 1));
				}

				if (Get().m_ImGuiDescriptorSets[index].load(std::memory_order_acquire) != 0) {
					continue;
				}

				auto& texture = Get().m_TexturePool[handle];
				if (!texture.view) {
					continue;
				}

				const VulkanImage::ImageViewKey viewKey{
					.type = vk::ImageViewType::e2D,
					.format = UnormViewFormat(texture.image.m_Format),
					.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, texture.image.m_MipLevels, 0, texture.image.m_ArrayLayers }
				};

				VkDescriptorSet set = ImGui_ImplVulkan_AddTexture(texture.image.GetView(viewKey), static_cast<VkImageLayout>(s_DstLayout));
				Get().m_ImGuiDescriptorSets[index].store(reinterpret_cast<uint64_t>(set), std::memory_order_release);
			}

			Get().m_ImGuiBindingScratch.clear();
		}

		void VulkanTextureManager::ReleaseImGuiBinding(const Core::Handle<Texture2> handle) {
			VulkanTextureManager& self = Get();

			if (handle.GetIndex() >= self.m_ImGuiDescriptorSets.size()) {
				return;
			}

			const uint64_t raw = self.m_ImGuiDescriptorSets[handle.GetIndex()].exchange(0, std::memory_order_acq_rel);
			if (raw != 0) {
				DeletionQueue::PushDeleter([raw] { ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(raw)); }, DeletionQueue::GetMaxDelay());
			}
		}

		void VulkanTextureManager::PublishIdentity(const Core::Handle<Texture2> handle) {
			Get().m_HandleAllocator.PublishIdentity(handle, Core::MakeAssetDependencySet(std::as_const(Get().m_TexturePool)[handle]));
		}

		void VulkanTextureManager::RegisterAtSlot(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Register);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", handle.GetIndex(), handle.GetVersion());

			RenderThreadCommandQueue::Push([handle]() mutable {
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "RTCQ Task: Texture RegisterAtSlot", Cori::ProfileColors::Register);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", handle.GetIndex(), handle.GetVersion());

				if (!IsHandleValid(handle)) {
					CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid");
					return;
				}


				if (Get().m_TexturePool.IsIndexOccupied(handle.GetIndex())) {
					CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Index already occupied");
					return;
				}

				Get().m_TexturePool.EmplaceAt(handle.GetIndex());
				Get().AssignWhitePlaceholder(handle);
				CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Emplaced and WHITE placeholder assigned");
			});
		}

		void VulkanTextureManager::Load(const Core::Handle<Texture2> handle, const Core::AssetID id, const uint32_t gen, const uint32_t vectorKey, std::filesystem::path path, std::string name /*""*/) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Load);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] gen=%u id=%llu", handle.GetIndex(), handle.GetVersion(), gen, static_cast<unsigned long long>(id));
			CORI_PROFILER_MSG_CFP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Load, "%s Handle=[%u, %u] LOAD requested (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), gen, static_cast<unsigned long long>(id));

			RegisterAtSlot(handle);
			Core::Application::SubmitWorkerTask([path = std::move(path), name = std::move(name), handle, id, gen, vectorKey]() mutable {
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Worker Task: Texture parse/decode/creation", Cori::ProfileColors::Worker);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] gen=%u path=%s", handle.GetIndex(), handle.GetVersion(), gen, path.string().c_str());
				CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Worker, "%s Handle=[%u, %u] worker begin (parse/decode/create), (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), gen, static_cast<unsigned long long>(id));

				auto FinalizeLoad = [](const Core::Handle<Texture2> handle_, const Core::AssetID id_, const uint32_t gen_, const uint32_t vectorKey_, std::expected<WorkerPayload, ErrorCode>&& payload) {
					if (payload && !payload->m_Params.discard) {
						RenderThreadCommandQueue::Push([id_, handle_, gen_, payload = std::move(payload.value())]() mutable {
							CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "RTCQ Task: Texture FinalizeLoad", Cori::ProfileColors::Finalize);
							CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] gen=%u id=%llu", handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));

							if (!IsHandleValid(handle_)) {
								CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid, dropped decoded image");
								CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] finalize dropped: handle invalid (decoded image discarded), (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));
								return;
							}

							const uint32_t currentGen = Get().m_HandleAllocator.GetGeneration(handle_);
							if (currentGen != gen_) {
								CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: STALE (expected gen=%u, current gen=%u), dropped decoded image", gen_, currentGen);
								CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] finalize dropped: STALE (expected gen=%u, current gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, currentGen, static_cast<unsigned long long>(id_));
								return;
							}

							if (!Get().m_TexturePool.IsIndexOccupied(handle_.GetIndex())) {
								Get().m_TexturePool.EmplaceAt(handle_.GetIndex());
							}

							Get().DestroyTexture(handle_);
							auto& texture = Get().m_TexturePool[handle_];
							texture.placeholderAssigned = false;
							texture.image = payload.m_Image;
							texture.descriptorIndex = Get().m_FreeTextureDescriptorSlots.back();
							Get().m_FreeTextureDescriptorSlots.pop_back();

							auto& table = Get().m_GPUAssetTables[handle_.GetIndex()];
							table.descriptorIndex = texture.descriptorIndex;
							table.version = handle_.GetVersion();

							if (payload.m_Params.streamingType == TextureStreamingType::eHostImageCopy) {
								Get().ChangeView(handle_, vk::ImageViewType::e2D, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
								VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(texture.descriptorIndex, texture.view);
								texture.loaded = true;

								ReleaseImGuiBinding(handle_);
								PublishIdentity(handle_);
								SetAssetStatus(handle_, AssetStatus::eLoaded);
								CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: LOADED by host image copy, real texture now visible (descriptor %u)", texture.descriptorIndex);
								CORI_PROFILER_MSG_CFP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Loaded, "%s Handle=[%u, %u] LOADED, real texture now visible (descriptor %u) (host image copy)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), texture.descriptorIndex);

								payload.Release();
								return;
							}

							VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(texture.descriptorIndex, Get().m_WhiteView);
							CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Took descriptor slot %u, bound WHITE view (upload pending)", texture.descriptorIndex);
							CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Finalize, "%s Handle=[%u, %u] finalize: took descriptor %u, bound WHITE (upload pending) (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), texture.descriptorIndex, gen_, static_cast<unsigned long long>(id_));

							if (payload.m_Params.streamingType == TextureStreamingType::eDecodeThenStaging) {
								Get().ChangeView(handle_, vk::ImageViewType::e2D, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
								CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Upload submitted, real view binds on transfer complete");

								Get().m_LoadingQueue.emplace_back(TextureInTransfer2{
									.image = payload.m_Image,
									.texture = handle_,
									.subresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
									.loadGen = gen_,
									.ticket = payload.m_Params.ticket
								});

								payload.Release();
								return;
							}


							bool success = Get().UpdateTexture(handle_, std::move(payload.m_PixelData), { 0, 0, 0 }, { texture.image.m_Extent3D.width, texture.image.m_Extent3D.height, texture.image.m_Extent3D.depth }, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, gen_);
							if (success) {
								Get().ChangeView(handle_, vk::ImageViewType::e2D, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
								CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Upload submitted, real view binds on transfer complete");
							} else {
								Get().AssignPlaceholder(handle_);
								CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: UpdateTexture FAILED, reverted to MISSING placeholder");
								CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eError, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] finalize: UpdateTexture FAILED, reverted to MISSING placeholder, (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));
							}

							payload.Release();
						});
					}
					else {
						RenderThreadCommandQueue::Push([id_, handle_, gen_, vectorKey_, payload = std::move(payload)]() {
							CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "RTCQ Task: Texture FinalizeLoad (fail)", Cori::ProfileColors::Destroy);
							CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] gen=%u id=%llu", handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));

							if (!IsHandleValid(handle_)) {
								CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid, skipped");
								CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] finalize(fail) skipped: handle invalid, (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));
								return;
							}

							const uint32_t currentGen = Get().m_HandleAllocator.GetGeneration(handle_);
							if (currentGen != gen_) {
								CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: STALE (expected gen=%u, current gen=%u), skipped", gen_, currentGen);
								CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] finalize(fail) skipped: STALE (expected gen=%u, current gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, currentGen, static_cast<unsigned long long>(id_));
								return;
							}

							if (!Get().m_TexturePool.IsIndexOccupied(handle_.GetIndex())) {
								Get().m_TexturePool.EmplaceAt(handle_.GetIndex());
								Get().AssignPlaceholder(handle_);
							}

							SetAssetStatus(handle_, AssetStatus::eLoadFailed);
							CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: status=LoadFailed, MISSING placeholder shown");
							CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eError, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] LOAD FAILED, status=LoadFailed, MISSING placeholder shown, (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle_.GetIndex(), handle_.GetVersion(), gen_, static_cast<unsigned long long>(id_));
						});
					}
				};

				JsonAssetDataCombined data;
				{
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture json parse", Cori::ProfileColors::Decode);
					std::string buffer;
					auto readError = glz::file_to_buffer(buffer, path.c_str());
					if (readError != glz::error_code::none) {
						CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Load({}), handle [{},{}], failed to open asset file '{}', error '{}', asset will not be loaded, and a placeholder will be assigned to the handle instead.", id, handle.GetIndex(), handle.GetVersion(), path.string(), glz::enum_to_string(readError));
						CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: Decode/load failed (error=%s), enqueuing FinalizeLoad(fail)", to_string(ErrorCode::eFailedToOpenFile).data());
						CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eError, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] LOAD FAILED: cannot open asset file '%s', (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), path.c_str(), gen, static_cast<unsigned long long>(id));
						FinalizeLoad(handle, id, gen, vectorKey, std::unexpected(ErrorCode::eFailedToOpenFile));
						return;
					}

					auto parseError = glz::read<Utility::ReflectEnumsOpts{}>(data, buffer);
					if (parseError) {
						CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Load({}), handle [{},{}], failed to parse asset file '{}', asset will not be loaded, and a placeholder will be assigned to the handle instead. Error: {}", id, handle.GetIndex(), handle.GetVersion(), path.string(), glz::format_error(parseError, buffer));
						CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: Decode/load failed (error=%s), enqueuing FinalizeLoad(fail)", to_string(ErrorCode::eParseFailure).data());
						CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eError, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] LOAD FAILED: asset json '%s' parse error, (gen=%u) (id=%llu)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), path.c_str(), gen, static_cast<unsigned long long>(id));
						FinalizeLoad(handle, id, gen, vectorKey, std::unexpected(ErrorCode::eParseFailure));
						return;
					}
				}

				FinalizeLoad(handle, id, gen, vectorKey, Get().YetAnotherLoadFunction(path.replace_filename(data.AssetData.image), name));
			});
		}

		std::expected<VulkanTextureManager::CtextHeader, ErrorCode> VulkanTextureManager::ReadTextureHeader(const int32_t fd, const std::filesystem::path& path) {
			CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture header read", Cori::ProfileColors::Decode);
			thread_local DirectReadBuffer buf(s_PageAlign);
			buf.GrowTo(s_PageAlign);
			if (pread(fd, buf.m_Data, s_PageAlign, 0) != s_PageAlign) {
				return std::unexpected(ErrorCode::eFileReadFailed);
			}

			CtextHeader header;
			std::memcpy(&header, buf.m_Data, CtextHeader::s_PlainFieldsSize);
			uint32_t tableBytes = header.chunks * sizeof(uint32_t);

			//check is case i fuckup the bake
			if (header.format == vk::Format::eUndefined || !Utility::IsEnumerator(header.format)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, {} is not a valid vulkan format.", path.string(), static_cast<uint32_t>(header.format));
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.magic != CtextHeader::s_Magic) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, magic is {:?}, expected {:?}.", path.string(), std::string_view(header.magic.data(), header.magic.size()), std::string_view(CtextHeader::s_Magic.data(), CtextHeader::s_Magic.size()));
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.width == 0 || header.height == 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, texture extent {}x{} has a zero dimension.", path.string(), header.width, header.height);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.payloadOffset % s_PageAlign != 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, payload offset {} is not aligned to {} bytes.", path.string(), header.payloadOffset, s_PageAlign);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			auto block = vk::blockExtent(header.format);

			if (header.width % block[0] != 0 || header.height % block[1] != 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, texture extent {}x{} is not a multiple of the {}x{} block of format '{}'.", path.string(), header.width, header.height, block[0], block[1], vk::to_string(header.format));
				return std::unexpected(ErrorCode::eCorruptData);
			}

			auto expected = vk::blockSize(header.format) * (header.width / block[0]) * (header.height / block[1]);
			if (expected == 0 || header.payloadSize != expected) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, payload size is {} bytes, expected {} bytes for a {}x{} texture with format '{}'.", path.string(), header.payloadSize, expected, header.width, header.height, vk::to_string(header.format));
				return std::unexpected(ErrorCode::eCorruptData);
			}

			uint32_t blockRowBytes = vk::blockSize(header.format) * (header.width / block[0]);
			if (header.chunkBytes % blockRowBytes != 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, chunk size of {} bytes is not a multiple of the block row size of {} bytes.", path.string(), header.chunkBytes, blockRowBytes);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (!Utility::IsEnumerator(header.compressionType)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, compression type {} is unknown.", path.string(), static_cast<uint32_t>(header.compressionType));
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.chunkBytes == 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, chunk size is 0.", path.string());
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.chunks != (header.payloadSize + static_cast<uint64_t>(header.chunkBytes - 1)) / header.chunkBytes) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, chunk count is {}, expected {} for a payload of {} bytes in chunks of {} bytes.", path.string(), header.chunks, (header.payloadSize + header.chunkBytes - 1) / header.chunkBytes, header.payloadSize, header.chunkBytes);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (CtextHeader::s_PlainFieldsSize + header.chunks * sizeof(uint32_t) > header.payloadOffset) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, header with a table of {} chunks takes {} bytes and overlaps the payload at offset {}.", path.string(), header.chunks, CtextHeader::s_PlainFieldsSize + header.chunks * sizeof(uint32_t), header.payloadOffset);
				return std::unexpected(ErrorCode::eCorruptData);
			}
			
			header.chunkEnds.resize(header.chunks);
			uint32_t inFirstPage = std::min(tableBytes, s_PageAlign - CtextHeader::s_PlainFieldsSize);
			std::memcpy(header.chunkEnds.data(), buf.m_Data + CtextHeader::s_PlainFieldsSize, inFirstPage);
			if (inFirstPage < tableBytes) {
				uint32_t restBytes = Math::AlignUp(CtextHeader::s_PlainFieldsSize + tableBytes, s_PageAlign) - s_PageAlign;
				buf.GrowTo(restBytes);
				if (pread(fd, buf.m_Data, restBytes, s_PageAlign) != restBytes) {
					return std::unexpected(ErrorCode::eFileReadFailed);
				}

				std::memcpy(reinterpret_cast<Byte*>(header.chunkEnds.data()) + inFirstPage, buf.m_Data, tableBytes - inFirstPage);
			}

			if (!std::ranges::is_sorted(header.chunkEnds)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, end offsets of its {} chunks are not in ascending order.", path.string(), header.chunks);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			if (header.chunkEnds.back() != header.compressedSize) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Header of texture file '{}' is corrupt, last chunk ends at {}, expected it to end at the compressed size of {} bytes.", path.string(), header.chunkEnds.back(), header.compressedSize);
				return std::unexpected(ErrorCode::eCorruptData);
			}

			return header;
		}

		std::optional<ErrorCode> VulkanTextureManager::DecodeChunk(const TextureCompressionType type, Byte* out, const uint64_t outBytes, const Byte* in, const uint64_t inBytes) {
			if (type == TextureCompressionType::eGDeflate) {
				return ErrorCode::eUnsupported;
			}

			if (type == TextureCompressionType::eNone) {
				if (outBytes != inBytes) {
					return ErrorCode::eInvalidData;
				}

				std::memcpy(out, in, outBytes);
				return std::nullopt;
			}

			if (type == TextureCompressionType::eLz4) {
				auto result = LZ4_decompress_safe(reinterpret_cast<const char*>(in), reinterpret_cast<char*>(out), inBytes, outBytes);
				if (result >= 0 && result == outBytes) {
					return std::nullopt;
				}

				return ErrorCode::eOperationFailed;
			}

			if (type == TextureCompressionType::eZstd) {
				thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context(ZSTD_createDCtx(), &ZSTD_freeDCtx);
				auto result = ZSTD_decompressDCtx(context.get(), out, outBytes, in, inBytes);
				if (!ZSTD_isError(result) && result == outBytes) {
					return std::nullopt;
				}

				return ErrorCode::eOperationFailed;
			}


			std::unreachable();
		}

		std::expected<VulkanTextureManager::WorkerPayload, ErrorCode> VulkanTextureManager::YetAnotherLoadFunction(const std::filesystem::path& path, const std::string& name) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Load);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Texture file: %s", path.string().c_str());

			int32_t fd;
			{
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture file open", Cori::ProfileColors::Decode);
				fd = Core::OpenFileRDO(path, true);
			}
			struct FC {
				~FC() {
					Core::FileClose(fd);
				}
				int32_t fd;
			} closer{ fd };

			if (fd < 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to open texture file '{}': {}.", path.string(), std::strerror(errno));
				return std::unexpected(ErrorCode::eFailedToOpenFile);
			}
			auto header = ReadTextureHeader(fd, path);
			if (!header) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to load texture file '{}', its header could not be read: {}.", path.string(), to_string(header.error()));
				return std::unexpected(header.error());
			}

			bool cpuDecodeFormat = header->compressionType == TextureCompressionType::eLz4 || header->compressionType == TextureCompressionType::eZstd;
			TextureStreamingType chosen = [&] -> TextureStreamingType {
				bool cpuCompatbleFormat = cpuDecodeFormat || header->compressionType == TextureCompressionType::eNone;
				if (g_GraphicsMemoryConfig.TextureStreamingMode == TextureStreamingType::eGpuDecompress && !cpuCompatbleFormat) {
					return TextureStreamingType::eGpuDecompress;
				}

				if (g_GraphicsMemoryConfig.TextureStreamingMode == TextureStreamingType::eGpuDecompress && cpuCompatbleFormat) {
					if (HostCopyAvailable() && HostCopySupports(header->format)) {
						CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Texture file '{}' can't be streamed with the requested mode '{}', compression type '{}' is not decompressed on the GPU. Using '{}' instead.", path.string(), glz::enum_to_string(TextureStreamingType::eGpuDecompress), glz::enum_to_string(header->compressionType), glz::enum_to_string(TextureStreamingType::eHostImageCopy));
						return TextureStreamingType::eHostImageCopy;
					}

					CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Texture file '{}' can't be streamed with the requested mode '{}', compression type '{}' is not decompressed on the GPU, and host image copy is not available for format '{}'. Using '{}' instead.", path.string(), glz::enum_to_string(TextureStreamingType::eGpuDecompress), glz::enum_to_string(header->compressionType), vk::to_string(header->format), glz::enum_to_string(TextureStreamingType::eDecodeThenStaging));
					return TextureStreamingType::eDecodeThenStaging;
				}

				if (!cpuCompatbleFormat && (g_GraphicsMemoryConfig.TextureStreamingMode == TextureStreamingType::eHostImageCopy || g_GraphicsMemoryConfig.TextureStreamingMode == TextureStreamingType::eDecodeThenStaging)) {
					return TextureStreamingType::eGpuDecompress;
				}

				if (g_GraphicsMemoryConfig.TextureStreamingMode == TextureStreamingType::eHostImageCopy && (!HostCopyAvailable() || !HostCopySupports(header->format))) {
					CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Texture file '{}' can't be streamed with the requested mode '{}', host image copy is not available for format '{}'. Using '{}' instead.", path.string(), glz::enum_to_string(g_GraphicsMemoryConfig.TextureStreamingMode), vk::to_string(header->format), glz::enum_to_string(TextureStreamingType::eDecodeThenStaging));

					return TextureStreamingType::eDecodeThenStaging;
				}

				return g_GraphicsMemoryConfig.TextureStreamingMode;
			}();
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "%ux%u %s, compression=%s, %u chunks, %u bytes compressed, %u bytes decoded, streaming mode=%s", header->width, header->height, vk::to_string(header->format).c_str(), glz::enum_to_string(header->compressionType).data(), header->chunks, header->compressedSize, header->payloadSize, glz::enum_to_string(chosen).data());


			auto block = vk::blockExtent(header->format);
			uint32_t blockSize = vk::blockSize(header->format);
			uint32_t blockRowBytes = blockSize * (header->width / block[0]);
			uint32_t rowsPerChunk = header->chunkBytes / blockRowBytes;
			auto aheadChunks = g_GraphicsMemoryConfig.DecodeAhead;
			auto minChunks = std::min<uint64_t>(g_GraphicsMemoryConfig.MinHostCopyRequest, aheadChunks);
			auto hostCopyConcurrency = g_GraphicsMemoryConfig.HostCopyConcurrency;

			thread_local DirectReadBuffer compressedBuffer(s_PageAlign);
			compressedBuffer.GrowTo(Math::AlignUp(header->compressedSize, s_PageAlign));
			thread_local DirectReadBuffer decodeBuffer(s_PageAlign);

			auto chunkByteSize = [&](const uint32_t index) {
				return std::min<uint32_t>(header->chunkBytes, header->payloadSize - index * header->chunkBytes);
			};

			auto decodeChunk = [&](const uint32_t index) {
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture chunk decode", Cori::ProfileColors::Decode);
				Byte* dst = decodeBuffer.m_Data + (index % aheadChunks) * header->chunkBytes;
				uint32_t begin = index == 0 ? 0 : header->chunkEnds[index - 1];
				return DecodeChunk(header->compressionType, dst, chunkByteSize(index), compressedBuffer.m_Data + begin, header->chunkEnds[index] - begin);
			};

			//TODO: move to constructor
			FrameUseFlags decodeWaitMask = FrameUseBits::eNone;
			decodeWaitMask |= g_GraphicsMemoryConfig.DecodeHoldMode == FrameUsagePresets::eDram ? FrameUseBits::eDramLink : FrameUseBits::eNone;

			FrameUseFlags hostCopyWaitMask = FrameUseBits::eNone;
			hostCopyWaitMask |= g_GraphicsMemoryConfig.HostImageCopy_CopyHoldMode == FrameUsagePresets::ePCIeLink ? FrameUseBits::ePCIeLink : FrameUseBits::eNone;
			hostCopyWaitMask |= g_GraphicsMemoryConfig.HostImageCopy_CopyHoldMode == FrameUsagePresets::eDramAndPCIe ? FrameUseBits::eDramLink | FrameUseBits::ePCIeLink : FrameUseBits::eNone;

			FrameUseFlags stagingCopyWaitMask = FrameUseBits::eNone;
			stagingCopyWaitMask |= g_GraphicsMemoryConfig.StreamingLineCopyToStagingHoldMode == FrameUsagePresets::ePCIeLink ? FrameUseBits::ePCIeLink : FrameUseBits::eNone;
			stagingCopyWaitMask |= g_GraphicsMemoryConfig.StreamingLineCopyToStagingHoldMode == FrameUsagePresets::eDram ? FrameUseBits::eDramLink : FrameUseBits::eNone;
			stagingCopyWaitMask |= g_GraphicsMemoryConfig.StreamingLineCopyToStagingHoldMode == FrameUsagePresets::eDramAndPCIe ? FrameUseBits::eDramLink | FrameUseBits::ePCIeLink : FrameUseBits::eNone;


			if ((chosen == TextureStreamingType::eHostImageCopy || chosen == TextureStreamingType::eDecodeThenStaging) && cpuDecodeFormat) {
				decodeBuffer.GrowTo(aheadChunks * header->chunkBytes);
				uint32_t chunksCopied = 0;
				uint32_t chunksDecoded = 0;
				bool hostCopy = chosen == TextureStreamingType::eHostImageCopy;
				uint64_t ticket = 0;

				auto image = hostCopy ? CreateHostCopyTarget(header->width, header->height, header->format, name.c_str()) : CreateStagingTarget(header->width, header->height, header->format, name.c_str());

				//if i will have time, i will make it accept reads from io_uring out of order
				AssetReader reader(fd, compressedBuffer.m_Data, header->payloadOffset, header->compressedSize);
				while (chunksCopied < header->chunks) {
					uint32_t usageEpoch = FrameScheduler::UsageEpoch();
					uint32_t slotEpoch = FrameScheduler::HostCopySlotEpoch();
					bool noCopySlot = false;
					uint32_t inRing = chunksDecoded - chunksCopied;
					bool done = chunksDecoded == header->chunks;

					bool copyHasToWait = hostCopy ? FrameScheduler::IsUsed(hostCopyWaitMask) : FrameScheduler::IsUsed(stagingCopyWaitMask);

					if (!g_GraphicsMemoryConfig.LazyTextureReadSubmits) {
						reader.Refill();
					}

					uint32_t prevChunksCopied = chunksCopied;

					if (inRing > 0 && (done || inRing >= minChunks) && !copyHasToWait) {
						uint32_t count = std::min(chunksDecoded - chunksCopied, aheadChunks - chunksCopied % aheadChunks);
						uint32_t firstRow = chunksCopied * rowsPerChunk * block[1];
						uint32_t rows = std::min(count * rowsPerChunk * block[1], header->height - firstRow);
						Byte* src = decodeBuffer.m_Data + (chunksCopied % aheadChunks) * header->chunkBytes;

						if (hostCopy) {
							//avoid oversaturate the PCIe lane, 1-2 host copies mostly saturate it
							//also WC BAR writes over PCIe from cache collide with host cached writes from cache in the same core complex, but only when PCIe lane is oversaturated??? dafuq? some queue on the exit of the complex??? dafuq? x2
							if (TryTakeHostCopySlot(hostCopyConcurrency)) {
								CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Host image copy", Cori::ProfileColors::Upload);
								CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "rows %u-%u in one call (decode ahead)", firstRow, firstRow + rows);

								vk::MemoryToImageCopyEXT region{
									.pHostPointer = src,
									.imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
									.imageOffset = { 0, static_cast<int32_t>(firstRow), 0 },
									.imageExtent = { header->width, rows, 1 }
								};

								vk::CopyMemoryToImageInfoEXT copyInfo{
									.dstImage = image.m_Image,
									.dstImageLayout = s_DstLayout,
									.regionCount = 1,
									.pRegions = &region
								};

								auto result = VulkanEngine::GetLogicalDevice().copyMemoryToImageEXT(&copyInfo);
								CORI_CORE_ASSERT(result == vk::Result::eSuccess, "vkCopyMemoryToImageEXT call failed. Error: {}", vk::to_string(result));

								chunksCopied += count;

								FreeHostCopySlot();
							} else {
								copyHasToWait = true;
								noCopySlot = true;
							}
						} else {
							CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Staging upload", Cori::ProfileColors::Upload);
							CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "rows %u-%u in one upload (decode ahead)", firstRow, firstRow + rows);

							uint32_t size = std::min(count * header->chunkBytes, header->payloadSize - chunksCopied * header->chunkBytes);
							uint32_t align = blockSize % 4 == 0 ? blockSize : blockSize * 4;
							auto reservation = VulkanStreamingLine2::ReserveStaging(size, align, true);

							if (!reservation) {
								//log error
								return std::unexpected(reservation.error());
							}

							auto order = VulkanStreamingLine2::UploadBarrierOrder::eMiddle;

							if (chunksCopied == 0) {
								order = VulkanStreamingLine2::UploadBarrierOrder::eFirst;
							}
							else if (chunksCopied + count == header->chunks) {
								order = VulkanStreamingLine2::UploadBarrierOrder::eLast;
							}

							if (chunksCopied == 0 && chunksCopied + count == header->chunks) {
								order = VulkanStreamingLine2::UploadBarrierOrder::eOnly;
							}

							VulkanStreamingLine2::ImageDestination dst{
								.reservationOffset = 0,
								.offset = { 0, static_cast<int32_t>(firstRow), 0 },
								.extent = { header->width, rows, 1 },
								.subresourceLayers = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
								.resource = image,
								.dstLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
								.dstQueueFamilyIndex = VulkanEngine::GetGraphicsQueueFamilyIndex()
							};

							{
								CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture chunk copy", Cori::ProfileColors::Upload);
								std::memcpy(reservation.value().data, src, size);
							}

							ticket = std::max(ticket, VulkanStreamingLine2::SubmitReserved(reservation.value(), dst, order).value());

							chunksCopied += count;
						}
					}

					uint32_t prevChunksDecoded = chunksDecoded;
					bool decodeHasToWait = FrameScheduler::IsUsed(decodeWaitMask);
					
					if (!done && inRing < aheadChunks && !decodeHasToWait && reader.HasReached(header->chunkEnds[chunksDecoded])) {
						auto result = decodeChunk(chunksDecoded);
						if (result) {
							CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to load texture file '{}', chunk {} of {} with compression type '{}' could not be decoded: {}.", path.string(), chunksDecoded + 1, header->chunks, glz::enum_to_string(header->compressionType), to_string(result.value()));
							if (chosen == TextureStreamingType::eDecodeThenStaging && ticket > 0) {
								WorkerPayload payload(std::move(image), {});
								payload.m_Params.streamingType = chosen;
								payload.m_Params.ticket = ticket;
								payload.m_Params.discard = true;
								return payload;
							}

							image.Destroy();
							return std::unexpected(result.value());
						}

						chunksDecoded++;
					}

					done = chunksDecoded == header->chunks;

					if (!done && inRing < minChunks && !decodeHasToWait) {
						if (!reader.HasReached(header->chunkEnds[prevChunksDecoded])) {
							auto result = reader.WaitFor(header->chunkEnds[prevChunksDecoded]);
							if (!result) {
								CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to load texture file '{}', its payload could not be read: {}.", path.string(), to_string(result.error()));
								if (chosen == TextureStreamingType::eDecodeThenStaging && ticket > 0) {
									WorkerPayload payload(std::move(image), {});
									payload.m_Params.streamingType = chosen;
									payload.m_Params.ticket = ticket;
									payload.m_Params.discard = true;
									return payload;
								}

								image.Destroy();
								return std::unexpected(result.error());
							}
						}
					} else {
						if (chunksCopied == prevChunksCopied && chunksDecoded == prevChunksDecoded && (copyHasToWait || decodeHasToWait)) {
							if (noCopySlot) {
								CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Waiting for a host copy slot", Cori::ProfileColors::Upload);
								//ideally this wait also should continue pumping the io_uring, but those waits are pretty short, and it doesnt matter much
								FrameScheduler::WaitHostCopySlotEpochChanged(slotEpoch);
							} else {
								CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Paused by the frame scheduler", Cori::ProfileColors::Process);
								reader.WaitUsageEpochChanged(usageEpoch);
							}
						}
					}
				}

				WorkerPayload payload(std::move(image), {});
				payload.m_Params.streamingType = chosen;
				payload.m_Params.ticket = ticket;
				return payload;
			}


			//TODO: impl comp mode eNone and decode to staging
			CORI_CORE_ASSERT(false, "Selected texture streaming mode is unsupported");
		}

		VulkanImage VulkanTextureManager::CreateHostCopyTarget(const uint32_t width, const uint32_t height, const vk::Format format, const char* name) {
			vk::ImageCreateInfo imageCreateInfo {
				.pNext = FormatListFor(format),
				.flags = vk::ImageCreateFlagBits::eMutableFormat,
				.imageType = vk::ImageType::e2D,
				.format = format,
				.extent = { width, height, 1 },
				.mipLevels = 1,
				.arrayLayers = 1,
				.samples = vk::SampleCountFlagBits::e1,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eHostTransferEXT | vk::ImageUsageFlagBits::eSampled,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};

			vma::AllocationCreateInfo allocInfo;

			if (FitsMemoryPool(imageCreateInfo)) {
				allocInfo = {
					.usage = vma::MemoryUsage::eAuto,
					.pool = m_TextureMemoryPool
				};
			} else {
				allocInfo = {
					.flags = vma::AllocationCreateFlagBits::eMapped | vma::AllocationCreateFlagBits::eHostAccessSequentialWrite,
					.usage = vma::MemoryUsage::eAuto,
					.requiredFlags = vk::MemoryPropertyFlagBits::eDeviceLocal | vk::MemoryPropertyFlagBits::eHostVisible
				};
			}

			VulkanImage::CreateInfo info {
				.imageCreateInfo = &imageCreateInfo,
				.allocationCreateInfo = &allocInfo,
			};

			if (!CORI_IS_EMPTY_CSTR(name)) {
				info.name = name;
			}

			VulkanImage image;
			{
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Host image copy: image creation", Cori::ProfileColors::Upload);
				image = VulkanImage::Create(info);
			}

			{
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Host image copy: layout transition", Cori::ProfileColors::Upload);
				const vk::HostImageLayoutTransitionInfoEXT transition{
					.image = image.m_Image,
					.oldLayout = vk::ImageLayout::eUndefined,
					.newLayout = s_DstLayout,
					.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 }
				};

				auto result = VulkanEngine::GetLogicalDevice().transitionImageLayoutEXT(1, &transition);
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to transition the layout of host copy target image. Error: {}", vk::to_string(result));
			}

			return image;
		}

		VulkanImage VulkanTextureManager::CreateStagingTarget(const uint32_t width, const uint32_t height, const vk::Format format, const char* name) {
			vk::ImageCreateInfo imageCreateInfo {
				.pNext = FormatListFor(format),
				.flags = vk::ImageCreateFlagBits::eMutableFormat,
				.imageType = vk::ImageType::e2D,
				.format = format,
				.extent = { width, height, 1 },
				.mipLevels = 1,
				.arrayLayers = 1,
				.samples = vk::SampleCountFlagBits::e1,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};


			//the pool sits on the host copy memory type, some drivers dont allow images without this bit there
			if (m_CanUseHostImageCopy && HostCopySupports(format)) {
				imageCreateInfo.usage |= vk::ImageUsageFlagBits::eHostTransferEXT;
			}

			vma::AllocationCreateInfo allocInfo;

			if (FitsMemoryPool(imageCreateInfo)) {
				allocInfo = {
					.usage = vma::MemoryUsage::eAuto,
					.pool = m_TextureMemoryPool
				};
			} else {
				allocInfo = {
					.usage = vma::MemoryUsage::eAuto,
					.requiredFlags = vk::MemoryPropertyFlagBits::eDeviceLocal
				};
			}

			VulkanImage::CreateInfo info {
				.imageCreateInfo = &imageCreateInfo,
				.allocationCreateInfo = &allocInfo,
			};

			if (!CORI_IS_EMPTY_CSTR(name)) {
				info.name = name;
			}

			VulkanImage image;
			{
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Create the upload target image", Cori::ProfileColors::Upload);
				image = VulkanImage::Create(info);
			}

			return image;
		}

		bool VulkanTextureManager::TryTakeHostCopySlot(const uint32_t limit) {
			bool success = false;
			uint32_t running = m_HostCopiesRunning.load(std::memory_order_relaxed);
			while (running < limit) {
				if (m_HostCopiesRunning.compare_exchange_weak(running, running + 1, std::memory_order_relaxed)) {
					success = true;
					break;
				}
			}

			return success;
		}

		void VulkanTextureManager::WaitForHostCopySlot(const uint32_t limit) {
			uint32_t running = m_HostCopiesRunning.load(std::memory_order_relaxed);
			if (running < limit && m_HostCopiesRunning.compare_exchange_strong(running, running + 1, std::memory_order_relaxed)) {
				return;
			}

			CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Waiting for a host copy slot", Cori::ProfileColors::Upload);
			while (true) {
				if (running < limit) {
					if (m_HostCopiesRunning.compare_exchange_weak(running, running + 1, std::memory_order_relaxed)) {
						return;
					}

					continue;
				}

				m_HostCopiesRunning.wait(running, std::memory_order_relaxed);
				running = m_HostCopiesRunning.load(std::memory_order_relaxed);
			}
		}

		void VulkanTextureManager::FreeHostCopySlot() {
			m_HostCopiesRunning.fetch_sub(1, std::memory_order_relaxed);
			FrameScheduler::BumpHostCopySlotEpoch();
			m_HostCopiesRunning.notify_one();
		}

		bool VulkanTextureManager::HostCopyAvailable() {
			//idk maybe later i will have different conditions (e.g. something connected with the pool)
			return m_CanUseHostImageCopy;
		}

		bool VulkanTextureManager::FitsMemoryPool(const vk::ImageCreateInfo& imageCreateInfo) {
			if (!m_TextureMemoryPool) {
				return false;
			}

			auto requirements = VulkanEngine::GetLogicalDevice().getImageMemoryRequirements(vk::DeviceImageMemoryRequirements{ .pCreateInfo = &imageCreateInfo }).memoryRequirements;
			return requirements.memoryTypeBits & (1u << m_PoolMemoryType) && requirements.size <= m_PoolBlockBytes;
		}


		void VulkanTextureManager::Unload(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Destroy);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", handle.GetIndex(), handle.GetVersion());
			CORI_PROFILER_MSG_CFP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] UNLOAD (destroying texture, freeing handle)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion());
			CORI_CORE_ASSERT(IsHandleValid(handle), "Handle passed to Unload is invalid.");
			CORI_CORE_ASSERT(handle != Get().m_PlaceholderTexture, "Placeholder texture handle was passed, can't unload it.")

			Core::AssetID id = Get().m_HandleAllocator.GetBoundAssetID(handle);
			{
				auto& mutex = Core::AssetManager2::GetMutex();
				std::lock_guard lk(mutex);
				CORI_PROFILER_LOCK_MARK(mutex);
				auto& record = Core::AssetManager2::GetAssetRecord(id);
				uint32_t vectorKey = record.vectorKey;
				auto old = Core::Handle<Texture2>(Core::AssetManager2::GetRawHandle(vectorKey));
				if (old == handle) {
					Core::AssetManager2::SetRawHandle(vectorKey, Core::VersionedHandleBase::Null);
				}
			}

			Get().m_HandleAllocator.Free(handle);

			if (!Get().m_TexturePool.IsIndexOccupied(handle.GetIndex())) {
				CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle freed, no texture slot was occupied");
				return;
			}

			Get().DestroyTexture(handle);
			Get().m_TexturePool.RemoveAt(handle.GetIndex());
			CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle freed, texture destroyed and slot released");
		}

		void VulkanTextureManager::QueueUnload(const Core::Handle<Texture2> handle) {
			RenderThreadCommandQueue::Push([handle]{ Unload(handle); });
		}

		SamplerHandle VulkanTextureManager::GetOrCreateSampler(const vk::SamplerCreateInfo& info, const char* alias /*""*/) {
			std::lock_guard lk(Get().m_SamplerMutex);
			return Get().GetOrCreateSamplerImpl(info, alias);
		}

		SamplerHandle VulkanTextureManager::GetSampler(const char* alias) {
			std::lock_guard lk(Get().m_SamplerMutex);
			if (!Get().m_SamplerAliases.contains(alias)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "No sampler with alias '{}' found, returning placeholder.", alias);
				return 0;
			}

			return Get().m_SamplerAliases[alias];
		}

		bool VulkanTextureManager::DoesSamplerExist(const char* alias) {
			std::lock_guard lk(Get().m_SamplerMutex);
			return Get().m_SamplerAliases.contains(alias);
		}

		bool VulkanTextureManager::AssignAliasToSampler(const SamplerHandle handle, const char* alias) {
			std::lock_guard lk(Get().m_SamplerMutex);
			bool samplerFound = false;
			for (const auto samplerHandle : Get().m_SamplerMap | std::views::values) {
				if (samplerHandle == handle) {
					samplerFound = true;
					break;
				}
			}

			if (!samplerFound) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "No sampler with handle '{}' found, can't assign alias '{}' to a sampler that doesn't exist.", handle, alias);
				return false;
			}

			auto [it, result] = Get().m_SamplerAliases.try_emplace(alias);

			if (!result) {
				if (it->second == handle) {
					CORI_CORE_DEBUG_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Sampler '{}' already have alias '{}' assigned to it.", handle, alias);
					return true;
				}

				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Alias '{}' is already assigned to different sampler than '{}', failed to assign alias.", alias, handle);
				return false;
			}

			it->second = handle;
			CORI_CORE_DEBUG_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Assigned alias '{}' to sampler '{}'.", alias, handle);
			return true;
		}

		void VulkanTextureManager::ProcessUpdates(vk::CommandBuffer cmb) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Process);

			Get().m_BarrierCache.clear();

			uint64_t timeline = UINT64_MAX;

			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Textures in transfer: %llu", static_cast<unsigned long long>(Get().m_LoadingQueue.size()));
			while (!Get().m_LoadingQueue.empty()) {
				auto& transfer = Get().m_LoadingQueue.front();
				timeline = VulkanStreamingLine2::GetLastSeenTimeline();
				if (transfer.ticket > timeline) {
					CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Next transfer not complete yet, Ticket=%llu, Current timeline value=%llu", static_cast<unsigned long long>(transfer.ticket), static_cast<unsigned long long>(timeline));
					break;
				}

				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "ProcessUpdates: Texture transfer complete", Cori::ProfileColors::Loaded);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", transfer.texture.GetIndex(), transfer.texture.GetVersion());
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Ticket=%llu, Current timeline value=%llu", static_cast<unsigned long long>(transfer.ticket), static_cast<unsigned long long>(timeline));
				if (!IsHandleValid(transfer.texture)) {
					CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid, discarded transferred image");
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] transfer done but handle invalid, discarded image (ticket %llu)", CORI_CLEAN_TYPE_NAME(Texture2), transfer.texture.GetIndex(), transfer.texture.GetVersion(), static_cast<unsigned long long>(transfer.ticket));
					DeletionQueue::PushImage(transfer.image);
					Get().m_LoadingQueue.pop_front();
					continue;
				}

				auto& texture = Get().m_TexturePool[transfer.texture];

				if (Get().m_HandleAllocator.GetGeneration(transfer.texture) != transfer.loadGen) {
					CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: STALE (loadGen=%u, current gen=%u), discarded transferred image", transfer.loadGen, Get().m_HandleAllocator.GetGeneration(transfer.texture));
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] transfer STALE (loadGen=%u, current gen=%u) (ticket %llu), discarded image", CORI_CLEAN_TYPE_NAME(Texture2), transfer.texture.GetIndex(), transfer.texture.GetVersion(), transfer.loadGen, Get().m_HandleAllocator.GetGeneration(transfer.texture), static_cast<unsigned long long>(transfer.ticket));
					DeletionQueue::PushImage(transfer.image);
					Get().m_LoadingQueue.pop_front();
					continue;
				}

				Get().UpdateView(transfer.texture);

				vk::ImageSubresourceRange vkRange{
					.aspectMask = transfer.subresource.aspectMask,
					.baseMipLevel = transfer.subresource.mipLevel,
					.levelCount = 1,
					.baseArrayLayer = transfer.subresource.baseArrayLayer,
					.layerCount = transfer.subresource.layerCount
				};

				Get().m_BarrierCache.emplace_back(vk::ImageMemoryBarrier2{
					.srcStageMask = vk::PipelineStageFlagBits2::eNone,
					.srcAccessMask = vk::AccessFlagBits2::eNone,
					.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
					.dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
					.oldLayout = vk::ImageLayout::eTransferDstOptimal,
					.newLayout = s_DstLayout,
					.srcQueueFamilyIndex = VulkanEngine::GetTransferQueueFamilyIndex(),
					.dstQueueFamilyIndex = VulkanEngine::GetGraphicsQueueFamilyIndex(),
					.image = texture.image.m_Image,
					.subresourceRange = vkRange
				});

				texture.loaded = true;

				ReleaseImGuiBinding(transfer.texture);
				PublishIdentity(transfer.texture);
				SetAssetStatus(transfer.texture, AssetStatus::eLoaded);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: LOADED, real texture now visible (descriptor %u)", texture.descriptorIndex);
				CORI_PROFILER_MSG_CFP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Loaded, "%s Handle=[%u, %u] LOADED, real texture now visible (descriptor %u) (ticket %llu)", CORI_CLEAN_TYPE_NAME(Texture2), transfer.texture.GetIndex(), transfer.texture.GetVersion(), texture.descriptorIndex, static_cast<unsigned long long>(transfer.ticket));

				Get().m_LoadingQueue.pop_front();
			}

			if (timeline != UINT64_MAX) {
				VulkanEngine::AddWaitTimelineSemaphore(VulkanStreamingLine2::GetTimelineSemaphore(), timeline, vk::PipelineStageFlagBits::eAllCommands);
			}


			#if 0
			auto currentTimelineValue = VulkanStreamingLine::GetTimelineValue();

			for (auto& [ticket, inTransferAssets] : Get().m_TexturesInTransfer) {
				if (currentTimelineValue >= ticket) {
					for (auto& inTransferTexture : inTransferAssets) {
						CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "ProcessUpdates: Texture transfer complete", Cori::ProfileColors::Loaded);
						CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", inTransferTexture.texture.GetIndex(), inTransferTexture.texture.GetVersion());
						CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Ticket=%llu, Current timeline value=%llu", static_cast<unsigned long long>(ticket), static_cast<unsigned long long>(currentTimelineValue));
						if (!IsHandleValid(inTransferTexture.texture)) {
							CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid, discarded transferred image");
							CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] transfer done but handle invalid, discarded image (ticket %llu)", CORI_CLEAN_TYPE_NAME(Texture2), inTransferTexture.texture.GetIndex(), inTransferTexture.texture.GetVersion(), static_cast<unsigned long long>(ticket));
							DeletionQueue::PushImage(inTransferTexture.image);
							continue;
						}

						auto& texture = Get().m_TexturePool[inTransferTexture.texture];

						if (Get().m_HandleAllocator.GetGeneration(inTransferTexture.texture) != inTransferTexture.loadGen) {
							CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: STALE (loadGen=%u, current gen=%u), discarded transferred image", inTransferTexture.loadGen, Get().m_HandleAllocator.GetGeneration(inTransferTexture.texture));
							CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] transfer STALE (loadGen=%u, current gen=%u) (ticket %llu), discarded image", CORI_CLEAN_TYPE_NAME(Texture2), inTransferTexture.texture.GetIndex(), inTransferTexture.texture.GetVersion(), inTransferTexture.loadGen, Get().m_HandleAllocator.GetGeneration(inTransferTexture.texture), static_cast<unsigned long long>(ticket));
							DeletionQueue::PushImage(inTransferTexture.image);
							continue;
						}

						Get().UpdateView(inTransferTexture.texture);

						vk::ImageSubresourceRange vkRange{
							.aspectMask = inTransferTexture.subresource.aspectMask,
							.baseMipLevel = inTransferTexture.subresource.mipLevel,
							.levelCount = 1,
							.baseArrayLayer = inTransferTexture.subresource.baseArrayLayer,
							.layerCount = inTransferTexture.subresource.layerCount
						};

						Get().m_BarrierCache.emplace_back(vk::ImageMemoryBarrier2{
							.srcStageMask = vk::PipelineStageFlagBits2::eNone,
							.srcAccessMask = vk::AccessFlagBits2::eNone,
							.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
							.dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
							.oldLayout = vk::ImageLayout::eTransferDstOptimal,
							.newLayout = s_DstLayout,
							.srcQueueFamilyIndex = VulkanEngine::GetTransferQueueFamilyIndex(),
							.dstQueueFamilyIndex = VulkanEngine::GetGraphicsQueueFamilyIndex(),
							.image = texture.image.m_Image,
							.subresourceRange = vkRange
						});

						texture.loaded = true;

						ReleaseImGuiBinding(inTransferTexture.texture);
						PublishIdentity(inTransferTexture.texture);
						SetAssetStatus(inTransferTexture.texture, AssetStatus::eLoaded);
						CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: LOADED, real texture now visible (descriptor %u)", texture.descriptorIndex);
						CORI_PROFILER_MSG_CFP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Loaded, "%s Handle=[%u, %u] LOADED, real texture now visible (descriptor %u) (ticket %llu)", CORI_CLEAN_TYPE_NAME(Texture2), inTransferTexture.texture.GetIndex(), inTransferTexture.texture.GetVersion(), texture.descriptorIndex, static_cast<unsigned long long>(ticket));
					}

					VulkanEngine::AddWaitTimelineSemaphore(VulkanStreamingLine::GetTimelineSemaphoreHandle(), ticket, vk::PipelineStageFlagBits::eFragmentShader);

					inTransferAssets.clear();
				}
			}

			#endif

			if (!Get().m_BarrierCache.empty()) {
				CORI_PROFILE_GPU_ZONE_CP(Cori::ProfileParts::RenderingAssets, VulkanEngine::GetGraphicsGPUProfilerContext(), cmb, "Texture Acquire Barriers", Cori::ProfileColors::GPUBarrier);

				vk::DependencyInfo depInfo{
					.imageMemoryBarrierCount = static_cast<uint32_t>(Get().m_BarrierCache.size()),
					.pImageMemoryBarriers = Get().m_BarrierCache.data()
				};

				cmb.pipelineBarrier2(depInfo);
			}

			#if 0
			while (!Get().m_QueuedUploads.empty()) {
				auto& upload = Get().m_QueuedUploads.front();
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "ProcessUpdates: Queued upload retry", Cori::ProfileColors::Upload);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u]", upload.texture.GetIndex(), upload.texture.GetVersion());

				if (!IsHandleValid(upload.texture)) {
					CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: Handle invalid, queued upload dropped");
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] queued upload dropped (handle invalid) (gen=%u)", CORI_CLEAN_TYPE_NAME(Texture2), upload.texture.GetIndex(), upload.texture.GetVersion(), upload.loadGen);
					upload.imageUpload.resource.Destroy();
					Get().m_QueuedUploads.pop();
					continue;
				}

				if (upload.loadGen != Get().m_HandleAllocator.GetGeneration(upload.texture)) {
					CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: STALE (loadGen=%u, current gen=%u), queued upload dropped", upload.loadGen, Get().m_HandleAllocator.GetGeneration(upload.texture));
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eWarning, Cori::ProfileColors::Stale, "%s Handle=[%u, %u] queued upload dropped (STALE loadGen=%u, current gen=%u)", CORI_CLEAN_TYPE_NAME(Texture2), upload.texture.GetIndex(), upload.texture.GetVersion(), upload.loadGen, Get().m_HandleAllocator.GetGeneration(upload.texture));
					upload.imageUpload.resource.Destroy();
					Get().m_QueuedUploads.pop();
					continue;
				}

				VulkanStreamingLine::GenericUpload request{
					.resourceUpload = upload.imageUpload,
					.data = upload.data
				};

				auto result = VulkanStreamingLine::SubmitUploads(request);

				if (result) {
					Get().FindInTransferSlot(result.value()).emplace_back(TextureInTransfer{
						.image = upload.imageUpload.resource,
						.texture = upload.texture,
						.subresource = upload.imageUpload.range.subresourceLayers,
						.loadGen = upload.loadGen
					});

					SetAssetStatus(upload.texture, AssetStatus::eStreaming);
					CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: SUBMITTED (ticket=%llu), status=Streaming", static_cast<unsigned long long>(result.value()));
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Upload, "%s Handle=[%u, %u] queued upload SUBMITTED (ticket=%llu) (gen=%u), status=Streaming", CORI_CLEAN_TYPE_NAME(Texture2), upload.texture.GetIndex(), upload.texture.GetVersion(), static_cast<unsigned long long>(result.value()), upload.loadGen);

					Get().m_QueuedUploads.pop();
				} else {
					break;
				}
			}

			#endif

			Get().m_GPUAssetTables.Sync();
		}

		uint64_t VulkanTextureManager::GetTextureAssetTableBDA() {
			return Get().m_GPUAssetTables.GetVulkanBuffer().GetBDA();
		}

		void VulkanTextureManager::CreateTexture(const Core::Handle<Texture2> handle, const vk::ImageType type, const vk::Format format, const vk::Extent3D& extent, const uint32_t mipCount, const uint32_t layerCount, const vk::SampleCountFlagBits sampleFlags, const char* name /*""*/) {
			CORI_CORE_ASSERT(extent.width > 0 && extent.height > 0 && extent.depth > 0, "Invalid texture extent passed to VulkanTextureManager::CreateTexture." );

			vk::ImageCreateInfo imageCreateInfo {
				.imageType = type,
				.format = format,
				.extent = extent,
				.mipLevels = mipCount,
				.arrayLayers = layerCount,
				.samples = sampleFlags,
				.tiling = vk::ImageTiling::eOptimal,
				.usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
				.sharingMode = vk::SharingMode::eExclusive,
				.initialLayout = vk::ImageLayout::eUndefined
			};

			vma::AllocationCreateInfo allocInfo {
				.usage = vma::MemoryUsage::eAuto
			};

			bool named = strcmp(name, "") != 0;

			VulkanImage::CreateInfo info {
				.imageCreateInfo = &imageCreateInfo,
				.allocationCreateInfo = &allocInfo,
			};

			if (named) {
				info.name = name;
			}

			auto& texture = m_TexturePool[handle];

			texture.image = VulkanImage::Create(info);
			texture.descriptorIndex = m_FreeTextureDescriptorSlots.back();
			m_FreeTextureDescriptorSlots.pop_back();

			VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(texture.descriptorIndex, m_WhiteView);

			auto& table = m_GPUAssetTables[handle.GetIndex()];
			table.descriptorIndex = texture.descriptorIndex;
			table.version = handle.GetVersion();
		}

		bool VulkanTextureManager::UpdateTexture(const Core::Handle<Texture2> handle, std::vector<Byte>&& pixels, const vk::Offset3D& offset, const vk::Extent3D& extent, const vk::ImageSubresourceLayers& subresourceLayers, const uint32_t loadGen) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Upload);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] loadGen=%u", handle.GetIndex(), handle.GetVersion(), loadGen);
			CORI_CORE_ASSERT(IsHandleValid(handle), "Invalid handle.");

			auto& texture = m_TexturePool[handle];

			if (!(extent.width > 0 && extent.height > 0 && extent.depth > 0)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Invalid texture extent passed to UpdateTexture, skipping load.");
				SetAssetStatus(handle, AssetStatus::eLoadFailed);
				DestroyTexture(handle);
				return false;
			}

			VulkanStreamingLine::ImageUpload resUpload{
				.resource = texture.image,
				.range = { .offset = offset, .extent = extent, .subresourceLayers = subresourceLayers },
				.dstLayout = s_DstLayout,
				.dstQueueFamilyIndex = VulkanEngine::GetGraphicsQueueFamilyIndex()
			};

			VulkanStreamingLine::GenericUpload request{
				.resourceUpload = resUpload,
				.data = pixels
			};

			auto result = VulkanStreamingLine::SubmitUploads(request);

			if (result) {
				FindInTransferSlot(result.value()).emplace_back(TextureInTransfer{
					.image = texture.image,
					.texture = handle,
					.subresource = subresourceLayers,
					.loadGen = loadGen
				});

				SetAssetStatus(handle, AssetStatus::eStreaming);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Outcome: Upload SUBMITTED to streaming line (ticket=%llu), status=Streaming", static_cast<unsigned long long>(result.value()));
				CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Upload, "%s Handle=[%u, %u] upload SUBMITTED to streaming line (ticket=%llu), status=Streaming", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), static_cast<unsigned long long>(result.value()));
			} else {
				if (result.error() == ErrorCode::eInvalidData) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "VulkanStreamingLine returned with error code eInvalidData during UpdateTexture call, skipping load.");
					SetAssetStatus(handle, AssetStatus::eLoadFailed);
					DestroyTexture(handle);
					CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: streaming line returned eInvalidData, status=LoadFailed");
					CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eError, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] UpdateTexture FAILED: streaming line eInvalidData, status=LoadFailed", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion());
					return false;
				}

				m_QueuedUploads.emplace(resUpload, std::move(pixels), handle, loadGen);
				SetAssetStatus(handle, AssetStatus::eStreamingQueued);
				CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Outcome: streaming line full, upload QUEUED, status=StreamingQueued (still sampling WHITE)");
				CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Upload, "%s Handle=[%u, %u] upload QUEUED (streaming line full), status=StreamingQueued", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion());
			}

			return true;
		}

		void VulkanTextureManager::DestroyTexture(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Destroy);
			if (handle == m_PlaceholderTexture || handle == m_WhiteTexture) {
				CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, "Skipped: placeholder textures are never destroyed");
				return;
			}

			auto& texture = m_TexturePool[handle];

			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] descriptor %u (placeholderAssigned=%d, loaded=%d)", handle.GetIndex(), handle.GetVersion(), texture.descriptorIndex, static_cast<int>(texture.placeholderAssigned), static_cast<int>(texture.loaded));
			CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Destroy, "%s Handle=[%u, %u] DestroyTexture (descriptor %u, placeholderAssigned=%d, loaded=%d)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), texture.descriptorIndex, static_cast<int>(texture.placeholderAssigned), static_cast<int>(texture.loaded));

			if (!texture.placeholderAssigned && texture.loaded) {
				DeletionQueue::PushImage(texture.image);
				//if (texture.image.m_Image) {
				//}
			}

			if (texture.descriptorIndex != s_PlaceholderTextureDescriptorIndex && texture.descriptorIndex != s_WhiteTextureDescriptorIndex) {
				VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(texture.descriptorIndex, m_PlaceholderView);
				m_FreeTextureDescriptorSlots.emplace_back(texture.descriptorIndex);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Released descriptor %u (rebound to MISSING placeholder view, slot returned to free list)", texture.descriptorIndex);
			}

			//AssignPlaceholder(handle);

			texture.image = {};
			texture.view = nullptr;
			texture.loaded = false;
		}

		void VulkanTextureManager::ChangeView(const Core::Handle<Texture2> handle, const vk::ImageViewType viewType, const vk::ImageSubresourceRange& subresourceRange) {
			CORI_CORE_ASSERT(IsHandleValid(handle), "Invalid handle.");

			auto& texture = m_TexturePool[handle];

			VulkanImage::ImageViewKey viewKey{
				.type = viewType,
				.subresourceRange = subresourceRange
			};

			texture.view = texture.image.GetView(viewKey);
		}

		void VulkanTextureManager::UpdateView(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Loaded);
			CORI_CORE_ASSERT(IsHandleValid(handle), "Invalid handle.");

			auto& texture = m_TexturePool[handle];

			VulkanGlobalLayoutManager::UpdateSampledTextureDescriptor(texture.descriptorIndex, texture.view);
			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] descriptor %u -> REAL texture view (transfer done)", handle.GetIndex(), handle.GetVersion(), texture.descriptorIndex);
		}

		void VulkanTextureManager::AssignPlaceholder(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Missing);
			CORI_CORE_ASSERT(IsHandleValid(handle), "Invalid handle.");

			auto& texture = m_TexturePool[handle];
			texture.placeholderAssigned = true;
			texture.descriptorIndex = s_PlaceholderTextureDescriptorIndex;

			auto& tableEntry = m_GPUAssetTables[handle.GetIndex()];
			tableEntry.descriptorIndex = s_PlaceholderTextureDescriptorIndex;
			tableEntry.version = handle.GetVersion();

			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] -> MISSING placeholder (descriptor %u)", handle.GetIndex(), handle.GetVersion(), s_PlaceholderTextureDescriptorIndex);
			CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::Missing, "%s Handle=[%u, %u] assigned MISSING placeholder (descriptor %u)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), s_PlaceholderTextureDescriptorIndex);
		}

		void VulkanTextureManager::AssignWhitePlaceholder(const Core::Handle<Texture2> handle) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::White);
			CORI_CORE_ASSERT(IsHandleValid(handle), "Invalid handle.");

			auto& texture = m_TexturePool[handle];
			texture.placeholderAssigned = true;
			texture.descriptorIndex = s_WhiteTextureDescriptorIndex;

			auto& tableEntry = m_GPUAssetTables[handle.GetIndex()];
			tableEntry.descriptorIndex = s_WhiteTextureDescriptorIndex;
			tableEntry.version = handle.GetVersion();

			CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "Handle=[%u, %u] -> WHITE placeholder (descriptor %u)", handle.GetIndex(), handle.GetVersion(), s_WhiteTextureDescriptorIndex);
			CORI_PROFILER_MSG_SCFP(Cori::ProfileParts::RenderingAssets, Cori::eDebug, Cori::ProfileColors::White, "%s Handle=[%u, %u] assigned WHITE placeholder (descriptor %u)", CORI_CLEAN_TYPE_NAME(Texture2), handle.GetIndex(), handle.GetVersion(), s_WhiteTextureDescriptorIndex);
		}

		std::vector<VulkanTextureManager::TextureInTransfer>& VulkanTextureManager::FindInTransferSlot(const uint64_t value) {
			CORI_PROFILE_FUNCTION_CP(Cori::ProfileParts::RenderingAssets, Cori::ProfileColors::Upload);
			InTransferSlot* free = nullptr;
			InTransferSlot* bestPick = nullptr;

			for (auto& pair : m_TexturesInTransfer) {
				if (pair.ticket == value) {
					bestPick = &pair;
					break;
				}

				if (pair.texturesInTransfer.empty()) {
					free = &pair;
				}
			}

			if (bestPick) {
				bestPick->ticket = value;
				return bestPick->texturesInTransfer;
			}

			CORI_CORE_ASSERT(free, "Failed to find any free in transfer slot for a texture.");

			free->ticket = value;
			return free->texturesInTransfer;
		}

		SamplerHandle VulkanTextureManager::GetOrCreateSamplerImpl(const vk::SamplerCreateInfo& info, const char* alias /*""*/) {
			auto [it, result] = m_SamplerMap.try_emplace(info);
			bool aliasPresent = !CORI_IS_EMPTY_CSTR(alias);
			if (!result) {
				if (aliasPresent) {

					auto [it_, result_] = m_SamplerAliases.try_emplace(alias);
					if (result_) {
						it_->second = it->second;
					} else if (it_->second != it->second) {
						CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "A different sampler with alias '{}' already exists, ignoring alias.", alias);
					}
				}

				return it->second;
			}

			auto [result_, sampler] = VulkanEngine::GetLogicalDevice().createSampler(info);
			CORI_CORE_ASSERT(result_ == vk::Result::eSuccess, "Failed to create sampler. Error: {}", vk::to_string(result_));

			uint32_t slot = m_Samplers.size();
			m_Samplers.emplace_back(sampler);

			RenderThreadCommandQueue::Push([sampler, slot] {
				VulkanGlobalLayoutManager::UpdateSamplerDescriptor(slot, sampler);
			});

			it->second = slot;

			if (aliasPresent) {
				auto [it_, result__] = m_SamplerAliases.try_emplace(alias);
				if (result__) {
					it_->second = it->second;
				} else if (it_->second != it->second) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "A different sampler with alias '{}' already exists, ignoring alias.", alias);
				}
			}

			return slot;
		}

		void VulkanTextureManager::LoadSamplers() {
			std::lock_guard lk(m_SamplerMutex);
			std::filesystem::path userConfig = FileSystem::PathManager::GetAliasedPath("ASSET_DIR") / "Samplers.json";
			std::filesystem::path engineConfig = FileSystem::PathManager::GetAliasedPath("ENGINE_DATA") / "Samplers.json";

			auto ProcessConfig = [this](const std::filesystem::path& config) {
				std::string buffer;
				auto readError = glz::file_to_buffer(buffer, config.c_str());
				if (readError != glz::error_code::none) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::TextureManager }, "Failed to open sampler config file '{}', skipping it.", config.string());
				}

				//the fallback here is only for glaze to not bitch about a single sampler object in the json that failed to parse, so it doesnt abort parsing.
				//Even tho it will say that it got a fallback sampler in the console when parsing fails, the sampler won't be actually added, i rely on GetSampler to return a default sampler when it cant find a sampler with the given alias.
				std::vector<Utility::GlazeWithFallback<SamplerJsonDef, []{ return SamplerJsonDef{ .internalValue = UINT32_MAX }; }, "Sampler config in VulkanTextureManager. Fallback is just to skip this one, the actual vulkan sampler will not be created from this fallback entry.">> samplers;

				auto parseError = glz::read<Utility::ReflectEnumsOpts{}>(samplers, buffer);
				if (parseError) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Core::Self, Logger::Tags::Core::AssetManager }, "Failed to parse sampler configs from 'Samplers.json', error: {}", glz::format_error(parseError, buffer));
					return;
				}

				for (auto& def : samplers) {
					if (def->internalValue != UINT32_MAX) {
						vk::SamplerCreateInfo info{
							.flags = def->Flags,
							.magFilter = def->MagFilter,
							.minFilter = def->MinFilter,
							.addressModeU = def->AddressModeU,
							.addressModeV = def->AddressModeV,
							.addressModeW = def->AddressModeW,
							.mipLodBias = def->MipLoadBias,
							.anisotropyEnable = def->AnisotropyEnable,
							.maxAnisotropy = def->MaxAnisotropy,
							.compareEnable = def->CompareEnable,
							.compareOp = def->CompareOp,
							.minLod = def->MinLod,
							.maxLod = def->MaxLod,
							.borderColor = def->BorderColor,
							.unnormalizedCoordinates = def->UnnormalizedCoordinates
						};

						static_cast<void>(GetOrCreateSamplerImpl(info, def->Alias.c_str()));
					}
				}
			};

			ProcessConfig(userConfig);
			ProcessConfig(engineConfig);
		}
		std::size_t VulkanTextureManager::SCIHasher::operator()(const vk::SamplerCreateInfo& info) const noexcept {
			uint64_t hash;

			Utility::HashCombine(hash, static_cast<uint32_t>(info.flags));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.magFilter));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.minFilter));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.mipmapMode));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.addressModeU));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.addressModeV));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.addressModeW));
			Utility::HashCombine(hash, info.mipLodBias);
			Utility::HashCombine(hash, static_cast<uint32_t>(info.anisotropyEnable));
			Utility::HashCombine(hash, info.maxAnisotropy);
			Utility::HashCombine(hash, static_cast<uint32_t>(info.compareEnable));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.compareOp));
			Utility::HashCombine(hash, info.minLod);
			Utility::HashCombine(hash, info.maxLod);
			Utility::HashCombine(hash, static_cast<uint32_t>(info.borderColor));
			Utility::HashCombine(hash, static_cast<uint32_t>(info.unnormalizedCoordinates));

			if (info.pNext) {
				vk::StructureType type = *static_cast<const vk::StructureType*>(info.pNext);
				switch (type) {
				case vk::StructureType::eSamplerBlockMatchWindowCreateInfoQCOM:
					{
						const auto* data = static_cast<const vk::SamplerBlockMatchWindowCreateInfoQCOM*>(info.pNext);
						Utility::HashCombine(hash, data->windowExtent.height);
						Utility::HashCombine(hash, data->windowExtent.width);
						Utility::HashCombine(hash, static_cast<uint32_t>(data->windowCompareMode));
						break;
					}
				case vk::StructureType::eSamplerBorderColorComponentMappingCreateInfoEXT:
					{
						const auto* data = static_cast<const vk::SamplerBorderColorComponentMappingCreateInfoEXT*>(info.pNext);
						Utility::HashCombine(hash, data->components.r);
						Utility::HashCombine(hash, data->components.g);
						Utility::HashCombine(hash, data->components.b);
						Utility::HashCombine(hash, data->components.a);
						Utility::HashCombine(hash, static_cast<uint32_t>(data->srgb));
						break;
					}
				case vk::StructureType::eSamplerCubicWeightsCreateInfoQCOM:
					{
						const auto* data = static_cast<const vk::SamplerCubicWeightsCreateInfoQCOM*>(info.pNext);
						Utility::HashCombine(hash, static_cast<uint32_t>(data->cubicWeights));
						break;
					}
				case vk::StructureType::eSamplerCustomBorderColorCreateInfoEXT:
					{
						const auto* data = static_cast<const vk::SamplerCustomBorderColorCreateInfoEXT*>(info.pNext);
						Utility::HashCombine(hash, data->customBorderColor.uint32[0]);
						Utility::HashCombine(hash, data->customBorderColor.uint32[1]);
						Utility::HashCombine(hash, data->customBorderColor.uint32[2]);
						Utility::HashCombine(hash, data->customBorderColor.uint32[3]);
						Utility::HashCombine(hash, static_cast<uint32_t>(data->format));
						break;
					}
				case vk::StructureType::eSamplerReductionModeCreateInfo:
					{
						const auto* data = static_cast<const vk::SamplerReductionModeCreateInfo*>(info.pNext);
						Utility::HashCombine(hash, static_cast<uint32_t>(data->reductionMode));
						break;
					}
				default:
					{
						break;
					}
				}
			}

			return hash;
		}

		VulkanTextureManager::WorkerPayload::~WorkerPayload() {
			if (m_Image.m_Image && m_Params.ticket != 0) {
				TextureInTransfer2 dropped;
				dropped.image = m_Image;
				dropped.ticket = m_Params.ticket;
				Get().m_LoadingQueue.push_back(std::move(dropped));
				return;
			}

			m_Image.Destroy();
		}

		VulkanTextureManager::WorkerPayload::WorkerPayload(WorkerPayload&& other) noexcept {
			m_Image = other.m_Image;
			m_PixelData = std::move(other.m_PixelData);
			m_Params = other.m_Params;
			other.Release();
		}

		VulkanTextureManager::WorkerPayload& VulkanTextureManager::WorkerPayload::operator=(WorkerPayload&& other) noexcept {
			if (m_Image.m_Image) {
				m_Image.Destroy();
			}

			m_Image = other.m_Image;
			m_PixelData = std::move(other.m_PixelData);
			m_Params = other.m_Params;
			other.Release();
			return *this;
		}

		void VulkanTextureManager::WorkerPayload::Release() {
			CORI_PROFILE_FUNCTION();
			m_Image = {};
			m_PixelData = std::vector<Byte>{};
			m_Params = {};
		}

	}
}
