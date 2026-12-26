#pragma once

namespace Cori {
	namespace Threading {
		class CpuTopology {
		public:
			static void Init();

			static void Shutdown();

			[[nodiscard]] static uint32_t LlcDomainCount();

			[[nodiscard]] static uint32_t LlcDomainCpuCount(uint32_t domain);

			[[nodiscard]] static std::string LlcDomainCpuList(uint32_t domain);

			[[nodiscard]] static bool ShouldBind();

			[[nodiscard]] static uint32_t PreferredDomain();

			static bool BindCurrentThreadToDomain(uint32_t domain);

			static bool BindCurrentThreadOutsideDomain(const uint32_t domain);

			static bool BindCurrentThreadToCpuList(const char* cpus, const bool quiet = false);

			static bool SetCurrentThreadFifo(const std::string_view threadName, const uint32_t priority);

			[[nodiscard]] static uint32_t CurrentCpu();

			[[nodiscard]] static std::string DescribeTopology();
		};
	}
}
