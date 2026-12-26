#include "GPUMetricsSampler.hpp"

#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
#include "GPUProfiler.hpp"
#include "TracyTimedEmit.hpp"

#include <fcntl.h>
#endif

namespace Cori {
	namespace Profiling {
		#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
		namespace {
			constexpr auto SensorPeriod = std::chrono::milliseconds(2);

			struct SensorSource {
				const char* m_File;
				const char* m_FallbackFile;
				bool m_Hwmon;
				const char* m_Plot;
				double m_Scale;
				ProfilePlotFormat m_Format;
			};

			constexpr std::array SensorSources{
				SensorSource{ "gpu_busy_percent", nullptr, false, "GPU gfx busy", 1.0, ProfilePlotFormat::ePercentage },
				SensorSource{ "mem_busy_percent", nullptr, false, "GPU memory controller busy", 1.0, ProfilePlotFormat::ePercentage },
				SensorSource{ "mem_info_vram_used", nullptr, false, "GPU VRAM used", 1.0, ProfilePlotFormat::eMemory },
				SensorSource{ "mem_info_gtt_used", nullptr, false, "GPU GTT used", 1.0, ProfilePlotFormat::eMemory },
				//SensorSource{ "power1_average", "power1_input", true, "GPU power (W)", 1e-6, ProfilePlotFormat::eNumber },
				SensorSource{ "freq1_input", nullptr, true, "GPU shader clock (MHz)", 1e-6, ProfilePlotFormat::eNumber },
				SensorSource{ "freq2_input", nullptr, true, "GPU memory clock (MHz)", 1e-6, ProfilePlotFormat::eNumber },
				//SensorSource{ "temp1_input", nullptr, true, "GPU temperature edge (C)", 1e-3, ProfilePlotFormat::eNumber },
				//SensorSource{ "temp2_input", nullptr, true, "GPU temperature junction (C)", 1e-3, ProfilePlotFormat::eNumber },
				//SensorSource{ "temp3_input", nullptr, true, "GPU temperature memory (C)", 1e-3, ProfilePlotFormat::eNumber },
				//SensorSource{ "fan1_input", nullptr, true, "GPU fan (RPM)", 1.0, ProfilePlotFormat::eNumber }
			};

			std::optional<double> ReadDouble(const int fd) {
				std::array<char, 64> text{};
				double value{};
				const auto length = pread(fd, text.data(), text.size() - 1, 0);
				if (length <= 0) {
					return std::nullopt;
				}

				char* end = nullptr;
				value = std::strtod(text.data(), &end);
				if (end == text.data()) {
					return std::nullopt;
				}
				return value;
			}

			class MetricsSampler {
			public:
				MetricsSampler() = default;
				MetricsSampler(const MetricsSampler&) = delete;
				MetricsSampler& operator=(const MetricsSampler&) = delete;

				~MetricsSampler() {
					for (const OpenSensor& sensor : m_Sensors) {
						close(sensor.m_Fd);
					}
				}

				bool Open() {
					std::error_code error;
					std::vector<std::filesystem::path> cards;
					for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", error)) {
						const std::string name = entry.path().filename().string();
						if (name.starts_with("card") && name.find('-') == std::string::npos &&
						    std::filesystem::read_symlink(entry.path() / "device/driver", error).filename() == "amdgpu") {
							cards.push_back(entry.path());
						}
					}
					if (cards.empty()) {
						CORI_CORE_INFO_TAGGED({ Logger::Tags::Profiler::Self }, "No amdgpu device found, Tracy GPU metric plots are off.");
						return false;
					}
					std::ranges::sort(cards);
					m_Device = cards.front() / "device";

					std::filesystem::path hwmon;
					for (const auto& entry : std::filesystem::directory_iterator(m_Device / "hwmon", error)) {
						hwmon = entry.path();
						break;
					}

					for (const SensorSource& source : SensorSources) {
						const std::filesystem::path& directory = source.m_Hwmon ? hwmon : m_Device;
						if (directory.empty()) {
							continue;
						}
						int fd = open((directory / source.m_File).c_str(), O_RDONLY | O_CLOEXEC);
						if (fd < 0 && source.m_FallbackFile) {
							fd = open((directory / source.m_FallbackFile).c_str(), O_RDONLY | O_CLOEXEC);
						}
						const auto probe = ReadDouble(fd);
						if (fd >= 0 && !probe) {
							close(fd);
							fd = -1;
						}
						if (fd < 0) {
							continue;
						}
						m_Sensors.push_back({ .m_Fd = fd, .m_Source = &source });
						CORI_PROFILER_PLOT_CONFIG(source.m_Plot, source.m_Format, true, source.m_Format != ProfilePlotFormat::eNumber, 0);
					}

					CORI_CORE_INFO_TAGGED({ Logger::Tags::Profiler::Self }, "Tracy GPU metric plots read {} ({} sensors).", m_Device.string(), m_Sensors.size());
					return !m_Sensors.empty();
				}

				void RunSensors(const std::stop_token& stopToken) {
					auto next = std::chrono::steady_clock::now();
					while (!stopToken.stop_requested()) {
						for (OpenSensor& sensor : m_Sensors) {
							if (auto probe = ReadDouble(sensor.m_Fd); probe && probe.value() * sensor.m_Source->m_Scale != sensor.m_Last) {
								sensor.m_Last = probe.value() * sensor.m_Source->m_Scale;
								CORI_PROFILER_PLOT(sensor.m_Source->m_Plot, sensor.m_Last);
							}
						}

						next += SensorPeriod;
						std::this_thread::sleep_until(next);
					}
				}

			private:
				struct OpenSensor {
					int32_t m_Fd;
					const SensorSource* m_Source;
					double m_Last = std::numeric_limits<double>::quiet_NaN();
				};

				std::filesystem::path m_Device;
				std::vector<OpenSensor> m_Sensors;
			};

			std::unique_ptr<MetricsSampler> s_Sampler;
			std::jthread s_SensorThread;
		}
		#endif

		void GPUMetricsSampler::Init() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			if (s_Sampler) {
				return;
			}

			auto sampler = std::make_unique<MetricsSampler>();
			if (!sampler->Open()) {
				return;
			}

			s_Sampler = std::move(sampler);
			s_SensorThread = std::jthread([](const std::stop_token& stopToken) {
				SetThreadName("GPU Metrics");
				s_Sampler->RunSensors(stopToken);
			});
			#endif
		}

		void GPUMetricsSampler::Shutdown() {
			#if defined(CORI_ENABLE_PROFILING) && defined(__linux__)
			for (std::jthread* thread : { &s_SensorThread }) {
				if (thread->joinable()) {
					thread->request_stop();
					thread->join();
				}
			}
			s_Sampler.reset();
			#endif
		}
	}
}
