#pragma once

namespace Cori {
	namespace Profiling {
		class GPUMetricsSampler {
		public:
			static void Init();

			static void Shutdown();
		};
	}
}
