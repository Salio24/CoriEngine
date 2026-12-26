#include "GPUSchedulerTrace.hpp"

#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
#include "GPUProfiler.hpp"
#include "TracyTimedEmit.hpp"

#include <linux/perf_event.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#endif

namespace Cori {
	namespace Profiling {
		#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
		namespace {
			constexpr std::string_view TraceFsEventsDir = "/sys/kernel/tracing/events/";

			constexpr size_t PerfBufferPages = 64;
			constexpr int PollTimeoutMs = 10;
			constexpr int64_t MaintenancePeriodNs = 100'000'000;
			constexpr int64_t StaleJobNs = 5'000'000'000;
			constexpr int64_t StaleEntityNs = 60'000'000'000;
			constexpr int64_t SubmitterCacheLifetimeNs = 5'000'000'000;

			// Plot windows are closed this far behind "now", so events still waiting in a per-CPU buffer land in the right one.
			constexpr int64_t PlotSettleNs = 50'000'000;
			constexpr int64_t PlotWindowNs = 10'000'000;
			constexpr int64_t DependencyMessageNs = 50'000;
			constexpr int64_t ChainReleaseWindowNs = 100'000;
			constexpr int64_t ChainSignalLifetimeNs = 1'000'000'000;
			constexpr size_t RecentDoneCapacity = 256;
			// Only fence containers are interesting among signaled fences; filtering in the kernel keeps the hardware fence flood out of the buffers.
			constexpr const char* FenceSignaledFilter = R"(driver == "dma_fence_chain" || driver == "dma_fence_array")";
			constexpr uint64_t BufferMoveMessageBytes = 1ull << 20;
			constexpr const char* BufferMovePlot = "GPU buffer moves per 10 ms";

			// Each job's four queue items go out back to back, so both query slots are free again before the next job.
			constexpr uint16_t BeginQuery = 0;
			constexpr uint16_t EndQuery = 1;

			// AMDGPU_KERNEL_JOB_ID_* from amdgpu_job.h, counting down from UINT64_MAX.
			constexpr std::array<std::string_view, 18> AmdgpuKernelJobNames = {
				"VM update", "VM update (PDEs)", "VM update (range)", "VM PT clear", "TTM map buffer", "TTM access memory",
				"TTM copy buffer", "clear on release", "move blit", "TTM clear buffer", "cleaner shader", "TLB flush",
				"KFD GART map", "VCN ring test", "GFX ring test", "SDMA ring test", "VPE ring test", "run shader"
			};

			// TTM mem_type; amdgpu's private pools (GDS, GWS, OA, doorbells...) start at TTM_PL_PRIV.
			constexpr std::array<std::string_view, 4> PlacementNames = { "system", "GTT", "VRAM", "special" };

			enum class Tracepoint : uint8_t {
				Queue,
				Run,
				Done,
				Unschedulable,
				VmFlush,
				PipeSync,
				BufferMove,
				FenceSignaled,
				Count
			};

			struct TracepointInfo {
				std::string_view m_Path;
				bool m_Required;
			};

			constexpr std::array<TracepointInfo, static_cast<size_t>(Tracepoint::Count)> Tracepoints = {{
				{ "gpu_scheduler/drm_sched_job_queue", true },
				{ "gpu_scheduler/drm_sched_job_run", true },
				{ "gpu_scheduler/drm_sched_job_done", true },
				{ "gpu_scheduler/drm_sched_job_unschedulable", false },
				{ "amdgpu/amdgpu_vm_flush", false },
				{ "amdgpu/amdgpu_ib_pipe_sync", false },
				{ "amdgpu/amdgpu_bo_move", false },
				{ "dma_fence/dma_fence_signaled", false }
			}};

			enum JobFlags : uint8_t {
				JobVmFlush = 1 << 0,
				JobPipeSync = 1 << 1
			};

			struct FenceKey {
				uint64_t m_Context;
				uint64_t m_Seqno;

				bool operator==(const FenceKey&) const = default;
			};

			struct FenceKeyHash {
				size_t operator()(const FenceKey& key) const noexcept {
					return std::hash<uint64_t>{}(key.m_Context * 0x9E3779B97F4A7C15ull ^ key.m_Seqno);
				}
			};

			struct StringHash {
				using is_transparent = void;

				size_t operator()(const std::string_view value) const noexcept {
					return std::hash<std::string_view>{}(value);
				}
			};

			struct TracepointField {
				uint32_t m_Offset;
				uint32_t m_Size;
			};

			struct JobLayout {
				TracepointField m_Name;
				TracepointField m_Device;
				TracepointField m_FenceContext;
				TracepointField m_FenceSeqno;
				TracepointField m_ClientId;
			};

			struct FenceLayout {
				TracepointField m_FenceContext;
				TracepointField m_FenceSeqno;
			};

			struct DependencyLayout {
				TracepointField m_FenceContext;
				TracepointField m_FenceSeqno;
				TracepointField m_Context;
				TracepointField m_Seqno;
			};

			struct RingEventLayout {
				TracepointField m_Ring;
			};

			struct FenceSignaledLayout {
				TracepointField m_Driver;
				TracepointField m_Context;
				TracepointField m_Seqno;
			};

			struct BufferMoveLayout {
				TracepointField m_Size;
				TracepointField m_NewPlacement;
				TracepointField m_OldPlacement;
			};

			struct PerfBuffer {
				int m_Fd;
				perf_event_mmap_page* m_Meta;
				const uint8_t* m_Data;
				uint64_t m_Size;
			};

			struct RingState {
				std::string m_Name;
				std::string m_LaneName;
				bool m_Amdgpu = false;
				bool m_ContextCreated = false;
				uint8_t m_Context = 0;
				int64_t m_LastDone = 0;
				int64_t m_LastCalibration = 0;
				std::deque<FenceKey> m_InFlight;
				std::optional<FenceKey> m_LastRun;
			};

			struct Job {
				int64_t m_QueueTime = -1;
				int64_t m_RunTime = -1;
				int64_t m_DoneTime = -1;
				int64_t m_BlockedTime = -1;
				FenceKey m_BlockedOn{};
				uint32_t m_Tid = 0;
				uint64_t m_ClientId = 0;
				RingState* m_Ring = nullptr;
				uint8_t m_Flags = 0;
			};

			// One drm_sched entity per (client, ring, priority); its fence context names every job it submits.
			struct Entity {
				RingState* m_Ring;
				uint32_t m_Tid;
				int64_t m_LastSeen;
			};

			struct Submitter {
				std::string m_Name;
				std::string m_Process;
				uint32_t m_Tgid = 0;
				bool m_Own = false;

				// Our threads by name, other processes by process name.
				[[nodiscard]] const std::string& DisplayName() const {
					return m_Own ? m_Name : m_Process;
				}
			};

			struct RecentDone {
				int64_t m_Time;
				uint64_t m_Context;
				uint32_t m_Tid;
				uint32_t m_Cpu;
				RingState* m_Ring;
			};

			struct ChainSignal {
				int64_t m_Time;
				uint32_t m_Cpu;
			};

			struct SchedRecord {
				int64_t m_Time;
				uint32_t m_Tid;
				Tracepoint m_Event;
				FenceKey m_Fence;
				FenceKey m_Dependency;
				uint64_t m_ClientId;
				uint64_t m_Size;
				uint32_t m_NewPlacement;
				uint32_t m_OldPlacement;
				uint32_t m_Cpu;
				RingState* m_Ring;
			};

			struct InternedSource {
				std::string m_Name;
				std::string m_Process;
				tracy::SourceLocationData m_Data;
			};

			std::string ReadSmallFile(const std::string& path) {
				std::ifstream file(path);
				std::stringstream content;
				content << file.rdbuf();
				return content.str();
			}

			std::string ReadComm(const std::string& path) {
				std::string comm = ReadSmallFile(path);
				while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\0')) {
					comm.pop_back();
				}
				return comm;
			}

			uint32_t ReadTgid(const uint32_t tid) {
				const std::string status = ReadSmallFile(std::format("/proc/{}/status", tid));
				const size_t position = status.find("Tgid:");
				if (position == std::string::npos) {
					return 0;
				}
				return static_cast<uint32_t>(std::strtoul(status.c_str() + position + 5, nullptr, 10));
			}

			std::string_view PlacementName(const uint32_t placement) {
				return PlacementNames[std::min<size_t>(placement, PlacementNames.size() - 1)];
			}

			// Source locations are read by pointer whenever the server first asks, which can be after Shutdown, so they are never freed.
			const tracy::SourceLocationData* InternSource(std::string name, std::string process, const uint32_t tgid, const uint32_t color) {
				static auto* sources = new std::deque<InternedSource>();
				static auto* lookup = new std::unordered_map<std::string, const tracy::SourceLocationData*, StringHash, std::equal_to<>>();

				std::string key = std::format("{}\n{}\n{}\n{}", name, process, tgid, color);
				if (const auto it = lookup->find(key); it != lookup->end()) {
					return it->second;
				}

				InternedSource& source = sources->emplace_back(std::move(name), std::move(process), tracy::SourceLocationData{});
				source.m_Data = { source.m_Name.c_str(), source.m_Process.c_str(), "gpu_scheduler", tgid, color };
				lookup->emplace(std::move(key), &source.m_Data);
				return &source.m_Data;
			}

			std::optional<TracepointField> FindField(const std::string_view format, const std::string_view name) {
				for (const auto lineRange : std::views::split(format, '\n')) {
					const std::string_view line(lineRange.begin(), lineRange.end());
					const size_t fieldBegin = line.find("field:");
					const size_t fieldEnd = line.find(';', fieldBegin);
					if (fieldBegin == std::string_view::npos || fieldEnd == std::string_view::npos) {
						continue;
					}

					std::string_view declaration = line.substr(fieldBegin + 6, fieldEnd - fieldBegin - 6);
					declaration = declaration.substr(declaration.find_last_of(' ') + 1);
					declaration = declaration.substr(0, declaration.find('['));
					if (declaration != name) {
						continue;
					}

					const size_t offset = line.find("offset:");
					const size_t size = line.find("size:");
					if (offset == std::string_view::npos || size == std::string_view::npos) {
						return std::nullopt;
					}
					return TracepointField{
						.m_Offset = static_cast<uint32_t>(std::strtoul(line.data() + offset + 7, nullptr, 10)),
						.m_Size = static_cast<uint32_t>(std::strtoul(line.data() + size + 5, nullptr, 10))
					};
				}
				return std::nullopt;
			}

			bool FindFields(const std::string_view format, const std::initializer_list<std::pair<std::string_view, TracepointField*>> fields) {
				for (const auto& [name, field] : fields) {
					const auto found = FindField(format, name);
					if (!found) {
						return false;
					}
					*field = *found;
				}
				return true;
			}

			template<typename T>
			bool LoadField(const std::span<const uint8_t> raw, const TracepointField field, T& value) {
				if (field.m_Size != sizeof(T) || field.m_Offset + sizeof(T) > raw.size()) {
					return false;
				}
				std::memcpy(&value, raw.data() + field.m_Offset, sizeof(T));
				return true;
			}

			// __data_loc: low 16 bits are the offset into the record, high 16 bits the length including the terminator.
			std::string_view LoadString(const std::span<const uint8_t> raw, const TracepointField field) {
				uint32_t location = 0;
				if (!LoadField(raw, field, location)) {
					return {};
				}
				const uint32_t offset = location & 0xFFFF;
				const uint32_t length = location >> 16;
				if (offset + length > raw.size()) {
					return {};
				}
				const auto* text = reinterpret_cast<const char*>(raw.data() + offset);
				return { text, strnlen(text, length) };
			}

			class SchedulerTracer {
			public:
				SchedulerTracer() = default;
				SchedulerTracer(const SchedulerTracer&) = delete;
				SchedulerTracer& operator=(const SchedulerTracer&) = delete;

				~SchedulerTracer() {
					for (const PerfBuffer& buffer : m_Buffers) {
						munmap(buffer.m_Meta, buffer.m_Size + static_cast<size_t>(sysconf(_SC_PAGESIZE)));
					}
					for (const int fd : m_EventFds) {
						close(fd);
					}
				}

				bool Open() {
					std::string unavailable;
					for (size_t i = 0; i < Tracepoints.size(); i++) {
						const std::string directory = std::format("{}{}", TraceFsEventsDir, Tracepoints[i].m_Path);
						const std::string id = ReadSmallFile(directory + "/id");
						const std::string format = ReadSmallFile(directory + "/format");
						if (id.empty() || format.empty()) {
							if (Tracepoints[i].m_Required) {
								CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "Cannot read '{}'. Tracy GPU ring lanes are disabled, they need o+r on {}gpu_scheduler.", directory, TraceFsEventsDir);
								return false;
							}
							unavailable += std::format("{}{}", unavailable.empty() ? "" : ", ", Tracepoints[i].m_Path);
							continue;
						}

						if (!ParseLayout(static_cast<Tracepoint>(i), format)) {
							if (Tracepoints[i].m_Required) {
								CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "Unexpected layout of '{}' (needs the kernel 6.17+ drm_sched_job_* events). Tracy GPU ring lanes are disabled.", Tracepoints[i].m_Path);
								return false;
							}
							unavailable += std::format("{}{}", unavailable.empty() ? "" : ", ", Tracepoints[i].m_Path);
							continue;
						}
						m_Ids[i] = static_cast<uint32_t>(std::strtoul(id.c_str(), nullptr, 10));
					}

					if (!unavailable.empty()) {
						CORI_CORE_INFO_TAGGED({ Logger::Tags::Profiler::Self }, "GPU scheduler trace runs without {} (not readable, needs o+r on its {} directory).", unavailable, TraceFsEventsDir);
					}

					// Same clock choice as Tracy's own system tracing, so the timestamps land in its time domain.
					m_UseMonotonicRaw = !tracy::HardwareSupportsInvariantTSC();
					#if !defined TRACY_HW_TIMER || !defined TRACY_HAS_RDTSC
					m_UseMonotonicRaw = true;
					#endif

					const long cpuCount = sysconf(_SC_NPROCESSORS_CONF);
					const auto pageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
					for (long cpu = 0; cpu < cpuCount; cpu++) {
						int leader = -1;
						for (size_t tracepoint = 0; tracepoint < m_Ids.size(); tracepoint++) {
							if (m_Ids[tracepoint] == 0) {
								continue;
							}

							perf_event_attr attributes{};
							attributes.type = PERF_TYPE_TRACEPOINT;
							attributes.size = sizeof(attributes);
							attributes.config = m_Ids[tracepoint];
							attributes.sample_period = 1;
							attributes.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_RAW;
							attributes.disabled = 1;
							attributes.watermark = 1;
							attributes.wakeup_watermark = static_cast<uint32_t>(PerfBufferPages * pageSize / 4);
							if (m_UseMonotonicRaw) {
								attributes.use_clockid = 1;
								attributes.clockid = CLOCK_MONOTONIC_RAW;
							}

							const int fd = static_cast<int>(syscall(SYS_perf_event_open, &attributes, -1, static_cast<int>(cpu), -1, PERF_FLAG_FD_CLOEXEC));
							if (fd < 0) {
								if (leader < 0 && errno == ENODEV) {
									break;
								}
								CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "perf_event_open on gpu_scheduler failed on CPU {}: {}. Raw tracepoint data needs kernel.perf_event_paranoid=-1. Tracy GPU ring lanes are disabled.", cpu, std::strerror(errno));
								return false;
							}
							m_EventFds.push_back(fd);
							if (static_cast<Tracepoint>(tracepoint) == Tracepoint::FenceSignaled) {
								// Without the filter the events still parse, there are just a lot more of them to skip.
								ioctl(fd, PERF_EVENT_IOC_SET_FILTER, FenceSignaledFilter);
							}

							if (leader < 0) {
								void* mapping = mmap(nullptr, (PerfBufferPages + 1) * pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
								if (mapping == MAP_FAILED) {
									CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "Mapping the perf ring buffer for CPU {} failed: {}. Tracy GPU ring lanes are disabled.", cpu, std::strerror(errno));
									return false;
								}
								m_Buffers.push_back({
									.m_Fd = fd,
									.m_Meta = static_cast<perf_event_mmap_page*>(mapping),
									.m_Data = static_cast<const uint8_t*>(mapping) + pageSize,
									.m_Size = PerfBufferPages * pageSize
								});
								leader = fd;
							} else if (ioctl(fd, PERF_EVENT_IOC_SET_OUTPUT, leader) != 0) {
								CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "Redirecting gpu_scheduler events into one buffer failed on CPU {}: {}. Tracy GPU ring lanes are disabled.", cpu, std::strerror(errno));
								return false;
							}
						}
					}

					if (m_Buffers.empty()) {
						CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "No CPU accepted the gpu_scheduler perf events. Tracy GPU ring lanes are disabled.");
						return false;
					}

					if (!m_UseMonotonicRaw && !m_Buffers.front().m_Meta->cap_user_time_zero) {
						CORI_CORE_WARN_TAGGED({ Logger::Tags::Profiler::Self }, "The kernel does not expose the perf clock to TSC conversion (cap_user_time_zero). Tracy GPU ring lanes are disabled.");
						return false;
					}

					std::error_code error;
					uint32_t renderNodes = 0;
					for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", error)) {
						renderNodes += entry.path().filename().string().starts_with("renderD") ? 1 : 0;
					}
					m_MultipleDevices = renderNodes > 1;

					m_OwnPid = static_cast<uint32_t>(getpid());
					m_OwnProcessName = ReadComm("/proc/self/comm");

					if (m_Ids[static_cast<size_t>(Tracepoint::BufferMove)] != 0) {
						tracy::Profiler::ConfigurePlot(BufferMovePlot, tracy::PlotFormatType::Memory, true, true, ProfileColors::GPUBufferMove);
					}

					for (const int fd : m_EventFds) {
						ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
					}
					return true;
				}

				void Run(const std::stop_token& stopToken) {
					std::vector<pollfd> pollFds;
					for (const PerfBuffer& buffer : m_Buffers) {
						pollFds.push_back({ .fd = buffer.m_Fd, .events = POLLIN, .revents = 0 });
					}

					int64_t lastMaintenance = 0;
					while (!stopToken.stop_requested()) {
						poll(pollFds.data(), pollFds.size(), PollTimeoutMs);

						// Per-CPU buffers are each in time order but not with each other; queue, run and done of one job usually land on different CPUs.
						Drain();
						std::ranges::stable_sort(m_Batch, {}, &SchedRecord::m_Time);
						for (const SchedRecord& record : m_Batch) {
							Process(record);
						}
						m_Batch.clear();

						const int64_t now = ToPerfTime(tracy::Profiler::GetTime());
						if (now - lastMaintenance >= MaintenancePeriodNs) {
							Maintain(now);
							lastMaintenance = now;
						}
					}
				}

			private:
				bool ParseLayout(const Tracepoint tracepoint, const std::string_view format) {
					switch (tracepoint) {
						case Tracepoint::Queue:
						case Tracepoint::Run: {
							JobLayout& layout = tracepoint == Tracepoint::Queue ? m_QueueLayout : m_RunLayout;
							return FindFields(format, { { "name", &layout.m_Name }, { "dev", &layout.m_Device }, { "fence_context", &layout.m_FenceContext }, { "fence_seqno", &layout.m_FenceSeqno }, { "client_id", &layout.m_ClientId } });
						}
						case Tracepoint::Done:
							return FindFields(format, { { "fence_context", &m_DoneLayout.m_FenceContext }, { "fence_seqno", &m_DoneLayout.m_FenceSeqno } });
						case Tracepoint::Unschedulable:
							return FindFields(format, { { "fence_context", &m_DependencyLayout.m_FenceContext }, { "fence_seqno", &m_DependencyLayout.m_FenceSeqno }, { "ctx", &m_DependencyLayout.m_Context }, { "seqno", &m_DependencyLayout.m_Seqno } });
						case Tracepoint::VmFlush:
							return FindFields(format, { { "ring", &m_VmFlushLayout.m_Ring } });
						case Tracepoint::PipeSync:
							return FindFields(format, { { "ring", &m_PipeSyncLayout.m_Ring } });
						case Tracepoint::BufferMove:
							return FindFields(format, { { "bo_size", &m_BufferMoveLayout.m_Size }, { "new_placement", &m_BufferMoveLayout.m_NewPlacement }, { "old_placement", &m_BufferMoveLayout.m_OldPlacement } });
						case Tracepoint::FenceSignaled:
							return FindFields(format, { { "driver", &m_FenceSignaledLayout.m_Driver }, { "context", &m_FenceSignaledLayout.m_Context }, { "seqno", &m_FenceSignaledLayout.m_Seqno } });
						case Tracepoint::Count:
							break;
					}
					return false;
				}

				int64_t ToCpuTime(const int64_t perfTime) const {
					if (m_UseMonotonicRaw) {
						return perfTime;
					}
					const perf_event_mmap_page* meta = m_Buffers.front().m_Meta;
					const int64_t time = perfTime - static_cast<int64_t>(meta->time_zero);
					const int64_t quotient = time / meta->time_mult;
					const int64_t remainder = time % meta->time_mult;
					return (quotient << meta->time_shift) + (remainder << meta->time_shift) / meta->time_mult;
				}

				int64_t ToPerfTime(const int64_t cpuTime) const {
					if (m_UseMonotonicRaw) {
						return cpuTime;
					}
					const perf_event_mmap_page* meta = m_Buffers.front().m_Meta;
					const auto cycles = static_cast<uint64_t>(cpuTime);
					const uint64_t quotient = cycles >> meta->time_shift;
					const uint64_t remainder = cycles & ((uint64_t(1) << meta->time_shift) - 1);
					return static_cast<int64_t>(meta->time_zero + quotient * meta->time_mult + ((remainder * meta->time_mult) >> meta->time_shift));
				}

				static void ReadBuffer(const PerfBuffer& buffer, const uint64_t position, void* destination, const size_t size) {
					const uint64_t offset = position & (buffer.m_Size - 1);
					const size_t first = std::min<size_t>(size, buffer.m_Size - offset);
					std::memcpy(destination, buffer.m_Data + offset, first);
					std::memcpy(static_cast<uint8_t*>(destination) + first, buffer.m_Data, size - first);
				}

				void Drain() {
					for (uint32_t cpu = 0; cpu < m_Buffers.size(); cpu++) {
						PerfBuffer& buffer = m_Buffers[cpu];
						const uint64_t head = std::atomic_ref(buffer.m_Meta->data_head).load(std::memory_order_acquire);
						uint64_t tail = buffer.m_Meta->data_tail;
						while (tail < head) {
							perf_event_header header{};
							ReadBuffer(buffer, tail, &header, sizeof(header));
							if (header.size < sizeof(header)) {
								tail = head;
								break;
							}
							m_Record.resize(header.size);
							ReadBuffer(buffer, tail, m_Record.data(), header.size);
							tail += header.size;

							if (header.type == PERF_RECORD_SAMPLE) {
								ParseSample(m_Record, cpu);
							} else if (header.type == PERF_RECORD_LOST && m_Record.size() >= sizeof(header) + 2 * sizeof(uint64_t)) {
								uint64_t lost = 0;
								std::memcpy(&lost, m_Record.data() + sizeof(header) + sizeof(uint64_t), sizeof(lost));
								m_LostEvents += lost;
							}
						}
						std::atomic_ref(buffer.m_Meta->data_tail).store(tail, std::memory_order_release);
					}
				}

				void ParseSample(const std::span<const uint8_t> record, const uint32_t cpu) {
					// PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_RAW: u32 pid, u32 tid, u64 time, u32 size, u8 raw[size].
					constexpr size_t TidOffset = sizeof(perf_event_header) + sizeof(uint32_t);
					constexpr size_t TimeOffset = TidOffset + sizeof(uint32_t);
					constexpr size_t RawSizeOffset = TimeOffset + sizeof(uint64_t);
					constexpr size_t RawOffset = RawSizeOffset + sizeof(uint32_t);
					if (record.size() < RawOffset) {
						return;
					}

					SchedRecord parsed{};
					uint64_t time = 0;
					uint32_t rawSize = 0;
					std::memcpy(&parsed.m_Tid, record.data() + TidOffset, sizeof(parsed.m_Tid));
					std::memcpy(&time, record.data() + TimeOffset, sizeof(time));
					std::memcpy(&rawSize, record.data() + RawSizeOffset, sizeof(rawSize));
					if (record.size() < RawOffset + rawSize || rawSize < sizeof(uint16_t)) {
						return;
					}
					parsed.m_Time = static_cast<int64_t>(time);
					parsed.m_Cpu = cpu;

					const std::span<const uint8_t> raw = record.subspan(RawOffset, rawSize);
					uint16_t type = 0;
					std::memcpy(&type, raw.data(), sizeof(type));
					const auto known = std::ranges::find(m_Ids, type);
					if (type == 0 || known == m_Ids.end()) {
						return;
					}
					parsed.m_Event = static_cast<Tracepoint>(std::distance(m_Ids.begin(), known));

					bool valid = false;
					switch (parsed.m_Event) {
						case Tracepoint::Queue:
						case Tracepoint::Run: {
							const JobLayout& layout = parsed.m_Event == Tracepoint::Queue ? m_QueueLayout : m_RunLayout;
							valid = LoadField(raw, layout.m_FenceContext, parsed.m_Fence.m_Context) && LoadField(raw, layout.m_FenceSeqno, parsed.m_Fence.m_Seqno) && LoadField(raw, layout.m_ClientId, parsed.m_ClientId);
							if (valid) {
								parsed.m_Ring = &FindRing(LoadString(raw, layout.m_Device), LoadString(raw, layout.m_Name));
							}
							break;
						}
						case Tracepoint::Done:
							valid = LoadField(raw, m_DoneLayout.m_FenceContext, parsed.m_Fence.m_Context) && LoadField(raw, m_DoneLayout.m_FenceSeqno, parsed.m_Fence.m_Seqno);
							break;
						case Tracepoint::Unschedulable:
							valid = LoadField(raw, m_DependencyLayout.m_FenceContext, parsed.m_Fence.m_Context) && LoadField(raw, m_DependencyLayout.m_FenceSeqno, parsed.m_Fence.m_Seqno) &&
							        LoadField(raw, m_DependencyLayout.m_Context, parsed.m_Dependency.m_Context) && LoadField(raw, m_DependencyLayout.m_Seqno, parsed.m_Dependency.m_Seqno);
							break;
						case Tracepoint::VmFlush:
						case Tracepoint::PipeSync:
							parsed.m_Ring = FindAmdgpuRing(LoadString(raw, parsed.m_Event == Tracepoint::VmFlush ? m_VmFlushLayout.m_Ring : m_PipeSyncLayout.m_Ring));
							valid = parsed.m_Ring != nullptr;
							break;
						case Tracepoint::BufferMove:
							valid = LoadField(raw, m_BufferMoveLayout.m_Size, parsed.m_Size) && LoadField(raw, m_BufferMoveLayout.m_NewPlacement, parsed.m_NewPlacement) &&
							        LoadField(raw, m_BufferMoveLayout.m_OldPlacement, parsed.m_OldPlacement);
							break;
						case Tracepoint::FenceSignaled: {
							const std::string_view driver = LoadString(raw, m_FenceSignaledLayout.m_Driver);
							uint32_t context = 0;
							uint32_t seqno = 0;
							valid = (driver == "dma_fence_chain" || driver == "dma_fence_array") && LoadField(raw, m_FenceSignaledLayout.m_Context, context) &&
							        LoadField(raw, m_FenceSignaledLayout.m_Seqno, seqno);
							parsed.m_Fence = { context, seqno };
							break;
						}
						case Tracepoint::Count:
							break;
					}

					if (valid) {
						m_Batch.push_back(parsed);
					}
				}

				RingState& FindRing(const std::string_view device, const std::string_view name) {
					m_RingKey.assign(device);
					m_RingKey += '/';
					m_RingKey += name;
					if (const auto it = m_Rings.find(std::string_view(m_RingKey)); it != m_Rings.end()) {
						return it->second;
					}

					std::error_code error;
					RingState ring;
					ring.m_Name = name;
					ring.m_LaneName = m_MultipleDevices ? std::format("Ring {} ({})", name, device) : std::format("Ring {}", name);
					ring.m_Amdgpu = std::filesystem::read_symlink(std::format("/sys/bus/pci/devices/{}/driver", device), error).filename() == "amdgpu";
					return m_Rings.emplace(m_RingKey, std::move(ring)).first->second;
				}

				// amdgpu's own events name the ring but not the device.
				RingState* FindAmdgpuRing(const std::string_view name) {
					for (RingState& ring : m_Rings | std::views::values) {
						if (ring.m_Amdgpu && ring.m_Name == name) {
							return &ring;
						}
					}
					return nullptr;
				}

				void Process(const SchedRecord& record) {
					switch (record.m_Event) {
						case Tracepoint::Queue: {
							Job& job = m_Jobs[record.m_Fence];
							job.m_QueueTime = record.m_Time;
							job.m_Tid = record.m_Tid;
							job.m_ClientId = record.m_ClientId;
							job.m_Ring = record.m_Ring;
							m_Entities[record.m_Fence.m_Context] = { record.m_Ring, record.m_Tid, record.m_Time };
							break;
						}
						case Tracepoint::Run: {
							Job& job = m_Jobs[record.m_Fence];
							// Jobs get resubmitted after a GPU reset; the first run already holds the ring slot.
							if (job.m_RunTime >= 0) {
								break;
							}
							job.m_RunTime = record.m_Time;
							job.m_ClientId = record.m_ClientId;
							job.m_Ring = record.m_Ring;
							record.m_Ring->m_LastRun = record.m_Fence;
							ReportDependencyWait(job, record.m_Fence);

							// The ring executes in run order; a run that lost the race between two drains still goes in its place.
							std::deque<FenceKey>& inFlight = record.m_Ring->m_InFlight;
							auto position = inFlight.end();
							while (position != inFlight.begin()) {
								const auto previous = m_Jobs.find(*std::prev(position));
								if (previous != m_Jobs.end() && previous->second.m_RunTime <= record.m_Time) {
									break;
								}
								--position;
							}
							inFlight.insert(position, record.m_Fence);
							Retire(*record.m_Ring);
							break;
						}
						case Tracepoint::Done: {
							Job& job = m_Jobs[record.m_Fence];
							job.m_DoneTime = record.m_Time;
							if (job.m_Ring) {
								m_RecentDone.push_back({ record.m_Time, record.m_Fence.m_Context, job.m_Tid, record.m_Cpu, job.m_Ring });
								if (m_RecentDone.size() > RecentDoneCapacity) {
									m_RecentDone.pop_front();
								}
							}
							if (job.m_Ring && job.m_RunTime >= 0) {
								Retire(*job.m_Ring);
							}
							break;
						}
						case Tracepoint::Unschedulable: {
							Job& job = m_Jobs[record.m_Fence];
							if (job.m_BlockedTime < 0) {
								job.m_BlockedTime = record.m_Time;
							}
							job.m_BlockedOn = record.m_Dependency;
							break;
						}
						case Tracepoint::VmFlush:
						case Tracepoint::PipeSync: {
							// amdgpu emits both while writing the job that drm_sched_job_run just announced on the same ring.
							if (!record.m_Ring->m_LastRun) {
								break;
							}
							if (const auto it = m_Jobs.find(*record.m_Ring->m_LastRun); it != m_Jobs.end()) {
								it->second.m_Flags |= record.m_Event == Tracepoint::VmFlush ? JobVmFlush : JobPipeSync;
							}
							break;
						}
						case Tracepoint::BufferMove:
							AccountBufferMove(record);
							break;
						case Tracepoint::FenceSignaled:
							m_ChainSignals[ChainKey(record.m_Fence)] = { record.m_Time, record.m_Cpu };
							break;
						case Tracepoint::Count:
							break;
					}
				}

				// dma_fence_signaled carries 32-bit context and seqno.
				static uint64_t ChainKey(const FenceKey& fence) {
					return (fence.m_Context & 0xFFFFFFFF) << 32 | (fence.m_Seqno & 0xFFFFFFFF);
				}

				// Fences on one ring signal in order, so only the head can complete.
				void Retire(RingState& ring) {
					while (!ring.m_InFlight.empty()) {
						const auto it = m_Jobs.find(ring.m_InFlight.front());
						if (it == m_Jobs.end()) {
							ring.m_InFlight.pop_front();
							continue;
						}
						if (it->second.m_DoneTime < 0) {
							break;
						}
						Emit(ring, it->second);
						m_Jobs.erase(it);
						ring.m_InFlight.pop_front();
					}
				}

				void Emit(RingState& ring, const Job& job) {
					// A job written to the ring while the previous one is still running only starts when that one finishes.
					const int64_t gpuStart = std::max(job.m_RunTime, ring.m_LastDone);
					const int64_t gpuEnd = std::max(job.m_DoneTime, gpuStart);
					ring.m_LastDone = gpuEnd;

					#ifdef TRACY_ON_DEMAND
					if (!tracy::GetProfiler().IsConnected()) {
						return;
					}
					#endif

					if (!ring.m_ContextCreated) {
						CreateContext(ring);
					}

					const Submitter& submitter = ResolveSubmitter(job.m_Tid);
					const tracy::SourceLocationData* source = ResolveSource(job, submitter);
					const int64_t queueTime = job.m_QueueTime >= 0 ? job.m_QueueTime : job.m_RunTime;

					auto* item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneBeginSerial);
					tracy::MemWrite(&item->gpuZoneBegin.cpuTime, ToCpuTime(queueTime));
					tracy::MemWrite(&item->gpuZoneBegin.srcloc, reinterpret_cast<uint64_t>(source));
					tracy::MemWrite(&item->gpuZoneBegin.thread, tracy::GetThreadHandle());
					tracy::MemWrite(&item->gpuZoneBegin.queryId, BeginQuery);
					tracy::MemWrite(&item->gpuZoneBegin.context, ring.m_Context);
					tracy::Profiler::QueueSerialFinish();

					item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneEndSerial);
					tracy::MemWrite(&item->gpuZoneEnd.cpuTime, ToCpuTime(job.m_RunTime));
					tracy::MemWrite(&item->gpuZoneEnd.thread, uint32_t(0));
					tracy::MemWrite(&item->gpuZoneEnd.queryId, EndQuery);
					tracy::MemWrite(&item->gpuZoneEnd.context, ring.m_Context);
					tracy::Profiler::QueueSerialFinish();

					item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuTime);
					tracy::MemWrite(&item->gpuTime.gpuTime, gpuStart);
					tracy::MemWrite(&item->gpuTime.queryId, BeginQuery);
					tracy::MemWrite(&item->gpuTime.context, ring.m_Context);
					tracy::Profiler::QueueSerialFinish();

					item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuTime);
					tracy::MemWrite(&item->gpuTime.gpuTime, gpuEnd);
					tracy::MemWrite(&item->gpuTime.queryId, EndQuery);
					tracy::MemWrite(&item->gpuTime.context, ring.m_Context);
					tracy::Profiler::QueueSerialFinish();
				}

				// GPU times stay on the perf clock and are pinned to Tracy's clock by an exact (TSC, perf) pair; periodic calibrations stop
				// the two clocks' rate estimates from drifting apart over a long capture.
				void CreateContext(RingState& ring) {
					ring.m_Context = tracy::GetGpuCtxCounter().fetch_add(1, std::memory_order_relaxed);
					ring.m_ContextCreated = true;

					const int64_t cpuTime = tracy::Profiler::GetTime();
					ring.m_LastCalibration = ToPerfTime(cpuTime);

					auto* item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuNewContext);
					tracy::MemWrite(&item->gpuNewContext.cpuTime, cpuTime);
					tracy::MemWrite(&item->gpuNewContext.gpuTime, ring.m_LastCalibration);
					tracy::MemWrite(&item->gpuNewContext.thread, tracy::GetThreadHandle());
					tracy::MemWrite(&item->gpuNewContext.period, 1.0f);
					tracy::MemWrite(&item->gpuNewContext.context, ring.m_Context);
					tracy::MemWrite(&item->gpuNewContext.flags, tracy::GpuContextCalibration);
					tracy::MemWrite(&item->gpuNewContext.type, tracy::GpuContextType::Custom);
					#ifdef TRACY_ON_DEMAND
					tracy::GetProfiler().DeferItem(*item);
					#endif
					tracy::Profiler::QueueSerialFinish();

					const auto nameSize = static_cast<uint16_t>(ring.m_LaneName.size());
					auto* name = static_cast<char*>(tracy::tracy_malloc(nameSize));
					std::memcpy(name, ring.m_LaneName.data(), nameSize);

					item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuContextName);
					tracy::MemWrite(&item->gpuContextNameFat.context, ring.m_Context);
					tracy::MemWrite(&item->gpuContextNameFat.ptr, reinterpret_cast<uint64_t>(name));
					tracy::MemWrite(&item->gpuContextNameFat.size, nameSize);
					#ifdef TRACY_ON_DEMAND
					tracy::GetProfiler().DeferItem(*item);
					#endif
					tracy::Profiler::QueueSerialFinish();
				}

				void Calibrate(RingState& ring) {
					const int64_t cpuTime = tracy::Profiler::GetTime();
					const int64_t gpuTime = ToPerfTime(cpuTime);
					const int64_t delta = gpuTime - ring.m_LastCalibration;
					if (delta <= 0) {
						return;
					}
					ring.m_LastCalibration = gpuTime;

					auto* item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuCalibration);
					tracy::MemWrite(&item->gpuCalibration.gpuTime, gpuTime);
					tracy::MemWrite(&item->gpuCalibration.cpuTime, cpuTime);
					tracy::MemWrite(&item->gpuCalibration.cpuDelta, delta);
					tracy::MemWrite(&item->gpuCalibration.context, ring.m_Context);
					tracy::Profiler::QueueSerialFinish();
				}

				void AccountBufferMove(const SchedRecord& record) {
					if (record.m_Size >= BufferMoveMessageBytes) {
						const Submitter& submitter = ResolveSubmitter(record.m_Tid);
						MessageAt(ToCpuTime(record.m_Time), ProfileColors::GPUBufferMove, std::format("Buffer move {:.1f} MiB {} -> {} ({})",
						          static_cast<double>(record.m_Size) / (1 << 20), PlacementName(record.m_OldPlacement), PlacementName(record.m_NewPlacement), submitter.DisplayName()));
					}

					if (m_MoveWindowStart < 0) {
						m_MoveWindowStart = record.m_Time - record.m_Time % PlotWindowNs;
					}
					AdvanceBufferMoves(record.m_Time);
					m_MovedBytes += record.m_Size;
				}

				void AdvanceBufferMoves(const int64_t upTo) {
					while (m_MoveWindowStart >= 0 && m_MoveWindowStart + PlotWindowNs <= upTo) {
						const auto moved = static_cast<double>(m_MovedBytes);
						if (moved != m_LastMovedPlotted) {
							PlotAt(BufferMovePlot, ToCpuTime(m_MoveWindowStart), moved);
							m_LastMovedPlotted = moved;
						}
						m_MoveWindowStart += PlotWindowNs;
						m_MovedBytes = 0;
					}
				}

				// Only waits that involve this process are reported: ours held back by anyone, or anyone held back by ours (a compositor
				// waiting on our frame, for one).
				void ReportDependencyWait(const Job& job, const FenceKey& fence) {
					if (job.m_BlockedTime < 0 || job.m_RunTime - job.m_BlockedTime < DependencyMessageNs || !job.m_Ring) {
						return;
					}

					const Submitter& waiter = ResolveSubmitter(job.m_Tid);
					bool involvesOwn = waiter.m_Own;
					std::string blockerText;

					auto entity = m_Entities.find(job.m_BlockedOn.m_Context);
					if (entity == m_Entities.end()) {
						// A dependency on a job's scheduled fence; drm_sched allocates it one context before the finished fence.
						entity = m_Entities.find(job.m_BlockedOn.m_Context + 1);
					}
					if (entity != m_Entities.end()) {
						const Submitter& blocker = ResolveSubmitter(entity->second.m_Tid);
						involvesOwn |= blocker.m_Own;
						blockerText = std::format("{} on {}", blocker.DisplayName(), entity->second.m_Ring->m_Name);
					} else {
						// Timeline semaphores and sync files arrive as fence chains / arrays with a context of their own, and no event names
						// the fence inside. The container signals from irq_work on the CPU that signaled that fence, a few us later, but other
						// rings' completions can land in between. Only our own jobs can signal our syncobjs, so the latest own job that finished
						// on that CPU just before is the signaler; a foreign waiter released that way was waiting on us (explicit sync).
						blockerText = std::format("fence {}:{} (syncobj / sync file)", job.m_BlockedOn.m_Context, job.m_BlockedOn.m_Seqno);
						if (const auto signal = m_ChainSignals.find(ChainKey(job.m_BlockedOn)); signal != m_ChainSignals.end()) {
							const auto released = std::find_if(m_RecentDone.rbegin(), m_RecentDone.rend(), [&](const RecentDone& done) {
								return done.m_Cpu == signal->second.m_Cpu && done.m_Time <= signal->second.m_Time && signal->second.m_Time - done.m_Time <= ChainReleaseWindowNs &&
								       done.m_Context != fence.m_Context && ResolveSubmitter(done.m_Tid).m_Own;
							});
							if (released != m_RecentDone.rend()) {
								involvesOwn = true;
								blockerText = std::format("{} on {} (via fence {}:{})", ResolveSubmitter(released->m_Tid).DisplayName(), released->m_Ring->m_Name,
								                          job.m_BlockedOn.m_Context, job.m_BlockedOn.m_Seqno);
							}
						}
					}

					if (!involvesOwn) {
						return;
					}
					MessageAt(ToCpuTime(job.m_RunTime), waiter.m_Own ? ProfileColors::GPURingBlocked : ProfileColors::GPURingBlockedByOwn,
					          std::format("{} on {} blocked {:.0f} us on {}", waiter.DisplayName(), job.m_Ring->m_Name, static_cast<double>(job.m_RunTime - job.m_BlockedTime) / 1e3, blockerText));
				}

				const Submitter& ResolveSubmitter(const uint32_t tid) {
					if (const auto it = m_Submitters.find(tid); it != m_Submitters.end()) {
						return it->second;
					}

					Submitter submitter;
					if (tid == 0) {
						submitter.m_Name = "unknown submitter";
						submitter.m_Process = submitter.m_Name;
					} else if (submitter.m_Tgid = ReadTgid(tid); submitter.m_Tgid == m_OwnPid) {
						submitter.m_Own = true;
						const tracy::ThreadNameData* threadName = tracy::GetThreadNameData(tid);
						submitter.m_Name = threadName ? std::string(threadName->name) : ReadComm(std::format("/proc/self/task/{}/comm", tid));
						submitter.m_Process = m_OwnProcessName;
					} else if (submitter.m_Tgid != 0) {
						submitter.m_Process = ReadComm(std::format("/proc/{}/comm", submitter.m_Tgid));
						submitter.m_Name = submitter.m_Process;
					} else {
						submitter.m_Name = std::format("exited tid {}", tid);
						submitter.m_Process = submitter.m_Name;
					}
					return m_Submitters.emplace(tid, std::move(submitter)).first->second;
				}

				// Zones are grouped and named by submitter: our own threads by their name, other processes by process name,
				// amdgpu's internal jobs (page tables, clears, moves) by what they do, plus what the job cost the ring on top.
				const tracy::SourceLocationData* ResolveSource(const Job& job, const Submitter& submitter) {
					int kernelJob = -1;
					if (job.m_Ring->m_Amdgpu && std::numeric_limits<uint64_t>::max() - job.m_ClientId < AmdgpuKernelJobNames.size()) {
						kernelJob = static_cast<int>(std::numeric_limits<uint64_t>::max() - job.m_ClientId);
					}

					const uint64_t cacheKey = (uint64_t(job.m_Tid) << 16) | (uint64_t(static_cast<uint8_t>(kernelJob + 1)) << 8) | job.m_Flags;
					if (const auto it = m_SourceCache.find(cacheKey); it != m_SourceCache.end()) {
						return it->second;
					}

					std::string name = submitter.m_Name;
					if (kernelJob >= 0) {
						name = std::format("{}: {}", name, AmdgpuKernelJobNames[kernelJob]);
					}
					if ((job.m_Flags & (JobVmFlush | JobPipeSync)) == (JobVmFlush | JobPipeSync)) {
						name += " [VM flush, pipe sync]";
					} else if (job.m_Flags & JobVmFlush) {
						name += " [VM flush]";
					} else if (job.m_Flags & JobPipeSync) {
						name += " [pipe sync]";
					}

					const uint32_t color = submitter.m_Own ? (kernelJob >= 0 ? ProfileColors::GPURingOwnKernel : ProfileColors::GPURingOwn)
					                                       : (kernelJob >= 0 ? ProfileColors::GPURingForeignKernel : ProfileColors::GPURingForeign);
					const tracy::SourceLocationData* source = InternSource(std::move(name), submitter.m_Process, submitter.m_Tgid, color);
					m_SourceCache.emplace(cacheKey, source);
					return source;
				}

				void Maintain(const int64_t now) {
					for (RingState& ring : m_Rings | std::views::values) {
						DropLostJobs(ring, now);

						if (ring.m_ContextCreated) {
							#ifdef TRACY_ON_DEMAND
							if (!tracy::GetProfiler().IsConnected()) {
								continue;
							}
							#endif
							Calibrate(ring);
						}
					}
					AdvanceBufferMoves(now - PlotSettleNs);

					std::erase_if(m_Jobs, [now](const auto& entry) {
						const Job& job = entry.second;
						return job.m_RunTime < 0 && now - std::max(job.m_QueueTime, job.m_DoneTime) > StaleJobNs;
					});
					std::erase_if(m_Entities, [now](const auto& entry) {
						return now - entry.second.m_LastSeen > StaleEntityNs;
					});
					std::erase_if(m_ChainSignals, [now](const auto& entry) {
						return now - entry.second.m_Time > ChainSignalLifetimeNs;
					});

					if (now - m_SubmitterCacheReset > SubmitterCacheLifetimeNs) {
						m_Submitters.clear();
						m_SourceCache.clear();
						m_SubmitterCacheReset = now;
					}

					if (m_LostEvents != m_ReportedLostEvents) {
						CORI_PROFILER_MSG_SCF(ProfileMessageSeverity::eWarning, 0, "GPU scheduler trace lost %" PRIu64 " kernel events, some ring zones are missing", m_LostEvents - m_ReportedLostEvents);
						m_ReportedLostEvents = m_LostEvents;
					}
				}

				// A head whose done event never arrives (lost, or the job predates the trace) would block its ring forever.
				void DropLostJobs(RingState& ring, const int64_t now) {
					while (!ring.m_InFlight.empty()) {
						const auto head = m_Jobs.find(ring.m_InFlight.front());
						if (head != m_Jobs.end()) {
							const bool overtaken = std::ranges::any_of(ring.m_InFlight | std::views::drop(1), [this, now](const FenceKey& fence) {
								const auto it = m_Jobs.find(fence);
								return it != m_Jobs.end() && it->second.m_DoneTime >= 0 && now - it->second.m_DoneTime > MaintenancePeriodNs;
							});
							if (!overtaken && now - head->second.m_RunTime < StaleJobNs) {
								break;
							}
							m_Jobs.erase(head);
						}
						ring.m_InFlight.pop_front();
						Retire(ring);
					}
				}

				std::vector<int> m_EventFds;
				std::vector<PerfBuffer> m_Buffers;
				std::vector<uint8_t> m_Record;
				std::vector<SchedRecord> m_Batch;

				std::array<uint32_t, static_cast<size_t>(Tracepoint::Count)> m_Ids{};
				JobLayout m_QueueLayout{};
				JobLayout m_RunLayout{};
				FenceLayout m_DoneLayout{};
				DependencyLayout m_DependencyLayout{};
				RingEventLayout m_VmFlushLayout{};
				RingEventLayout m_PipeSyncLayout{};
				BufferMoveLayout m_BufferMoveLayout{};
				FenceSignaledLayout m_FenceSignaledLayout{};
				bool m_UseMonotonicRaw = false;
				bool m_MultipleDevices = false;

				std::unordered_map<std::string, RingState, StringHash, std::equal_to<>> m_Rings;
				std::string m_RingKey;
				std::unordered_map<FenceKey, Job, FenceKeyHash> m_Jobs;
				std::unordered_map<uint64_t, Entity> m_Entities;
				std::deque<RecentDone> m_RecentDone;
				std::unordered_map<uint64_t, ChainSignal> m_ChainSignals;

				uint32_t m_OwnPid = 0;
				std::string m_OwnProcessName;
				std::unordered_map<uint32_t, Submitter> m_Submitters;
				std::unordered_map<uint64_t, const tracy::SourceLocationData*> m_SourceCache;
				int64_t m_SubmitterCacheReset = 0;

				int64_t m_MoveWindowStart = -1;
				uint64_t m_MovedBytes = 0;
				double m_LastMovedPlotted = -1.0;

				uint64_t m_LostEvents = 0;
				uint64_t m_ReportedLostEvents = 0;
			};

			std::unique_ptr<SchedulerTracer> s_Tracer;
			std::jthread s_Thread;
		}
		#endif

		void GPUSchedulerTrace::Init() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			if (s_Tracer) {
				return;
			}

			auto tracer = std::make_unique<SchedulerTracer>();
			if (!tracer->Open()) {
				return;
			}

			s_Tracer = std::move(tracer);
			s_Thread = std::jthread([](const std::stop_token& stopToken) {
				SetThreadName("GPU Scheduler Trace");
				s_Tracer->Run(stopToken);
			});
			#endif
		}

		void GPUSchedulerTrace::Shutdown() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			if (s_Thread.joinable()) {
				s_Thread.request_stop();
				s_Thread.join();
			}
			s_Tracer.reset();
			#endif
		}
	}
}
