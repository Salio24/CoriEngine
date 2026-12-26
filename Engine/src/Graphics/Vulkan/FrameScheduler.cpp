#include "FrameScheduler.hpp"
#include <linux/futex.h>
#include <sys/syscall.h>

namespace Cori {
	namespace Graphics {
		void FrameScheduler::AfterFenceWait() {
			auto now = std::chrono::steady_clock::now();
			if (s_LastFrameStart) {
				auto frameTime = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_LastFrameStart.value()).count()) / 1'000'000.0;
				s_Frames.push_back({ now, frameTime });

				while (static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(now - s_Frames.front().first).count()) > s_AccumSecs) {
					s_Frames.pop_front();
				}

				s_Scratch.clear();
				for (auto& ms : s_Frames | std::views::values) {
					s_Scratch.push_back(ms);
				}

				auto rank = s_Scratch.size() / 10;
				std::ranges::nth_element(s_Scratch, s_Scratch.begin() + rank);

				m_FrameP10Ms.store(s_Scratch[rank], std::memory_order_relaxed);
			}

			s_LastFrameStart = now;
		}

		void FrameScheduler::BeginFrameWriteWindow() {
			CORI_CORE_ASSERT(!s_WriteWindowStart.has_value(), "FrameScheduler::EndFrameWriteWindow wasn't called between 2 calls to BeginFrameWriteWindow.");
			s_WriteWindowStart = std::chrono::steady_clock::now();
		}

		void FrameScheduler::EndFrameWriteWindow() {
			CORI_CORE_ASSERT(s_WriteWindowStart.has_value(), "FrameScheduler::BeginFrameWriteWindow wasn't called before EndFrameWriteWindow.");

			auto now = std::chrono::steady_clock::now();
			auto windowTime = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_WriteWindowStart.value()).count()) / 1'000'000.0;
			s_Frames.push_back({ now, windowTime });

			while (static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(now - s_Frames.front().first).count()) > s_AccumSecs) {
				s_Frames.pop_front();
			}

			s_Scratch.clear();
			for (auto& ms : s_Frames | std::views::values) {
				s_Scratch.push_back(ms);
			}

			auto rank = s_Scratch.size() / 10;
			std::ranges::nth_element(s_Scratch, s_Scratch.begin() + rank);

			m_WriteWindowP10Ms.store(s_Scratch[rank], std::memory_order_relaxed);

			s_WriteWindowStart.reset();
		}

		uint32_t FrameScheduler::SetFrameUsage(const FrameUseFlags usage) {
			std::unique_lock lk(s_UsageLock);
			uint32_t ticket = std::countr_one(s_TakenUsages);
			CORI_CORE_ASSERT(ticket < s_MaxUsages, "All '{}' frame usages are taken, a ticket was not given back to FrameScheduler::LiftFrameUsage.", s_MaxUsages);
			s_TakenUsages |= 1u << ticket;
			s_Usages[ticket] = usage;
			PublishUsage();
			return ticket;
		}

		void FrameScheduler::LiftFrameUsage(const uint32_t ticket) {
			std::unique_lock lk(s_UsageLock);
			CORI_CORE_ASSERT(ticket < s_MaxUsages && (s_TakenUsages & (1u << ticket)) != 0, "Frame usage ticket '{}' is not taken.", ticket);
			s_TakenUsages &= ~(1u << ticket);
			s_Usages[ticket] = FrameUseBits::eNone;
			PublishUsage();
		}

		void FrameScheduler::PublishUsage() {
			FrameUseFlags inUse = FrameUseBits::eNone;
			for (auto& usage : s_Usages) {
				inUse |= usage;
			}

			auto old = s_InUse.exchange(inUse, std::memory_order_relaxed);
			if (old & ~inUse) {
				s_UsageEpoch.fetch_add(1, std::memory_order_release);
				//notify_all skips the syscall when only an io_uring waits, this wakes both
				syscall(__NR_futex, &s_UsageEpoch, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
				s_HostCopySlotEpoch.fetch_add(1, std::memory_order_release);
				s_HostCopySlotEpoch.notify_all();
			}
		}

		uint32_t FrameScheduler::UsageEpoch() {
			return s_UsageEpoch.load(std::memory_order_acquire);
		}

		void FrameScheduler::WaitUsageEpochChanged(const uint32_t old) {
			s_UsageEpoch.wait(old, std::memory_order_relaxed);
		}

		std::atomic<uint32_t>& FrameScheduler::UsageEpochForRing() {
			return s_UsageEpoch;
		}

		uint32_t FrameScheduler::HostCopySlotEpoch() {
			return s_HostCopySlotEpoch.load(std::memory_order_acquire);
		}

		void FrameScheduler::WaitHostCopySlotEpochChanged(const uint32_t old) {
			s_HostCopySlotEpoch.wait(old, std::memory_order_relaxed);
		}

		void FrameScheduler::BumpHostCopySlotEpoch() {
			s_HostCopySlotEpoch.fetch_add(1, std::memory_order_release);
			s_HostCopySlotEpoch.notify_one();
		}

		void FrameScheduler::WaitWhileFrameUsesAnyOf(const FrameUseFlags usage) {
			auto epoch = UsageEpoch();
			while (IsUsed(usage)) {
				WaitUsageEpochChanged(epoch);
				epoch = UsageEpoch();
			}
		}

		void FrameScheduler::WaitWhileFrameUsesAllOf(const FrameUseFlags usage) {
			if (!usage) {
				return;
			}
			auto epoch = UsageEpoch();
			while ((s_InUse.load(std::memory_order_relaxed) & usage) == usage) {
				WaitUsageEpochChanged(epoch);
				epoch = UsageEpoch();
			}
		}

		bool FrameScheduler::IsUsed(const FrameUseFlags usage) {
			return static_cast<bool>(s_InUse.load(std::memory_order_relaxed) & usage);
		}
	}
}
