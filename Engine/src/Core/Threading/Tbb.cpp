//for the leave policy, has to come before the first tbb header
#define TBB_PREVIEW_PARALLEL_PHASE 1
#include "Tbb.hpp"
#include <oneapi/tbb/global_control.h>

#include "CpuTopology.hpp"

namespace Cori {
	namespace Threading {
		std::unique_ptr<TbbContext> TbbContext::s_Instance{nullptr};

		void TbbContext::Init() {
			CORI_CORE_ASSERT(!s_Instance, "TbbContext is already initialized.");
			const char* lowWorkersEnv = std::getenv("CORI_LOW_WORKERS");
			const char* highWorkersEnv = std::getenv("CORI_TBB_NORMAL_WORKERS");
			const char* lowCpusEnv = std::getenv("CORI_TBB_LOW_CPUS");
			const char* highCpusEnv = std::getenv("CORI_TBB_NORMAL_CPUS");
			int32_t threadCount = std::max(1, static_cast<int32_t>(std::jthread::hardware_concurrency()));
			int32_t lowWorkers = lowWorkersEnv ? std::clamp(std::atoi(lowWorkersEnv), 1, threadCount) : std::clamp(threadCount / 2, 1, 8);
			int32_t highWorkers = highWorkersEnv ? std::clamp(std::atoi(highWorkersEnv), 1, threadCount) : std::max(1, threadCount / 8);

			std::string lowCpus = lowCpusEnv ? lowCpusEnv : "";
			std::string highCpus = highCpusEnv ? highCpusEnv : "";

			int32_t workers = lowWorkers + 2 * highWorkers;
			static auto _ = oneapi::tbb::global_control(oneapi::tbb::global_control::parameter::max_allowed_parallelism, workers + 1);
			//by default a worker without a task spins for up to 1 ms before it leaves its arena, and a spinning smt sibling slows a busy core down
			static auto leavePolicy = oneapi::tbb::global_control(oneapi::tbb::global_control::parameter::leave_policy, oneapi::tbb::task_arena::leave_policy::fast);
			//an enqueue wakes sleepers only for the arena's size minus the workers busy elsewhere, so high and normal ask for all of them
			s_Instance = std::unique_ptr<TbbContext>(new TbbContext(workers, lowWorkers));

			Get().m_HighPriorityObserver.emplace(Get().m_HighPriorityArena, highCpus);
			Get().m_NormalPriorityObserver.emplace(Get().m_NormalPriorityArena, highCpus);
			Get().m_LowPriorityObserver.emplace(Get().m_LowPriorityArena, lowCpus);

			std::string placement = CpuTopology::ShouldBind() ? "all outside the preferred domain" : "any";
			CORI_CORE_INFO_TAGGED({ Logger::Tags::Core::Self }, "TBB scheduler: {} workers, low arena {} on cpus {}, high and normal arenas {} each on cpus {}.", workers, lowWorkers, lowCpus.empty() ? placement : lowCpus, workers, highCpus.empty() ? placement : highCpus);
		}

		void TbbContext::Shutdown() {
			s_Instance.reset();
		}

		TbbContext::~TbbContext() {
			m_HighPriorityObserver.reset();
			m_NormalPriorityObserver.reset();
			m_LowPriorityObserver.reset();
			m_HighPriorityArena.terminate();
			m_NormalPriorityArena.terminate();
			m_LowPriorityArena.terminate();
		}

		TbbContext& TbbContext::Get() {
			CORI_CORE_ASSERT(s_Instance, "Calling TbbContext::Get but it was already destroyed or not yet created.");
			return *s_Instance;
		}

		TbbContext::TbbContext(const int32_t highWorkers, const int32_t lowWorkers) {
			m_HighPriorityArena.initialize(highWorkers, 0, oneapi::tbb::task_arena::priority::high);
			m_NormalPriorityArena.initialize(highWorkers, 0, oneapi::tbb::task_arena::priority::normal);
			m_LowPriorityArena.initialize(lowWorkers, 0, oneapi::tbb::task_arena::priority::low);
		}

		void TbbContext::WorkerObserver::on_scheduler_entry(const bool isWorker) {
			if (!isWorker) {
				return;
			}

			static std::atomic<uint32_t> next{ 0 };
			thread_local bool named{ false };
			thread_local std::string boundCpus;
			if (!named) {
				SetThreadName(std::format("TbbWorker-{}", next.fetch_add(1, std::memory_order_relaxed)));
				named = true;

				if (m_Cpus.empty() && CpuTopology::ShouldBind()) {
					CpuTopology::BindCurrentThreadOutsideDomain(CpuTopology::PreferredDomain());
				}
			}

			if (!m_Cpus.empty() && boundCpus != m_Cpus) {
				bool repin = !boundCpus.empty();
				CpuTopology::BindCurrentThreadToCpuList(m_Cpus.c_str(), repin);
				boundCpus = m_Cpus;
			}
		}
	}
}