#pragma once
#include <Cori.hpp>

namespace Snowflake {
	struct SimLoadSettings {
		uint32_t bodies{ 0 };
		uint32_t entities{ 0 };
		uint32_t tasks{ 3 };
	};

	struct SimMotion {
		glm::vec3 position;
		glm::vec3 velocity;
	};

	struct SimAgent {
		std::array<entt::entity, 4> others;
		glm::vec3 steer;
	};

	struct SimStats {
		float energy;
		uint32_t updates;
	};

	class SimLoadSystem final : public Cori::World::System {
	public:
		void OnTickUpdate(Cori::Core::GameTimer& gameTimer) override;

		bool Create(const SimLoadSettings& settings);

		static constexpr Cori::World::SystemPriority Priority{ 20 };

	private:
		Cori::Physics::World m_World;
		//nothing reads the cells, the cold memory or SimStats, their passes only make cpu time and memory traffic
		std::vector<std::atomic<uint32_t>> m_Cells;
		std::vector<uint64_t> m_Cold;
		std::vector<std::future<void>> m_Futures;
		uint32_t m_Tasks{ 1 };
		uint32_t m_Update{ 0 };

		static constexpr float s_HalfExtent{ 1000.0f };
		static constexpr uint32_t s_GridSide{ 1024 };
		static constexpr uint32_t s_GridCells{ s_GridSide * s_GridSide };
		//every update walks the next 16 of 256 MiB, so a slice has left the cache when its turn comes again
		static constexpr uint32_t s_ColdSlices{ 16 };
		static constexpr uint32_t s_ColdSliceWords{ 16 * 1024 * 1024 / sizeof(uint64_t) };

		static constexpr uint32_t s_GoldenRatio{ 0x9e3779b9u };
		static constexpr uint32_t s_HashMultiplier1{ 0x7feb352du };
		static constexpr uint32_t s_HashMultiplier2{ 0x846ca68bu };

		static constexpr uint32_t s_BodiesPerBin{ 500 };
		static constexpr uint32_t s_BodiesPerRow{ 20 };
		static constexpr float s_BinSpacing{ 40.0f };
		static constexpr float s_BinHalfWidth{ 7.0f };
		static constexpr float s_BinHalfHeight{ 20.0f };
		static constexpr float s_BodySpacing{ 0.55f };
	};
}
