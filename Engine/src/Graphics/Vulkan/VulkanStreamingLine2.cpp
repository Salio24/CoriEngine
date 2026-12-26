#include "VulkanStreamingLine2.hpp"
#include "DeletionQueue.hpp"
#include "FrameScheduler.hpp"

namespace Cori {
	namespace Graphics {
		static std::unique_lock<std::mutex> SpinLock(std::mutex& mutex, [[maybe_unused]] const char* name) {
			constexpr uint32_t maxTries = 2048;
			constexpr uint32_t pausesPerTry = 8;

			std::unique_lock lk(mutex, std::try_to_lock);
			if (lk.owns_lock()) {
				return lk;
			}

			CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Waiting for a streaming line lock", Cori::ProfileColors::Process);
			CORI_PROFILER_ZONE_TEXT_P(Cori::ProfileParts::RenderingAssets, name);

			for (uint32_t i = 0; i < maxTries; i++) {
				if (lk.try_lock()) {
					return lk;
				}

				for (uint32_t j = 0; j < pausesPerTry; j++) {
					__builtin_ia32_pause(); //clion thinks this doesn't exist lol
				}
			}

			lk.lock();
			return lk;
		}

		void VulkanStreamingLine2::Init(const bool allocateAtOnce) {
			CORI_CORE_ASSERT(!s_Instance, "VulkanStreamingLine2 is already initialized.");
			s_Instance = std::unique_ptr<VulkanStreamingLine2>(new VulkanStreamingLine2(allocateAtOnce));
		}

		void VulkanStreamingLine2::Shutdown() {
			s_Instance.reset();
		}

		VulkanStreamingLine2& VulkanStreamingLine2::Get() {
			CORI_CORE_ASSERT(s_Instance, "Calling VulkanStreamingLine::Get but it was already destroyed or not yet created.");
			return *s_Instance;
		}

		//PS: lockelss will prob be a bit faster than vma + 2 vector + locks, but hell nah im not spending 3 weeks on that
		std::expected<VulkanStreamingLine2::StagingReservation, ErrorCode> VulkanStreamingLine2::ReserveStaging(const uint64_t size, const uint32_t align, const bool waiting) {
			Get().Ensure();
			if (size > Get().m_StagingSize || align > s_MaxBlockSize) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::StreamingLine }, "Can't reserve '{}' bytes of staging with alignment '{}', the staging buffer is '{}' bytes and the highest supported alignment is '{}'.", size, align, Get().m_StagingSize, s_MaxBlockSize);
				return std::unexpected(ErrorCode::eInvalidParams);
			}

			if (align % 4 != 0) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::StreamingLine }, "Can't reserve '{}' bytes of staging with alignment '{}', the alignment has to be a multiple of 4.", size, align);
				return std::unexpected(ErrorCode::eInvalidParams);
			}

			auto epoch = Get().m_LastSeenTimeline.load(std::memory_order_acquire);

			auto alloc = [](const uint64_t size, const uint32_t align) -> std::optional<StagingReservation> {
				//TODO: maybe a high priority lock will gain something here?
				auto lk = SpinLock(Get().m_AllocatorLock, "allocator lock");

				vma::VirtualAllocationCreateInfo allocInfo {
					.size = size,
					.alignment = align,
					.flags = vma::VirtualAllocationCreateFlagBits::eStrategyMinTime
				};

				vk::DeviceSize offset;
				auto [result, alloc] = Get().m_StagingBlock.virtualAllocate(allocInfo, offset);
				if (result != vk::Result::eSuccess) {
					return std::nullopt;
				}

				return StagingReservation{
					.data = Get().m_StagingMapping + offset,
					.offset = offset,
					.size = size,
					.allocation = alloc
				};
			};

			if (waiting) {
				auto result = alloc(size, align);

				{
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture staging reserve", Cori::ProfileColors::Upload);
					while (!result) {
						Get().m_LastSeenTimeline.wait(epoch, std::memory_order_relaxed);
						epoch = Get().m_LastSeenTimeline.load(std::memory_order_relaxed);
						result = alloc(size, align);
					}
				}


				return result.value();
			}

			auto result = alloc(size, align);
			if (!result) {
				return std::unexpected(ErrorCode::eNotReady);
			}

			return result.value();
		}

		void VulkanStreamingLine2::ReleaseStaging(const StagingReservation& reservation) {
			auto lk = SpinLock(Get().m_AllocatorLock, "allocator lock");
			Get().m_StagingBlock.free(reservation.allocation);
		}

		std::expected<uint64_t, ErrorCode> VulkanStreamingLine2::SubmitReserved(const StagingReservation& reservation, const std::span<BufferDestination>& destinations) {
			//TODO
		}

		VulkanStreamingLine2::VulkanStreamingLine2(const bool allocateAtOnce) {

			m_HoldFlags = FrameUseBits::eNone;
			m_HoldFlags |= g_GraphicsMemoryConfig.StreamingLineSubmitHoldMode == FrameUsagePresets::ePCIeLink ? FrameUseBits::ePCIeLink : FrameUseBits::eNone;
			m_HoldFlags |= g_GraphicsMemoryConfig.StreamingLineSubmitHoldMode == FrameUsagePresets::eDram ? FrameUseBits::eDramLink : FrameUseBits::eNone;
			m_HoldFlags |= g_GraphicsMemoryConfig.StreamingLineSubmitHoldMode == FrameUsagePresets::eDramAndPCIe ? FrameUseBits::eDramLink | FrameUseBits::ePCIeLink : FrameUseBits::eNone;

			{
				vk::CommandPoolCreateInfo poolInfo{
					.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
					.queueFamilyIndex = VulkanEngine::GetTransferQueueFamilyIndex()
				};

				auto [result, pool] = VulkanEngine::GetLogicalDevice().createCommandPool(poolInfo);
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to create graphics command pool. Error: {}", vk::to_string(result));
				m_Cmp = pool;
				VulkanEngine::SetDebugName(m_Cmp, "VulkanStreamingLine2 graphics command pool");
			}

			vk::CommandBufferAllocateInfo allocInfo{
				.commandPool = m_Cmp,
				.level = vk::CommandBufferLevel::ePrimary,
				.commandBufferCount = MAX_TRANSFERS_IN_FLIGHT_2 + 1
			};

			auto [result_, buffers] = VulkanEngine::GetLogicalDevice().allocateCommandBuffers(allocInfo);
			CORI_CORE_ASSERT(result_ == vk::Result::eSuccess, "Failed to create command buffers. Error: {}", vk::to_string(result_));

			for (uint32_t i = 0; i < MAX_TRANSFERS_IN_FLIGHT_2 + 1; i++) {
				VulkanEngine::SetDebugName(buffers[i], std::format("VulkanStreamingLine2 cmb {}", i));
				m_Ring[i].cmb = buffers[i];
			}

			vk::SemaphoreTypeCreateInfo semType {
				.semaphoreType = vk::SemaphoreType::eTimeline,
				.initialValue = 0
			};

			vk::SemaphoreCreateInfo semInfo {
				.pNext = &semType,
			};

			auto [result2, semaphore] = VulkanEngine::GetLogicalDevice().createSemaphore(semInfo);

			CORI_CORE_ASSERT(result2 == vk::Result::eSuccess, "Failed to create timeline semaphore for VulkanStreamingLine2. Error: {}", vk::to_string(result2));
			VulkanEngine::SetDebugName(semaphore, "VulkanStreamingLine2 timeline semaphore");
			m_Timeline = semaphore;

			m_TimestampPeriod = VulkanEngine::GetPhysicalDeviceProperties().limits.timestampPeriod;

			const auto families = VulkanEngine::GetPhysicalDevice().getQueueFamilyProperties();
			uint32_t validBits = families[VulkanEngine::GetTransferQueueFamilyIndex()].timestampValidBits;
			if (validBits == 0) {
				//TODO: handle ts, set a fixed generous budget
			}
			m_ValidMask = validBits >= 64 ? ~0ull : (1ull << validBits) - 1;

			vk::QueryPoolCreateInfo qpci{
				.queryType = vk::QueryType::eTimestamp,
				.queryCount = 2 * (MAX_TRANSFERS_IN_FLIGHT_2 + 1)
			};

			auto [result, pool] = VulkanEngine::GetLogicalDevice().createQueryPool(qpci);
			CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to create query pool for VulkanStreamingLine2. Error: {}", vk::to_string(result));
			VulkanEngine::GetLogicalDevice().resetQueryPool(pool, 0, qpci.queryCount);
			VulkanEngine::SetDebugName(pool, "VulkanStreamingLine2 query pool");
			m_QueryPool = pool;

			m_StagingSize = g_GraphicsMemoryConfig.LineStagingSizeMiB * 1024 * 1024;
			m_TargetChunkDurationUs = g_GraphicsMemoryConfig.StreamingLineTargetUs;

			Calibrate();

			if (allocateAtOnce) {
				Ensure();
			}
		}

		std::optional<ErrorCode> VulkanStreamingLine2::ValidateImageDst(const StagingReservation& reservation, const ImageDestination& destination) {
			//TODO
			return std::nullopt;
		}

		std::optional<ErrorCode> VulkanStreamingLine2::ValidateBufferDst(const StagingReservation& reservation, const BufferDestination& destination) {
			//TODO
			return std::nullopt;
		}

		std::expected<uint64_t, ErrorCode> VulkanStreamingLine2::SubmitReserved(const StagingReservation& reservation, const ImageDestination& destination, const UploadBarrierOrder order) {
			Get().Ensure();
			auto result = ValidateImageDst(reservation, destination);
			if (result) {
				return std::unexpected(result.value());
			}

			Upload upload;
			upload.reservation = reservation;
			upload.destinations[0] = destination;
			upload.dstCount = 1;
			upload.order = order;

			{
				auto lk = SpinLock(Get().m_VectorLock, "vector lock");
				upload.ticket = Get().m_NextTicket++;
				Get().m_Writing.emplace_back(upload);
				Get().m_BytesSubmitted.fetch_add(reservation.size, std::memory_order_relaxed);
			}

			Get().m_BytesSubmitted.notify_all();

			return upload.ticket;
		}

		bool VulkanStreamingLine2::CheckTicket(const uint64_t ticket) {
			return Get().m_LastSeenTimeline.load(std::memory_order_acquire) >= ticket;
		}

		uint64_t VulkanStreamingLine2::GetLastSeenTimeline() {
			return Get().m_LastSeenTimeline.load(std::memory_order_acquire);
		}

		vk::Semaphore VulkanStreamingLine2::GetTimelineSemaphore() {
			return Get().m_Timeline;
		}

		VulkanStreamingLine2::~VulkanStreamingLine2() {
			m_Running.store(false, std::memory_order_relaxed);

			m_BytesSubmitted.fetch_add(1, std::memory_order_release);
			m_BytesSubmitted.notify_all();

			if (m_StreamingThread.joinable()) {
				m_StreamingThread.request_stop();
				m_StreamingThread.join();
			}

			auto result = VulkanEngine::GetLogicalDevice().waitIdle();

			if (result != vk::Result::eSuccess) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::StreamingLine }, "Calling wait idle on device has failed with error {}, anyway...", vk::to_string(result));
			}

			for (uint32_t i = 0; i < m_Ring.size(); i++) {
				auto& slot = m_Ring[i];
				if (slot.submitSize > 0) {
					RetireSlot(i);
				}

				VulkanEngine::GetLogicalDevice().freeCommandBuffers(m_Cmp, 1, &slot.cmb);
			}

			VulkanEngine::GetLogicalDevice().destroyCommandPool(m_Cmp);

			VulkanEngine::GetLogicalDevice().destroySemaphore(m_Timeline);

			VulkanEngine::GetLogicalDevice().destroyQueryPool(m_QueryPool);

			if (!m_Ready.load(std::memory_order_relaxed)) {
				return;
			}

			VulkanEngine::GetAllocator().unmapMemory(m_StagingBuffer.m_Allocation);

			DeletionQueue::PushBuffer(m_StagingBuffer);

			DeletionQueue::PushVirtualBlock(m_StagingBlock);
		}

		void VulkanStreamingLine2::Ensure() {
			if (m_Ready.load(std::memory_order_acquire)) {
				return;
			}

			std::unique_lock lk(m_InitLock);
			if (m_Ready.load(std::memory_order_relaxed)) {
				return;
			}

			vk::BufferCreateInfo stagingCreateInfo {
				.size = m_StagingSize,
				.usage = vk::BufferUsageFlagBits::eTransferSrc,
				.sharingMode = vk::SharingMode::eExclusive
			};

			vma::AllocationCreateInfo allocCreateInfo {
				.flags = vma::AllocationCreateFlagBits::eHostAccessSequentialWrite | vma::AllocationCreateFlagBits::eMapped,
				.usage = vma::MemoryUsage::eAuto,
			};

			VulkanBuffer::CreateInfo stagingInfo {
				.bufferCreateInfo = &stagingCreateInfo,
				.allocationCreateInfo = &allocCreateInfo,
				.name = "VulkanStreamingLine2 staging buffer"
			};

			m_StagingBuffer = VulkanBuffer::Create(stagingInfo);

			auto mapped = VulkanEngine::GetAllocator().mapMemory(m_StagingBuffer.m_Allocation);
			CORI_CORE_ASSERT(mapped.result == vk::Result::eSuccess, "Failed to map staging block for VulkanStreamingLine2. Error: {}", vk::to_string(mapped.result));
			m_StagingMapping = static_cast<Byte*>(mapped.value);
			std::memset(mapped.value, 0, m_StagingSize);


			vma::VirtualBlockCreateInfo blockInfo {
				.size = m_StagingSize,
				.flags = vma::VirtualBlockCreateFlagBits::eLinearAlgorithm
			};

			auto [result, block] = vma::createVirtualBlock(blockInfo);
			CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to create vma virtual block for VulkanStreamingLine2. Error: {}", vk::to_string(result));
			m_StagingBlock = block;

			m_Writing.reserve(1024);
			m_CopySrc.reserve(1024);

			for (auto& slot : m_Ring) {
				slot.uploads.reserve(512);
			}

			m_Ready.store(true, std::memory_order_release);

			m_Running.store(true, std::memory_order_relaxed);

			m_StreamingThread = std::jthread([this] {
				StTask();
			});
		}

		void VulkanStreamingLine2::Calibrate() {
			vk::BufferCreateInfo dstCreateInfo {
				.size = m_CalibrationBytes,
				.usage = vk::BufferUsageFlagBits::eTransferDst,
				.sharingMode = vk::SharingMode::eExclusive
			};

			vma::AllocationCreateInfo dstAlloc {
				.usage = vma::MemoryUsage::eAutoPreferDevice
			};

			VulkanBuffer dst = VulkanBuffer::Create(VulkanBuffer::CreateInfo{
				.bufferCreateInfo = &dstCreateInfo,
				.allocationCreateInfo = &dstAlloc,
				.name = "VulkanChunkedStreamingLine calibration dst"
			});

			vk::BufferCreateInfo srcCreateInfo {
				.size = m_CalibrationBytes,
				.usage = vk::BufferUsageFlagBits::eTransferSrc,
				.sharingMode = vk::SharingMode::eExclusive
			};

			vma::AllocationCreateInfo srcAlloc {
				.flags = vma::AllocationCreateFlagBits::eHostAccessSequentialWrite | vma::AllocationCreateFlagBits::eMapped,
				.usage = vma::MemoryUsage::eAutoPreferHost
			};

			VulkanBuffer src = VulkanBuffer::Create(VulkanBuffer::CreateInfo{
				.bufferCreateInfo = &srcCreateInfo,
				.allocationCreateInfo = &srcAlloc,
				.name = "VulkanChunkedStreamingLine calibration src"
			});

			auto& slot = m_Ring[0];

			for (uint32_t i = 0; i < s_TotalSampleCount; i++) {
				VulkanEngine::GetLogicalDevice().resetQueryPool(m_QueryPool, 0, 2);

				auto result = slot.cmb.begin(vk::CommandBufferBeginInfo{
					.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
				});
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to start recording of cmb for streaming line");

				slot.cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_QueryPool, 0);
				vk::BufferCopy2 region{ .srcOffset = 0, .dstOffset = 0, .size = m_CalibrationBytes };
				slot.cmb.copyBuffer2(vk::CopyBufferInfo2{ .srcBuffer = src.m_Buffer, .dstBuffer = dst.m_Buffer, .regionCount = 1, .pRegions = &region });
				slot.cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_QueryPool, 1);

				result = slot.cmb.end();
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to end recording of cmb for streaming line");

				uint64_t value = m_NextTicket++;

				vk::SemaphoreSubmitInfo ssi{
					.semaphore = m_Timeline,
					.value = value,
					.stageMask = vk::PipelineStageFlagBits2::eAllCommands
				};

				vk::CommandBufferSubmitInfo cbsi{
					.commandBuffer = slot.cmb
				};

				vk::SubmitInfo2 si{
					.commandBufferInfoCount = 1,
					.pCommandBufferInfos = &cbsi,
					.signalSemaphoreInfoCount = 1,
					.pSignalSemaphoreInfos = &ssi
				};

				result = VulkanEngine::SubmitToTransferQueue(si);
				VulkanDeviceLossDebug::CheckResult(result, "vkQueueSubmit on the transfer queue (VulkanStreamingLine2)");
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to submit to transfer queue from VulkanStreamingLine2. Error: {}", vk::to_string(result));

				vk::SemaphoreWaitInfo swi{
					.semaphoreCount = 1,
					.pSemaphores = &m_Timeline,
					.pValues = &value
				};

				result = VulkanEngine::GetLogicalDevice().waitSemaphores(&swi, UINT64_MAX);
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to wait on timeline semaphore of streaming line");

				double s = ReadBackTimestamps(0);
				double mb = static_cast<double>(m_CalibrationBytes) / (1024.0 * 1024.0);

				AddRateSample(mb / s);
			}

			dst.Destroy();
			src.Destroy();

			CORI_CORE_INFO_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::StreamingLine }, "Streaming line link rate: {:.2f} GiB/s on queue family {}.", m_RateEstimate / 1024.0, VulkanEngine::GetTransferQueueFamilyIndex());
		}

		void VulkanStreamingLine2::StTask() {
			SetThreadName("Streaming");
			while (m_Running.load(std::memory_order_relaxed)) {
				if (!m_Ready.load(std::memory_order_relaxed)) {
					continue;
				}

				auto submitted = m_BytesSubmitted.load(std::memory_order_acquire);
				if (!m_Running.load(std::memory_order_relaxed)) {
					break;
				}

				if (submitted != m_BytesProcessed) {
					RecordAndSubmit();
					continue;
				}

				if (m_BytesInFlight != 0) {
					auto waitOnIndex = (m_NextSlotIndex + 1) % (MAX_TRANSFERS_IN_FLIGHT_2 + 1);
					auto& waitOnSlot = m_Ring[waitOnIndex];

					if (waitOnSlot.submitSize > 0) {
						RetireSlot(waitOnIndex);
					}

					m_NextSlotIndex = (m_NextSlotIndex + 1) % (MAX_TRANSFERS_IN_FLIGHT_2 + 1);
					continue;
				}

				if (submitted == m_BytesProcessed) {
					m_BytesSubmitted.wait(submitted, std::memory_order_relaxed);
				}
			}
		}

		void VulkanStreamingLine2::RecordAndSubmit() {
			{
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Streaming line: take submitted uploads", Cori::ProfileColors::Upload);
					auto lk = SpinLock(Get().m_VectorLock, "vector lock");
					std::swap(m_Writing, m_CopySrc);
				}

				m_Pending.append_range(m_CopySrc);
				m_CopySrc.clear();

				auto& slot = m_Ring[m_NextSlotIndex];

				CORI_PROFILER_PLOT("Streaming link rate estimate (GiB/s)", m_RateEstimate / 1024.0);
				auto byteBudget = static_cast<uint64_t>(m_RateEstimate / 1'000'000.0 * static_cast<double>(m_TargetChunkDurationUs) * 1024.0 * 1024.0);

				uint64_t bytesInSubmit = 0;
				uint64_t lastTicketInSubmit = 0;

				VulkanEngine::GetLogicalDevice().resetQueryPool(m_QueryPool, 2 * m_NextSlotIndex, 2);

				auto result = slot.cmb.begin(vk::CommandBufferBeginInfo{
					.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
				});
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to start recording of cmb for streaming line");

				slot.cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_QueryPool, 2 * m_NextSlotIndex);

				auto recordNextUpload = [&, this](const Upload& upload) {
					for (uint32_t i = 0; i < upload.dstCount; i++) {
						if (std::holds_alternative<BufferDestination>(upload.destinations[i])) {
							auto& bufferDst = std::get<BufferDestination>(upload.destinations[i]);
							//TODO

						} else {
							auto& imageDst = std::get<ImageDestination>(upload.destinations[i]);
							vk::ImageSubresourceRange range{
								.aspectMask = imageDst.subresourceLayers.aspectMask,
								.baseMipLevel = imageDst.subresourceLayers.mipLevel,
								.levelCount = 1,
								.baseArrayLayer = imageDst.subresourceLayers.baseArrayLayer,
								.layerCount = imageDst.subresourceLayers.layerCount
							};

							if (upload.order == UploadBarrierOrder::eFirst || upload.order == UploadBarrierOrder::eOnly) {
								vk::ImageMemoryBarrier2 br{
									.srcStageMask = vk::PipelineStageFlagBits2::eNone,
									.srcAccessMask = vk::AccessFlagBits2::eNone,
									.dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
									.dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
									.oldLayout = vk::ImageLayout::eUndefined,
									.newLayout = vk::ImageLayout::eTransferDstOptimal,
									.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
									.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
									.image = imageDst.resource.m_Image,
									.subresourceRange = range
								};

								slot.cmb.pipelineBarrier2(vk::DependencyInfo{
									.imageMemoryBarrierCount = 1,
									.pImageMemoryBarriers = &br
								});
							}

							vk::BufferImageCopy2 region{
								.bufferOffset = upload.reservation.offset + imageDst.reservationOffset,
								.bufferRowLength = 0,
								.bufferImageHeight = 0,
								.imageSubresource = imageDst.subresourceLayers,
								.imageOffset = imageDst.offset,
								.imageExtent = imageDst.extent
							};

							slot.cmb.copyBufferToImage2(vk::CopyBufferToImageInfo2{
								.srcBuffer = m_StagingBuffer.m_Buffer,
								.dstImage = imageDst.resource.m_Image,
								.dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
								.regionCount = 1,
								.pRegions = &region
							});

							if (upload.order == UploadBarrierOrder::eLast || upload.order == UploadBarrierOrder::eOnly) {
								vk::ImageMemoryBarrier2 br{
									.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
									.srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
									.dstStageMask = vk::PipelineStageFlagBits2::eNone,
									.dstAccessMask = vk::AccessFlagBits2::eNone,
									.oldLayout = vk::ImageLayout::eTransferDstOptimal,
									.newLayout = imageDst.dstLayout,
									.srcQueueFamilyIndex = VulkanEngine::GetTransferQueueFamilyIndex(),
									.dstQueueFamilyIndex = imageDst.dstQueueFamilyIndex,
									.image = imageDst.resource.m_Image,
									.subresourceRange = range
								};

								slot.cmb.pipelineBarrier2(vk::DependencyInfo{
									.imageMemoryBarrierCount = 1,
									.pImageMemoryBarriers = &br
								});
							}
						}
					}

					slot.uploads.emplace_back(upload.reservation.allocation);

					bytesInSubmit += upload.reservation.size;
					lastTicketInSubmit = std::max(lastTicketInSubmit, upload.ticket);
				};

				[[maybe_unused]] GPUProfilerSpanZone copiesZone;
				CORI_PROFILE_GPU_SPAN_BEGIN_C(copiesZone, VulkanEngine::GetTransferGPUProfilerContext(), slot.cmb, "Chunked Streaming Copies", Cori::ProfileColors::GPUTransfer);
				{
					auto& upload = m_Pending.front();
					recordNextUpload(upload);
					m_Pending.pop_front();
				}

				while (!m_Pending.empty()) {
					auto& upload = m_Pending.front();
					if (bytesInSubmit + upload.reservation.size < byteBudget) {
						recordNextUpload(upload);
						m_Pending.pop_front();
						continue;
					}

					break;
				}

				CORI_PROFILE_GPU_SPAN_END(copiesZone);
				slot.cmb.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_QueryPool, 2 * m_NextSlotIndex + 1);

				result = slot.cmb.end();
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to end recording of cmb for streaming line");

				slot.submitSize = bytesInSubmit;
				slot.timelineValue = lastTicketInSubmit;

				auto waitOnIndex = (m_NextSlotIndex + 1) % (MAX_TRANSFERS_IN_FLIGHT_2 + 1);
				auto& waitOnSlot = m_Ring[waitOnIndex];

				if (waitOnSlot.submitSize > 0) {
					RetireSlot(waitOnIndex);
				}

				//TODO: for arena staging fallback, also wait on i ts timeline

				vk::SemaphoreSubmitInfo ssi{
					.semaphore = m_Timeline,
					.value = lastTicketInSubmit,
					.stageMask = vk::PipelineStageFlagBits2::eAllCommands
				};

				vk::CommandBufferSubmitInfo cbsi{
					.commandBuffer = slot.cmb
				};

				slot.timelineValue = lastTicketInSubmit;

				vk::SubmitInfo2 si{
					.commandBufferInfoCount = 1,
					.pCommandBufferInfos = &cbsi,
					.signalSemaphoreInfoCount = 1,
					.pSignalSemaphoreInfos = &ssi
				};

				if (FrameScheduler::IsUsed(m_HoldFlags)) {
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Streaming line: paused by the frame scheduler", Cori::ProfileColors::Process);
					FrameScheduler::WaitWhileFrameUsesAnyOf(m_HoldFlags);
				}

				m_BytesProcessed += slot.submitSize;
				m_BytesInFlight += slot.submitSize;
				m_NextSlotIndex = (m_NextSlotIndex + 1) % (MAX_TRANSFERS_IN_FLIGHT_2 + 1);
				VulkanEngine::SubmitToTransferQueue(si);
		}

		void VulkanStreamingLine2::RetireSlot(const uint32_t index) {
			auto& waitOnSlot = m_Ring[index];
			vk::SemaphoreWaitInfo swi{
				.semaphoreCount = 1,
				.pSemaphores = &m_Timeline,
				.pValues = &waitOnSlot.timelineValue
			};

			{
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Streaming line: wait for the transfer", Cori::ProfileColors::Upload);
				auto result = VulkanEngine::GetLogicalDevice().waitSemaphores(&swi, UINT64_MAX);
				CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to wait on timeline semaphore of streaming line");
			}

			{
				//TODO: if this is not lighting fast, use 2 atomics, one update before, that is used for ticket checkers, the one after is signal for allocation retry
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Streaming line: free staging", Cori::ProfileColors::Free);
				CORI_PROFILER_ZONE_TEXT_FP(Cori::ProfileParts::RenderingAssets, "%u allocations", static_cast<uint32_t>(waitOnSlot.uploads.size()));
				uint32_t freed = 0;
				auto freePart = [&] {
					uint32_t toFree = std::min<uint32_t>(m_FreeAtaTime, waitOnSlot.uploads.size() - freed);
					for (uint32_t i = freed; i < freed + toFree; i++) {
						m_StagingBlock.free(waitOnSlot.uploads[i]);
					}

					freed += toFree;
				};

				while (freed < waitOnSlot.uploads.size()) {
					//TODO: maybe a low priority lock will gain something here?
					auto lk = SpinLock(Get().m_AllocatorLock, "allocator lock");
					freePart();
				}

				waitOnSlot.uploads.clear();
			}

			m_LastSeenTimeline.store(waitOnSlot.timelineValue, std::memory_order_release);
			m_LastSeenTimeline.notify_all();

			double s = ReadBackTimestamps(index);
			double mb = static_cast<double>(waitOnSlot.submitSize) / (1024.0 * 1024.0);

			AddRateSample(mb / s);
			m_BytesInFlight -= waitOnSlot.submitSize;
			waitOnSlot.submitSize = 0;
		}

		double VulkanStreamingLine2::ReadBackTimestamps(const uint32_t slotIndex) {
			std::array<uint64_t, 2> stamps{};
			auto result = VulkanEngine::GetLogicalDevice().getQueryPoolResults(m_QueryPool, 2 * slotIndex, 2, sizeof(stamps), stamps.data(), sizeof(uint64_t), vk::QueryResultFlagBits::e64);
			CORI_CORE_ASSERT(result == vk::Result::eSuccess, "Failed to get query timestamp results for streaming line");

			return static_cast<double>((stamps[1] - stamps[0]) & m_ValidMask) * m_TimestampPeriod * 1.0e-9;
		}

		void VulkanStreamingLine2::AddRateSample(const double MBps) {
			m_RateSamples[m_NextSample] = MBps;
			m_NextSample = (m_NextSample + 1) % m_RateSamples.size();
			m_SampleCount = std::min<uint32_t>(m_SampleCount + 1, m_RateSamples.size());

			std::array<double, 9> copy = m_RateSamples;
			std::sort(copy.begin(), copy.begin() + m_SampleCount);
			m_RateEstimate = copy[m_SampleCount / 2];
		}
	}
}
