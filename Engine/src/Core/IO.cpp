#include "IO.hpp"
#include <fcntl.h>

namespace Cori {
	namespace Core {
		void* AlignedAlloc(const uint64_t align, const uint64_t size) {
			return std::aligned_alloc(align, size);
		}

		void AlignedFree(void* ptr) {
			std::free(ptr);
		}

		int32_t OpenFileRDO(const std::filesystem::path& path, const bool direct) {
			return open(path.c_str(), O_RDONLY | O_CLOEXEC | (direct ? O_DIRECT : 0));
		}

		void FileClose(int32_t fd) {
			close(fd);
		}
	}
}