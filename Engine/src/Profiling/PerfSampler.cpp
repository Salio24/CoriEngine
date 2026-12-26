#include "PerfSampler.hpp"

#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
#include "GlobalFuncs.hpp"
#include "TracyTimedEmit.hpp"
#include "Core/Threading/CpuTopology.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include <cpuid.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Cori {
	namespace Profiling {
		#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
		namespace {
			constexpr auto SamplePeriod = std::chrono::microseconds(500);

			enum Counter : uint32_t {
				ePageWalks,
				eLlcLoads,
				eLlcLoadMisses,
				ePageFaults,
				eCounterCount
			};

			struct OpenCounter {
				int32_t m_Fd = -1;
				uint64_t m_Id = 0;
				uint64_t m_Last = 0;
			};

			struct GroupRead {
				uint64_t m_Count;
				uint64_t m_Enabled;
				uint64_t m_Running;
				struct {
					uint64_t m_Value;
					uint64_t m_Id;
				} m_Values[eCounterCount];
			};

			constexpr const char* PlotPageWalks = "Render thread: page walks";
			constexpr const char* PlotLlcLoads = "Render thread: LLC loads";
			constexpr const char* PlotLlcMisses = "Render thread: LLC load misses";
			constexpr const char* PlotLlcMissRate = "Render thread: LLC load miss rate";
			constexpr const char* PlotPageFaults = "Render thread: page faults";

			std::array<OpenCounter, eCounterCount> s_Counters;
			uint64_t s_LastEnabled = 0;
			uint64_t s_LastRunning = 0;
			int64_t s_WindowStart = 0;
			std::jthread s_SamplerThread;

			constexpr uint64_t HwCache(const uint64_t cache, const uint64_t op, const uint64_t result) {
				return cache << 0 | op << 8 | result << 16;
			}

			constexpr uint64_t AmdRaw(const uint64_t event, const uint64_t umask) {
				return event | umask << 8;
			}

			// the generic LLC events don't exist on AMD, the raw fallbacks were checked on Zen 2 and Zen 5
			bool IsAmdZen() {
				uint32_t eax = 0;
				uint32_t ebx = 0;
				uint32_t ecx = 0;
				uint32_t edx = 0;
				if (!__get_cpuid(0, &eax, &ebx, &ecx, &edx) || ebx != 0x68747541 || edx != 0x69746e65 || ecx != 0x444d4163) {
					return false;
				}

				__get_cpuid(1, &eax, &ebx, &ecx, &edx);
				const uint32_t baseFamily = eax >> 8 & 0xf;
				const uint32_t family = baseFamily == 0xf ? baseFamily + (eax >> 20 & 0xff) : baseFamily;
				return family >= 0x17;
			}

			int32_t OpenEvent(const uint32_t type, const uint64_t config, const int32_t group) {
				perf_event_attr pea{};
				pea.type = type;
				pea.size = sizeof(perf_event_attr);
				pea.config = config;
				pea.disabled = group == -1;
				pea.pinned = group == -1;
				pea.exclude_kernel = 1;
				pea.exclude_hv = 1;
				pea.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_ID | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
				return static_cast<int32_t>(syscall(__NR_perf_event_open, &pea, 0, -1, group, PERF_FLAG_FD_CLOEXEC));
			}

			void Sample() {
				const int64_t windowEnd = tracy::Profiler::GetTime();
				GroupRead data{};
				if (read(s_Counters[ePageWalks].m_Fd, &data, sizeof(data)) <= 0) {
					return;
				}

				const int64_t start = s_WindowStart;
				s_WindowStart = windowEnd;

				const uint64_t enabled = data.m_Enabled - s_LastEnabled;
				const uint64_t running = data.m_Running - s_LastRunning;
				s_LastEnabled = data.m_Enabled;
				s_LastRunning = data.m_Running;

				if (enabled > 0 && running == 0) {
					return;
				}
				const double scale = running > 0 ? static_cast<double>(enabled) / static_cast<double>(running) : 1.0;

				std::array<double, eCounterCount> delta{};
				for (uint64_t i = 0; i < data.m_Count && i < eCounterCount; i++) {
					for (uint32_t c = 0; c < eCounterCount; c++) {
						OpenCounter& counter = s_Counters[c];
						if (counter.m_Fd >= 0 && counter.m_Id == data.m_Values[i].m_Id) {
							delta[c] = static_cast<double>(data.m_Values[i].m_Value - counter.m_Last) * scale;
							counter.m_Last = data.m_Values[i].m_Value;
						}
					}
				}

				PlotAt(PlotPageWalks, start, delta[ePageWalks]);
				if (s_Counters[eLlcLoads].m_Fd >= 0) {
					PlotAt(PlotLlcLoads, start, delta[eLlcLoads]);
				}
				if (s_Counters[eLlcLoadMisses].m_Fd >= 0) {
					PlotAt(PlotLlcMisses, start, delta[eLlcLoadMisses]);
					if (s_Counters[eLlcLoads].m_Fd >= 0 && delta[eLlcLoads] > 0.0) {
						PlotAt(PlotLlcMissRate, start, delta[eLlcLoadMisses] / delta[eLlcLoads] * 100.0);
					}
				}
				if (s_Counters[ePageFaults].m_Fd >= 0) {
					PlotAt(PlotPageFaults, start, delta[ePageFaults]);
				}
			}

			void CloseCounters() {
				for (OpenCounter& counter : s_Counters) {
					if (counter.m_Fd >= 0) {
						close(counter.m_Fd);
					}
					counter = {};
				}
			}
		}
		#endif

		void PerfSampler::Init() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			if (s_SamplerThread.joinable()) {
				return;
			}

			// generic dTLB load misses: L2 DTLB misses, i.e. page walks, on Zen 2 and Zen 5 (the generic dTLB loads there are L1 DTLB misses)
			const int32_t leader = OpenEvent(PERF_TYPE_HW_CACHE, HwCache(PERF_COUNT_HW_CACHE_DTLB, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_MISS), -1);
			if (leader < 0) {
				CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "Perf counters unavailable: dTLB load misses failed to open ({}). Check /proc/sys/kernel/perf_event_paranoid.", std::strerror(errno));
				return;
			}
			s_Counters[ePageWalks].m_Fd = leader;

			const bool amdZen = IsAmdZen();
			s_Counters[eLlcLoads].m_Fd = OpenEvent(PERF_TYPE_HW_CACHE, HwCache(PERF_COUNT_HW_CACHE_LL, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_ACCESS), leader);
			if (s_Counters[eLlcLoads].m_Fd < 0 && amdZen) {
				// l2_cache_req_stat.ls_rd_blk_c: data requests that missed L2 and went to the L3
				s_Counters[eLlcLoads].m_Fd = OpenEvent(PERF_TYPE_RAW, AmdRaw(0x64, 0x08), leader);
			}

			s_Counters[eLlcLoadMisses].m_Fd = OpenEvent(PERF_TYPE_HW_CACHE, HwCache(PERF_COUNT_HW_CACHE_LL, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_MISS), leader);
			if (s_Counters[eLlcLoadMisses].m_Fd < 0 && amdZen) {
				// ls_refills_from_sys, local and remote DRAM: demand data-cache fills that came from DRAM
				s_Counters[eLlcLoadMisses].m_Fd = OpenEvent(PERF_TYPE_RAW, AmdRaw(0x43, 0x48), leader);
			}

			s_Counters[ePageFaults].m_Fd = OpenEvent(PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS, leader);

			for (OpenCounter& counter : s_Counters) {
				if (counter.m_Fd >= 0 && ioctl(counter.m_Fd, PERF_EVENT_IOC_ID, &counter.m_Id) != 0) {
					close(counter.m_Fd);
					counter = {};
				}
			}
			if (s_Counters[ePageWalks].m_Fd < 0) {
				CloseCounters();
				return;
			}


			CORI_PROFILER_PLOT_CONFIG(PlotPageWalks, ProfilePlotFormat::eNumber, true, false, 0);
			CORI_PROFILER_PLOT_CONFIG(PlotLlcLoads, ProfilePlotFormat::eNumber, true, false, 0);
			CORI_PROFILER_PLOT_CONFIG(PlotLlcMisses, ProfilePlotFormat::eNumber, true, false, 0);
			CORI_PROFILER_PLOT_CONFIG(PlotLlcMissRate, ProfilePlotFormat::ePercentage, true, false, 0);
			CORI_PROFILER_PLOT_CONFIG(PlotPageFaults, ProfilePlotFormat::eNumber, true, false, 0);

			ioctl(leader, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
			ioctl(leader, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
			s_WindowStart = tracy::Profiler::GetTime();

			CORI_CORE_INFO_TAGGED({ Logger::Tags::Profiler::Self }, "Perf counters on thread {}: page walks true, LLC loads {}, LLC load misses {}{}, page faults {}.", gettid(),
				s_Counters[eLlcLoads].m_Fd >= 0, s_Counters[eLlcLoadMisses].m_Fd >= 0, amdZen ? " (AMD: L2 misses and DRAM demand fills)" : "",
				s_Counters[ePageFaults].m_Fd >= 0);

			s_SamplerThread = std::jthread([](const std::stop_token& stopToken) {
				SetThreadName("Perf Counters");
				prctl(PR_SET_TIMERSLACK, 1);
				if (Threading::CpuTopology::ShouldBind() && Threading::CpuTopology::LlcDomainCount() > 1) {
					const uint32_t last = Threading::CpuTopology::LlcDomainCount() - 1;
					Threading::CpuTopology::BindCurrentThreadToDomain(Threading::CpuTopology::PreferredDomain() == last ? 0 : last);
				}

				auto next = std::chrono::steady_clock::now();
				while (!stopToken.stop_requested()) {
					next += SamplePeriod;
					std::this_thread::sleep_until(next);
					Sample();
				}
			});
			#endif
		}

		void PerfSampler::Shutdown() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			if (s_SamplerThread.joinable()) {
				s_SamplerThread.request_stop();
				s_SamplerThread.join();
			}

			if (s_Counters[ePageWalks].m_Fd >= 0) {
				ioctl(s_Counters[ePageWalks].m_Fd, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
			}
			CloseCounters();
			s_LastEnabled = 0;
			s_LastRunning = 0;
			#endif
		}
	}
}
