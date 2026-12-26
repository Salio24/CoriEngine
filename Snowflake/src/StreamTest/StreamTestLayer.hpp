#pragma once
#include <Cori.hpp>

namespace Snowflake {
	class StreamTestLayer final : public Cori::Core::Layer {
		struct Step {
			double seconds{ 0.0 };
			std::string command;
		};

	public:
		explicit StreamTestLayer(const std::string_view schedule);

		void OnUpdate(Cori::Core::GameTimer& gameTimer) override;

	private:
		std::vector<Step> m_Steps;
		uint32_t m_NextStep{ 0 };

		//kept for the whole run, so that a cycle loads materials and textures, but never the mesh
		Cori::Core::AssetRef<Cori::Graphics::Mesh> m_Cube;
	};
}
