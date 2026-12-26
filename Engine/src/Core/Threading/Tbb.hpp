#pragma once
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_scheduler_observer.h>

//this is a very much temp way to just get 3 arenas with different priorities, and in no way a proper job system integration, i will do the proper one later

namespace Cori {
	namespace Threading {
		class TbbContext {
			class WorkerObserver final : public oneapi::tbb::task_scheduler_observer {
			public:
				WorkerObserver(oneapi::tbb::task_arena& arena, const std::string_view cpus) : task_scheduler_observer(arena), m_Cpus(cpus) {
					observe(true);
				}

				~WorkerObserver() override {
					observe(false);
				}

				void on_scheduler_entry(const bool isWorker) override;

			private:
				std::string m_Cpus;
			};

		public:

			static void Init();

			static void Shutdown();

			static oneapi::tbb::task_arena& GetHighPriorityArena() {
				return Get().m_HighPriorityArena;
			}

			static oneapi::tbb::task_arena& GetNormalPriorityArena() {
				return Get().m_NormalPriorityArena;
			}

			static oneapi::tbb::task_arena& GetLowPriorityArena() {
				return Get().m_LowPriorityArena;
			}

			~TbbContext();

		private:

			static TbbContext& Get();

			TbbContext(const int32_t highWorkers, const int32_t lowWorkers);

			oneapi::tbb::task_arena m_HighPriorityArena;
			oneapi::tbb::task_arena m_NormalPriorityArena;
			oneapi::tbb::task_arena m_LowPriorityArena;

			std::optional<WorkerObserver> m_HighPriorityObserver;
			std::optional<WorkerObserver> m_NormalPriorityObserver;
			std::optional<WorkerObserver> m_LowPriorityObserver;

			static std::unique_ptr<TbbContext> s_Instance;
		};
	}
}
