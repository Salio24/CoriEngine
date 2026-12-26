#pragma once
#include "FrameScheduler.hpp"
#include "VulkanBuffer.hpp"
#include "VulkanEngine.hpp"
#include "VulkanImage.hpp"

namespace Cori {
	namespace Graphics {

		static constexpr uint32_t MAX_TRANSFERS_IN_FLIGHT_2{ 2 };

		class VulkanStreamingLine2 {
			static constexpr uint32_t MAX_PACKED_DESTINATIONS{ 2 };
			static constexpr uint32_t s_TotalSampleCount{ 9 };

		public:
			struct BufferDestination {
				uint64_t reservationOffset{ 0 };
				uint64_t offset{ 0 };
				uint64_t alignment{ 4 };
				VulkanBuffer resource;
				vk::PipelineStageFlagBits2 srcPipelineStages;
				vk::AccessFlagBits2 srcAccessFlags;
			};

			struct ImageDestination {
				uint64_t reservationOffset{ 0 };
				vk::Offset3D offset;
				vk::Extent3D extent;
				vk::ImageSubresourceLayers subresourceLayers;
				VulkanImage resource;
				vk::ImageLayout dstLayout;
				uint32_t dstQueueFamilyIndex{};
			};

			using GenericDestination = std::variant<BufferDestination, ImageDestination>;

			struct StagingReservation {
				Byte* data{ nullptr };
				uint64_t offset{ 0 };
				uint64_t size{ 0 };
				vma::VirtualAllocation allocation{};
			};

			enum class UploadBarrierOrder : uint32_t {
				eFirst,
				eMiddle,
				eLast,
				eOnly
			};

			struct Upload {
				StagingReservation reservation;
				uint64_t ticket{ 0 };
				std::array<GenericDestination, MAX_PACKED_DESTINATIONS> destinations;
				uint32_t dstCount{ 0 };
				UploadBarrierOrder order{ UploadBarrierOrder::eFirst };
			};
		private:
			struct TransferSlot {
				//uint64_t startOffset{ 0 };
				//uint64_t finishOffset{ 0 };
				uint64_t timelineValue{ 0 };
				uint64_t submitSize{ 0 };

				//a vector of uploads with everything a streaming thread needs to record it all in cmb
				std::vector<vma::VirtualAllocation> uploads;
				vk::CommandBuffer cmb;
			};

		public:
			static void Init(const bool allocateAtOnce);

			static void Shutdown();

			static VulkanStreamingLine2& Get();

			static std::expected<StagingReservation, ErrorCode> ReserveStaging(const uint64_t size, const uint32_t align = 4, const bool waiting = true);

			static void ReleaseStaging(const StagingReservation& reservation);

			static std::expected<uint64_t, ErrorCode> SubmitReserved(const StagingReservation& reservation, const std::span<BufferDestination>& destinations);

			static std::expected<uint64_t, ErrorCode> SubmitReserved(const StagingReservation& reservation, const ImageDestination& destination, const UploadBarrierOrder order);

			static bool CheckTicket(const uint64_t ticket);

			static uint64_t GetLastSeenTimeline();

			static vk::Semaphore GetTimelineSemaphore();

			~VulkanStreamingLine2();
		private:
			explicit VulkanStreamingLine2(const bool allocateAtOnce);

			static std::optional<ErrorCode> ValidateImageDst(const StagingReservation& reservation, const ImageDestination& destination);

			static std::optional<ErrorCode> ValidateBufferDst(const StagingReservation& reservation, const BufferDestination& destination);

			void Ensure();

			void Calibrate();

			void StTask();
			void RecordAndSubmit();
			void RetireSlot(uint32_t index);

			double ReadBackTimestamps(const uint32_t slotIndex);

			void AddRateSample(const double MBps);

			std::mutex m_VectorLock;
			std::vector<Upload> m_Writing;
			std::vector<Upload> m_CopySrc;
			std::deque<Upload> m_Pending;

			std::array<TransferSlot, MAX_TRANSFERS_IN_FLIGHT_2 + 1> m_Ring;
			vk::CommandPool m_Cmp;

			uint32_t m_NextSlotIndex{ 0 };

			uint64_t m_NextTicket{ 1 };

			//use timeline values as tickets
			// e.g. we set the signal timeline value that is = to the last ticket that is in the submit
			//also we wait on the timeline value anyway, so update the atomic right after the timeline wait in the frame tick and get rid of the driver call in reclaim
			std::atomic<uint64_t> m_LastSeenTimeline;

			std::atomic<uint64_t> m_BytesSubmitted;
			uint64_t m_BytesProcessed{ 0 };
			uint64_t m_BytesInFlight{ 0 };

			std::mutex m_AllocatorLock;
			uint64_t m_StagingSize{};
			vma::VirtualBlock m_StagingBlock;

			uint32_t m_TargetChunkDurationUs{ 300 };

			Byte* m_StagingMapping{ nullptr };
			VulkanBuffer m_StagingBuffer;

			std::jthread m_StreamingThread;
			std::mutex m_InitLock;
			std::atomic<bool> m_Ready;

			std::atomic<bool> m_Running;

			vk::Semaphore m_Timeline;

			vk::QueryPool m_QueryPool;
			uint64_t m_ValidMask{ 0 };
			double m_TimestampPeriod{ 0 };
			std::array<double, s_TotalSampleCount> m_RateSamples{};
			uint32_t m_SampleCount{ 0 };
			uint32_t m_NextSample{ 0 };
			double m_RateEstimate{ 0.0 }; //MB/s

			uint32_t m_FreeAtaTime{ 32 };

			FrameUseFlags m_HoldFlags;

			uint64_t m_CalibrationBytes{ 32 * 1024 * 1024 };

			static constexpr uint32_t s_MaxBlockSize{ 32 };

			static inline std::unique_ptr<VulkanStreamingLine2> s_Instance{ nullptr };
		};
	}
}
