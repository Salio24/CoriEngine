#pragma once

#ifdef CORI_ENABLE_PROFILING
#include <client/TracyProfiler.hpp>

namespace Cori {
	namespace Profiling {
		/**
		 * @brief Plot point at a given Tracy timestamp, for values that are only known after the fact (kernel events, sampled windows).
		 * @note Tracy appends plot points in arrival order, so the points of one plot have to be sent in time order.
		 */
		inline void PlotAt(const char* name, const int64_t time, const double value) {
			#ifdef TRACY_ON_DEMAND
			if (!tracy::GetProfiler().IsConnected()) {
				return;
			}
			#endif
			TracyLfqPrepare(tracy::QueueType::PlotDataDouble);
			tracy::MemWrite(&item->plotDataDouble.name, reinterpret_cast<uint64_t>(name));
			tracy::MemWrite(&item->plotDataDouble.time, time);
			tracy::MemWrite(&item->plotDataDouble.val, value);
			TracyLfqCommit;
		}

		/**
		 * @brief Coloured message at a given Tracy timestamp. Tracy sorts messages as they arrive, so any order is fine.
		 */
		inline void MessageAt(const int64_t time, const uint32_t color, const std::string_view text) {
			#ifdef TRACY_ON_DEMAND
			if (!tracy::GetProfiler().IsConnected()) {
				return;
			}
			#endif
			auto* copy = static_cast<char*>(tracy::tracy_malloc(text.size()));
			std::memcpy(copy, text.data(), text.size());
			const tracy::TaggedUserlandAddress taggedText{ reinterpret_cast<uint64_t>(copy), tracy::MakeMessageMetadata(tracy::MessageSourceType::User, tracy::MessageSeverity::Info) };

			TracyQueuePrepare(tracy::QueueType::MessageColor);
			tracy::MemWrite(&item->messageColorFat.time, time);
			tracy::MemWrite(&item->messageColorFat.textAndMetadata, taggedText);
			tracy::MemWrite(&item->messageColorFat.b, static_cast<uint8_t>(color & 0xFF));
			tracy::MemWrite(&item->messageColorFat.g, static_cast<uint8_t>((color >> 8) & 0xFF));
			tracy::MemWrite(&item->messageColorFat.r, static_cast<uint8_t>((color >> 16) & 0xFF));
			tracy::MemWrite(&item->messageColorFat.size, static_cast<uint16_t>(text.size()));
			TracyQueueCommit(messageColorFatThread);
		}
	}
}
#endif
