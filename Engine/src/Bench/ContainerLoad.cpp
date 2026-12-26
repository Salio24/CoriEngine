#include "ContainerLoad.hpp"

namespace Cori {
	namespace Bench {
		void ContainerLoad::Write(const Graphics::ContainerLoadSettings& settings) {
			if (!s_Containers) {
				s_Containers.emplace();
			}

			uint32_t requestedBytes = settings.ElementBytes;
			uint32_t targetBytes = 0;
			if (requestedBytes == 16 || requestedBytes == 64 || requestedBytes == 112 || requestedBytes == 256) {
				targetBytes = requestedBytes;
			}

			uint32_t containerCount = targetBytes != 0 ? 1 : 4;
			uint64_t bytesPerContainer = settings.KiB * 1024 / containerCount;
			uint64_t spanBytesPerContainer = settings.SpanMiB * 1024 * 1024 / containerCount;
			uint32_t bucket = 100 / settings.Density;

			if (settings != s_LoggedSettings) {
				s_LoggedSettings = settings;
				CORI_CORE_INFO_TAGGED({ Logger::Tags::Graphics::Self, Logger::Tags::Graphics::Vulkan::Self, Logger::Tags::Graphics::Vulkan::Renderer }, "Container load on, load.KiB {} at load.Density {} % over containers of {} B elements, load.SpanMiB {}, load.Shuffle {}.", settings.KiB, settings.Density, targetBytes != 0 ? std::to_string(targetBytes) : std::string("16, 64, 112 and 256"), settings.SpanMiB, settings.Shuffle);
			}

			auto slotOf = [&](const uint32_t i, const uint32_t salt, const uint64_t base) {
				uint64_t bucketStart = base + static_cast<uint64_t>(i) * bucket;
				uint32_t slotInBucket = (((i * s_SlotHashPrime) ^ salt) >> 8) % bucket;
				return bucketStart + slotInBucket;
			};

			CORI_PROFILE_SCOPE("Container load writes");
			uint32_t frame = s_Frame++;
			uint32_t salt = frame * s_GoldenRatioPrime;
			template for (auto& container : *s_Containers) {
				uint64_t elementBytes = sizeof(*container.Data());
				uint32_t changed = static_cast<uint32_t>(bytesPerContainer / elementBytes);
				uint64_t changeSpan = static_cast<uint64_t>(changed) * bucket;
				uint64_t capacity = std::max(spanBytesPerContainer / elementBytes, changeSpan);
				if (targetBytes == 0 || targetBytes == elementBytes) {
					uint64_t held = container.Capacity();
					if (held < capacity) {
						container.ReallocateNonReporting(capacity);
						std::memset(container.Data() + held, 0, (capacity - held) * elementBytes);
					}

					uint64_t base = frame % (capacity / changeSpan) * changeSpan;
					for (uint32_t i = 0; i < changed; i++) {
						uint32_t at = settings.Shuffle ? static_cast<uint32_t>(static_cast<uint64_t>(i) * s_GoldenRatioPrime % changed) : i;
						container[slotOf(at, salt, base)].words.fill(salt + i);
					}
				}
			}
		}

		void ContainerLoad::Shutdown() {
			s_Containers.reset();
		}
	}
}
