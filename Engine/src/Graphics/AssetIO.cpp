#include "AssetIO.hpp"
#include "Math/Alignment.hpp"
#include "RendererSettings.hpp"
#include "Vulkan/FrameScheduler.hpp"
#include "Core/IO.hpp"
#include "efsw/efsw.hpp"

#include <sys/mman.h>
#include <linux/io_uring.h>
#include <linux/futex.h>
#include <sys/syscall.h>

namespace Cori {
	namespace Graphics {
		DirectReadBuffer::~DirectReadBuffer() {
			Core::AlignedFree(m_Data);
		}

		void DirectReadBuffer::GrowTo(const uint64_t newCap) {
			if (m_Capacity < newCap) {
				Core::AlignedFree(m_Data);
				m_Data = static_cast<Byte*>(Core::AlignedAlloc(m_Align, newCap));

				m_Capacity = newCap;
				bool coop = g_GraphicsMemoryConfig.PauseForDRB;
				for (uint64_t offset = 0; offset < m_Capacity; offset += 256 * 1024) {
					if (coop) {
						FrameScheduler::WaitWhileFrameUsesAnyOf(FrameUseBits::eDramLink);
					}

					std::memset(m_Data + offset, 0, std::min(m_Capacity - offset, 256ul * 1024ul));
				}
			}
		}

		UringReader::UringReader() {
			io_uring_params params{};
			m_Fd = static_cast<int32_t>(syscall(__NR_io_uring_setup, s_Entries, &params));
			if (m_Fd < 0) {
				CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self }, "Failed to create an io_uring instance: {}. Assets will be read with pread on this thread.", std::strerror(errno));
				return;
			}

			m_SqRingSize = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
			m_CqRingSize = params.cq_off.cqes + params.cq_entries * sizeof(io_uring_cqe);
			bool single = params.features & IORING_FEAT_SINGLE_MMAP;
			if (single) {
				m_SqRingSize = m_CqRingSize = std::max(m_SqRingSize, m_CqRingSize);
			}

			m_SqRing = mmap(nullptr, m_SqRingSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_Fd, IORING_OFF_SQ_RING);
			m_CqRing = single ? m_SqRing : mmap(nullptr, m_CqRingSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_Fd, IORING_OFF_CQ_RING);
			m_SqesSize = params.sq_entries * sizeof(io_uring_sqe);
			m_Sqes = mmap(nullptr, m_SqesSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_Fd, IORING_OFF_SQES);
			if (m_SqRing == MAP_FAILED || m_CqRing == MAP_FAILED || m_Sqes == MAP_FAILED) {
				CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self }, "Failed to map the rings of an io_uring instance: {}. Assets will be read with pread on this thread.", std::strerror(errno));
				return;
			}

			auto* sq = static_cast<uint8_t*>(m_SqRing);
			auto* cq = static_cast<uint8_t*>(m_CqRing);
			m_SqHead = reinterpret_cast<uint32_t*>(sq + params.sq_off.head);
			m_SqTail = reinterpret_cast<uint32_t*>(sq + params.sq_off.tail);
			m_SqMask = *reinterpret_cast<uint32_t*>(sq + params.sq_off.ring_mask);
			m_SqArray = reinterpret_cast<uint32_t*>(sq + params.sq_off.array);
			m_CqHead = reinterpret_cast<uint32_t*>(cq + params.cq_off.head);
			m_CqTail = reinterpret_cast<uint32_t*>(cq + params.cq_off.tail);
			m_CqMask = *reinterpret_cast<uint32_t*>(cq + params.cq_off.ring_mask);
			m_Cqes = reinterpret_cast<void*>(cq + params.cq_off.cqes);
			m_Entries = params.sq_entries;
			std::array<Byte, sizeof(io_uring_probe) + IORING_OP_LAST * sizeof(io_uring_probe_op)> probeMemory{};
			auto* probe = reinterpret_cast<io_uring_probe*>(probeMemory.data());
			if (syscall(__NR_io_uring_register, m_Fd, IORING_REGISTER_PROBE, probe, static_cast<uint32_t>(IORING_OP_LAST)) == 0) {
				m_CanWaitForEpoch = probe->last_op >= IORING_OP_FUTEX_WAIT && (probe->ops[IORING_OP_FUTEX_WAIT].flags & IO_URING_OP_SUPPORTED);
			}
			m_Ok = true;
			m_Queued = 0;
		}

		UringReader::~UringReader() {
			if (m_Sqes && m_Sqes != MAP_FAILED) {
				munmap(m_Sqes, m_SqesSize);
			}

			if (m_CqRing && m_CqRing != MAP_FAILED && m_CqRing != m_SqRing) {
				munmap(m_CqRing, m_CqRingSize);
			}

			if (m_SqRing && m_SqRing != MAP_FAILED) {
				munmap(m_SqRing, m_SqRingSize);
			}

			if (m_Fd >= 0) {
				close(m_Fd);
			}
		}

		bool UringReader::QueueRead(const int32_t fd, Byte* dst, const uint32_t bytes, const uint64_t offset, const uint64_t userData) {
			uint32_t tail = *m_SqTail;
			if (tail - std::atomic_ref(*m_SqHead).load(std::memory_order_acquire) >= m_Entries) {
				return false;
			}

			uint32_t index = tail & m_SqMask;
			io_uring_sqe& sqe = static_cast<io_uring_sqe*>(m_Sqes)[index];
			std::memset(&sqe, 0, sizeof(sqe));
			sqe.opcode = IORING_OP_READ;
			sqe.fd = fd;
			sqe.addr = reinterpret_cast<uint64_t>(dst);
			sqe.len = bytes;
			sqe.off = offset;
			sqe.user_data = userData;
			m_SqArray[index] = index;
			std::atomic_ref(*m_SqTail).store(tail + 1, std::memory_order_release);
			m_Queued++;
			return true;
		}

		bool UringReader::Submit(const bool wait) {
			while (true) {
				auto result = syscall(__NR_io_uring_enter, m_Fd, m_Queued, wait ? 1u : 0u, wait ? IORING_ENTER_GETEVENTS : 0u, nullptr, 0);
				if (result >= 0) {
					m_Queued -= std::min<uint32_t>(m_Queued, static_cast<uint32_t>(result));
					return true;
				}

				if (errno != EINTR) {
					return false;
				}
			}
		}

		bool UringReader::Reap(uint64_t& userData, int32_t& result) {
			while (true) {
				uint32_t head = *m_CqHead;
				if (head == std::atomic_ref(*m_CqTail).load(std::memory_order_acquire)) {
					return false;
				}

				io_uring_cqe& cqe = static_cast<io_uring_cqe*>(m_Cqes)[head & m_CqMask];
				userData = cqe.user_data;
				result = cqe.res;
				std::atomic_ref(*m_CqHead).store(head + 1, std::memory_order_release);
				if (userData != s_EpochWaitTag) {
					return true;
				}

				m_EpochWaitInRing = false;
			}
		}

		bool UringReader::WaitForReadOrEpoch(std::atomic<uint32_t>& epoch, const uint32_t old) {
			if (!m_CanWaitForEpoch) {
				return false;
			}

			if (!m_EpochWaitInRing) {
				uint32_t tail = *m_SqTail;
				if (tail - std::atomic_ref(*m_SqHead).load(std::memory_order_acquire) >= m_Entries) {
					return false;
				}

				uint32_t index = tail & m_SqMask;
				io_uring_sqe& sqe = static_cast<io_uring_sqe*>(m_Sqes)[index];
				std::memset(&sqe, 0, sizeof(sqe));
				sqe.opcode = IORING_OP_FUTEX_WAIT;
				sqe.fd = FUTEX2_SIZE_U32 | FUTEX2_PRIVATE;
				sqe.addr = reinterpret_cast<uint64_t>(&epoch);
				sqe.addr2 = old;
				sqe.addr3 = FUTEX_BITSET_MATCH_ANY;
				sqe.user_data = s_EpochWaitTag;
				m_SqArray[index] = index;
				std::atomic_ref(*m_SqTail).store(tail + 1, std::memory_order_release);
				m_Queued++;
				m_EpochWaitInRing = true;
			}

			return Submit(true);
		}

		uint32_t UringReader::DropQueued() {
			uint32_t tail = *m_SqTail;
			uint32_t reads = 0;
			for (uint32_t i = tail - m_Queued; i != tail; i++) {
				if (static_cast<io_uring_sqe*>(m_Sqes)[i & m_SqMask].user_data == s_EpochWaitTag) {
					m_EpochWaitInRing = false;
				} else {
					reads++;
				}
			}

			std::atomic_ref(*m_SqTail).store(tail - m_Queued, std::memory_order_release);
			m_Queued = 0;
			return reads;
		}

		UringReader& UringReader::GetThreadLocalInst() {
			thread_local UringReader threadLocal;
			return threadLocal;
		}

		AssetReader::AssetReader(const int32_t fd, Byte* dst, const uint64_t payloadFileOffset, const uint64_t payloadSize, const uint32_t readAlign) : m_Fd(fd), m_Dst(dst), m_PayloadFileOffset(payloadFileOffset), m_PayloadSize(payloadSize), m_ReadSize(Math::AlignUp(payloadSize, readAlign)) {
			if (!g_GraphicsMemoryConfig.AssetReaderDisableRing && UringReader::GetThreadLocalInst().Ok()) {
				if (s_Limit.load(std::memory_order_acquire) == 0) {
					s_RequestSize.store(g_GraphicsMemoryConfig.IoUringRequestKiB * 1024, std::memory_order_relaxed);
					s_Limit.store(std::max(s_RequestSize.load(std::memory_order_relaxed), g_GraphicsMemoryConfig.IoUringMaxInFlightKiB * 1024), std::memory_order_release);
					if (s_RequestSize.load(std::memory_order_relaxed) > g_GraphicsMemoryConfig.IoUringMaxInFlightKiB * 1024) {
						CORI_CORE_WARN_TAGGED({ Logger::Tags::Graphics::Self }, "IoUringRequestKiB '{}' is higher than IoUringMaxInFlightKiB '{}', the in flight limit will be raised to the size of one request.", g_GraphicsMemoryConfig.IoUringRequestKiB, g_GraphicsMemoryConfig.IoUringMaxInFlightKiB);
					}
				}

				m_RingDepth = g_GraphicsMemoryConfig.IoUringDepth;
				m_Done.resize((m_ReadSize + s_RequestSize.load(std::memory_order_relaxed) - 1) / s_RequestSize.load(std::memory_order_relaxed), 0);
				m_RingOk = true;

				m_WaitMask = FrameUseBits::eNone;
				m_WaitMask |= g_GraphicsMemoryConfig.IoHoldMode == FrameUsagePresets::eDram ? FrameUseBits::eDramLink : FrameUseBits::eNone;

				if (FrameScheduler::IsUsed(m_WaitMask)) {
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Paused by the frame scheduler", Cori::ProfileColors::Process);
					FrameScheduler::WaitWhileFrameUsesAnyOf(m_WaitMask);
				}

				Pump();
			}
		}

		AssetReader::~AssetReader() {
			DrainAll();
		}

		void AssetReader::Refill() {
			if (!m_RingOk) {
				return;
			}

			Reap();
			if (m_RingOk && !FrameScheduler::IsUsed(m_WaitMask)) {
				Pump();
			}

			if (!m_RingOk) {
				DrainAll();
			}
		}

		bool AssetReader::HasReached(const uint64_t end) {
			return m_Contiguous >= end;
		}

		std::expected<void, ErrorCode> AssetReader::WaitFor(const uint64_t end) {
			if (end > m_PayloadSize) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "AssetReader was asked to read up to byte '{}' of a payload that is only '{}' bytes long, nothing will be read.", end, m_PayloadSize);
				return std::unexpected(ErrorCode::eOutOfBounds);
			}

			FrameUseFlags waitMask = FrameUseBits::eNone;
			waitMask |= g_GraphicsMemoryConfig.IoHoldMode == FrameUsagePresets::eDram ? FrameUseBits::eDramLink : FrameUseBits::eNone;

			if (m_RingOk) {
				CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Waiting for io_uring reads", Cori::ProfileColors::Load);
				while (m_Contiguous < end) {
					std::optional<uint64_t> lastInFlight;
					if (!FrameScheduler::IsUsed(m_WaitMask)) {
						lastInFlight = Pump();
						if (!m_RingOk) {
							break;
						}
					}

					Reap();
					if (!m_RingOk || m_Contiguous >= end) {
						break;
					}

					if (m_InFlight == 0) {
						if (FrameScheduler::IsUsed(m_WaitMask)) {
							CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Paused by the frame scheduler", Cori::ProfileColors::Process);
							FrameScheduler::WaitWhileFrameUsesAnyOf(m_WaitMask);
						}
						if (lastInFlight) {
							CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Waiting for the read budget", Cori::ProfileColors::Load);
							s_BytesInFlight.wait(lastInFlight.value(), std::memory_order_relaxed);
						}
						continue;
					}

					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture file read", Cori::ProfileColors::Load);
					if (!UringReader::GetThreadLocalInst().Submit(true)) {
						CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "Failed to wait for io_uring reads: {}. The payload will be read with pread instead.", std::strerror(errno));
						m_RingOk = false;
						break;
					}

					Reap();
				}

				if (m_RingOk) {
					return {};
				}

				DrainAll();
			}

			auto readStrip = g_GraphicsMemoryConfig.SyncIOReadStripKiB * 1024;

			CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Texture file read", Cori::ProfileColors::Load);
			while (m_Read < end) {
				if (FrameScheduler::IsUsed(waitMask)) {
					CORI_PROFILE_SCOPE_CP(Cori::ProfileParts::RenderingAssets, "Paused by the frame scheduler", Cori::ProfileColors::Process);
					FrameScheduler::WaitWhileFrameUsesAnyOf(waitMask);
				}

				auto toRead = std::min<uint32_t>(readStrip, m_ReadSize - m_Read);
				auto expected = std::min<uint64_t>(toRead, m_PayloadSize - m_Read);
				auto result = pread(m_Fd, m_Dst + m_Read, toRead, m_PayloadFileOffset + m_Read);
				if (result < 0) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "Failed to read '{}' bytes at file offset '{}': {}.", toRead, m_PayloadFileOffset + m_Read, std::strerror(errno));
					return std::unexpected(ErrorCode::eFileReadFailed);
				}

				if (result < expected) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "Read only '{}' of '{}' bytes at file offset '{}', the file might be truncated.", result, toRead, m_PayloadFileOffset + m_Read);
					return std::unexpected(ErrorCode::eFileReadFailed);
				}

				m_Read += toRead;
			}

			m_Contiguous = m_Read;

			return {};
		}

		void AssetReader::DrainAll() {
			if (m_InFlight == 0) {
				return;
			}

			auto& ring = UringReader::GetThreadLocalInst();
			uint32_t dropped = ring.DropQueued();
			if (dropped > 0) {
				uint64_t firstDropped = (m_Submitted + s_RequestSize.load(std::memory_order_relaxed) - 1) / s_RequestSize.load(std::memory_order_relaxed) - dropped;
				FreeReservedBytesInFlight(m_Submitted - firstDropped * s_RequestSize.load(std::memory_order_relaxed));
				m_InFlight -= dropped;
			}

			Reap();
			while (m_InFlight != 0) {
				ring.Submit(true);
				Reap();
			}
		}

		void AssetReader::WaitUsageEpochChanged(const uint32_t old) {
			bool canRefill = m_RingOk && m_InFlight != 0 && m_Submitted < m_ReadSize && !FrameScheduler::IsUsed(m_WaitMask);
			if (!canRefill || !UringReader::GetThreadLocalInst().WaitForReadOrEpoch(FrameScheduler::UsageEpochForRing(), old)) {
				FrameScheduler::WaitUsageEpochChanged(old);
				return;
			}

			Reap();
		}

		std::optional<uint64_t> AssetReader::TryReserveBytesInFlight(const uint64_t bytes) {
			bool success = false;
			auto running = s_BytesInFlight.load(std::memory_order_relaxed);
			auto limit = s_Limit.load(std::memory_order_relaxed);
			while (running + bytes <= limit) {
				if (s_BytesInFlight.compare_exchange_weak(running, running + bytes, std::memory_order_relaxed)) {
					success = true;
					break;
				}
			}
			
			if (!success) {
				return running;
			}

			return std::nullopt;
		}

		void AssetReader::FreeReservedBytesInFlight(const uint64_t bytes) {
			s_BytesInFlight.fetch_sub(bytes, std::memory_order_relaxed);
			s_BytesInFlight.notify_all();
		}

		std::optional<uint64_t> AssetReader::Pump() {
			bool queued = false;
			std::optional<uint64_t> opt = std::nullopt;
			while (m_InFlight < m_RingDepth && m_Submitted < m_ReadSize) {
				auto bytes = std::min<uint64_t>(s_RequestSize.load(std::memory_order_relaxed), m_ReadSize - m_Submitted);

				if (auto result = TryReserveBytesInFlight(bytes); result) {
					opt = result;
					break;
				}

				if (!UringReader::GetThreadLocalInst().QueueRead(m_Fd, m_Dst + m_Submitted, bytes, m_PayloadFileOffset + m_Submitted, m_Submitted / s_RequestSize.load(std::memory_order_relaxed))) {
					break;
				}

				m_Submitted += bytes;
				m_InFlight++;
				queued = true;
			}

			if (queued && !UringReader::GetThreadLocalInst().Submit(false)) {
				CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "Failed to submit reads to io_uring: {}. The payload will be read with pread instead.", std::strerror(errno));
				m_RingOk = false;
			}

			return opt;
		}

		void AssetReader::Reap() {
			uint64_t id = 0;
			int32_t result = 0;
			while (UringReader::GetThreadLocalInst().Reap(id, result)) {
				m_InFlight--;
				auto start = id * s_RequestSize.load(std::memory_order_relaxed);
				FreeReservedBytesInFlight(std::min<uint64_t>(s_RequestSize.load(std::memory_order_relaxed), m_ReadSize - start));
				auto expected = std::min<uint64_t>(s_RequestSize.load(std::memory_order_relaxed), m_PayloadSize - start);
				if (result < 0 || static_cast<uint64_t>(result) < expected) {
					CORI_CORE_ERROR_TAGGED({ Logger::Tags::Graphics::Self }, "An io_uring read at file offset '{}' returned '{}' ({}), at least '{}' bytes were expected. The payload will be read with pread instead.", m_PayloadFileOffset + start, result, result < 0 ? std::strerror(-result) : "short read", expected);
					m_RingOk = false;
				} else {
					m_Done[id] = 1;
				}
			}

			while (m_NextDone < m_Done.size() && m_Done[m_NextDone]) {
				m_Contiguous = std::min(m_PayloadSize, (m_NextDone + 1) * s_RequestSize.load(std::memory_order_relaxed));
				m_NextDone++;
			}
		}
	}
}
