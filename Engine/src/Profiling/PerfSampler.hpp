#pragma once

namespace Cori {
	namespace Profiling {
		class PerfSampler {
		public:
			static void Init();

			static void Shutdown();
		};
	}
}
