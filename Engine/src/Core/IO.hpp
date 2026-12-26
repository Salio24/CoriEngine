#pragma once

namespace Cori {
	namespace Core {
		[[nodiscard]] void* AlignedAlloc(const uint64_t align, const uint64_t size);

		void AlignedFree(void* ptr);

		[[nodiscard]] int32_t OpenFileRDO(const std::filesystem::path& path, const bool direct = true);

		void FileClose(int32_t fd);
	}
}