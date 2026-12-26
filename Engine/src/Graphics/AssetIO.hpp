#pragma once
#include "Vulkan/FrameScheduler.hpp"

namespace Cori {
	namespace Graphics {
		class DirectReadBuffer {
		public:
			Byte* m_Data{ nullptr };
			uint64_t m_Capacity{ 0 };
			uint64_t m_Align{ 4 };

			explicit DirectReadBuffer(const uint32_t align) : m_Align(align) {}
			DirectReadBuffer(const DirectReadBuffer&) = delete;
			DirectReadBuffer(const DirectReadBuffer&&) = delete;
			DirectReadBuffer& operator=(const DirectReadBuffer&) = delete;
			DirectReadBuffer& operator=(const DirectReadBuffer&&) = delete;

			~DirectReadBuffer();

			void GrowTo(const uint64_t newCap);
		};

		//small wrapper over io_uring and IoRing
		class UringReader {
		public:
			UringReader();

			UringReader(const UringReader&) = delete;
			UringReader& operator=(const UringReader&) = delete;

			~UringReader();

			[[nodiscard]] bool Ok() const {
				return m_Ok;
			}

			// queues a read for the next Submit, false when the submission ring is full
			[[nodiscard]] bool QueueRead(const int32_t fd, Byte* dst, const uint32_t bytes, const uint64_t offset, const uint64_t userData);

			// hands the queued reads to the kernel; with wait, also blocks until at least one completion is there
			bool Submit(const bool wait);

			// takes one completion if there is one
			[[nodiscard]] bool Reap(uint64_t& userData, int32_t& result);

			// blocks until a read has completed or epoch is no longer old, false when the kernel can't do that, then nothing was waited for
			// epoch has to stay 32 bit, the kernel can't wait on anything else
			[[nodiscard]] bool WaitForReadOrEpoch(std::atomic<uint32_t>& epoch, const uint32_t old);

			[[nodiscard]] static UringReader& GetThreadLocalInst();

			[[nodiscard]] uint32_t DropQueued();

		private:

			static constexpr uint32_t s_Entries{ 16 };
			static constexpr uint64_t s_EpochWaitTag{ UINT64_MAX };

			int32_t m_Fd{ -1 };
			bool m_Ok{ false };
			void* m_SqRing{ nullptr };
			void* m_CqRing{ nullptr };
			void* m_Sqes{ nullptr }; //io_uring_sqe
			uint64_t m_SqRingSize{ 0 };
			uint64_t m_CqRingSize{ 0 };
			uint64_t m_SqesSize{ 0 };
			uint32_t* m_SqHead{ nullptr };
			uint32_t* m_SqTail{ nullptr };
			uint32_t* m_SqArray{ nullptr };
			uint32_t* m_CqHead{ nullptr };
			uint32_t* m_CqTail{ nullptr };
			void* m_Cqes{ nullptr }; //io_uring_cqe
			uint32_t m_SqMask{ 0 };
			uint32_t m_CqMask{ 0 };
			uint32_t m_Entries{ 0 };
			uint32_t m_Queued{ 0 };
			bool m_CanWaitForEpoch{ false };
			//an epoch wait stays in the ring when a read ends the wait first
			bool m_EpochWaitInRing{ false };
		};

		class AssetReader {
		public:
			AssetReader(const int32_t fd, Byte* dst, const uint64_t payloadFileOffset, const uint64_t payloadSize, const uint32_t readAlign = 4096);
			~AssetReader();
			void Refill();

			[[nodiscard]] bool HasReached(uint64_t end);

			[[nodiscard]] std::expected<void, ErrorCode> WaitFor(const uint64_t end);

			void DrainAll();

			//for a worker that is held: comes back when the usage epoch is no longer old, or earlier when a read has landed and Refill can queue the next one
			void WaitUsageEpochChanged(const uint32_t old);

		private:
			std::optional<uint64_t> Pump();

			void Reap();

			[[nodiscard]] static std::optional<uint64_t> TryReserveBytesInFlight(const uint64_t bytes);

			static void FreeReservedBytesInFlight(const uint64_t bytes);

			static inline std::atomic<uint64_t> s_BytesInFlight;
			static inline std::atomic<uint64_t> s_Limit;
			static inline std::atomic<uint32_t> s_RequestSize;

			int32_t m_Fd;
			Byte* m_Dst;
			uint64_t m_PayloadFileOffset;
			uint64_t m_PayloadSize;
			uint64_t m_ReadSize;

			//for pread
			uint64_t m_Read{ 0 };

			//for ring
			bool m_RingOk{ false };
			uint32_t m_RingDepth;
			std::vector<uint8_t> m_Done;
			uint64_t m_Submitted{ 0 };
			uint64_t m_Contiguous{ 0 };
			uint64_t m_NextDone{ 0 };
			uint32_t m_InFlight{ 0 };
			FrameUseFlags m_WaitMask{};
		};
	}
}
