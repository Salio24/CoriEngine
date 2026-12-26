#include "SimLoad.hpp"
#include "Graphics/Vulkan/FrameScheduler.hpp"

namespace Snowflake {
	void SimLoadSystem::OnTickUpdate(Cori::Core::GameTimer& gameTimer) {
		uint32_t usageTicket = Cori::Graphics::FrameScheduler::SetFrameUsage(Cori::Graphics::g_GraphicsMemorySettings.HoldGameUpdate ? Cori::Graphics::FrameUseBits::eDramLink : Cori::Graphics::FrameUseBits::eNone);
		{
			CORI_PROFILE_SCOPE("Sim tick");
			float dt = gameTimer.GetTimestep();
			uint32_t update = m_Update++;

			{
				CORI_PROFILE_SCOPE("Sim physics");
				m_World.Step(dt, 4);
			}

			auto& registry = m_Owner.GetRegistry();
			auto& motion = registry.storage<SimMotion>();
			auto& agents = registry.storage<SimAgent>();
			auto& stats = registry.storage<SimStats>();
			auto count = motion.size();
			const entt::entity* packed = agents.data();
			auto motionAt = motion.rbegin();
			auto agentsAt = agents.rbegin();
			auto statsAt = stats.rbegin();

			auto hash = [](const uint32_t value) {
				uint32_t x = value;
				x ^= x >> 16;
				x *= s_HashMultiplier1;
				x ^= x >> 15;
				x *= s_HashMultiplier2;
				x ^= x >> 16;
				return x;
			};

			auto parallelFor = [&](const uint32_t total, auto&& body) {
				m_Futures.clear();
				uint32_t chunk = std::max(1u, (total + m_Tasks - 1) / m_Tasks);
				for (uint32_t lo = 0; lo < total; lo += chunk) {
					uint32_t hi = std::min(total, lo + chunk);
					m_Futures.push_back(Cori::Core::Application::SubmitWorkerTask([&body, lo, hi] { body(lo, hi); }, true));
				}

				CORI_PROFILE_SCOPE("Sim wait for tasks");
				for (auto& future : m_Futures) {
					future.get();
				}
			};

			{
				CORI_PROFILE_SCOPE("Sim integrate");
				parallelFor(count, [&](const uint32_t lo, const uint32_t hi) {
					CORI_PROFILE_SCOPE("Sim integrate task");
					for (uint32_t i = lo; i < hi; i++) {
						SimMotion& own = motionAt[i];
						SimStats& stat = statsAt[i];
						own.velocity = glm::clamp(own.velocity + agentsAt[i].steer * (0.01f * dt), glm::vec3(-20.0f), glm::vec3(20.0f));
						own.position += own.velocity * dt;
						for (uint32_t axis = 0; axis < 3; axis += 2) {
							if (std::abs(own.position[axis]) > s_HalfExtent) {
								own.position[axis] = std::clamp(own.position[axis], -s_HalfExtent, s_HalfExtent);
								own.velocity[axis] = -own.velocity[axis];
							}
						}
						stat.energy = stat.energy * 0.999f + glm::length(own.velocity) * dt;
						stat.updates++;
					}
				});
			}

			{
				CORI_PROFILE_SCOPE("Sim agents");
				uint32_t salt = update * s_GoldenRatio;
				parallelFor(count, [&](const uint32_t lo, const uint32_t hi) {
					CORI_PROFILE_SCOPE("Sim agents task");
					for (uint32_t i = lo; i < hi; i++) {
						SimAgent& agent = agentsAt[i];
						glm::vec3 center{ 0.0f };
						for (entt::entity other : agent.others) {
							center += motion.get(other).position;
						}
						agent.steer = center / static_cast<float>(agent.others.size()) - motionAt[i].position;
						//every update one of the links, in turn, moves to another random entity
						agent.others[update % agent.others.size()] = packed[hash(i ^ salt) % count];
					}
				});
			}

			{
				CORI_PROFILE_SCOPE("Sim grid clear");
				parallelFor(s_GridCells, [&](const uint32_t lo, const uint32_t hi) {
					CORI_PROFILE_SCOPE("Sim grid clear task");
					for (uint32_t c = lo; c < hi; c++) {
						m_Cells[c].store(0, std::memory_order_relaxed);
					}
				});
			}

			{
				CORI_PROFILE_SCOPE("Sim grid");
				parallelFor(count, [&](const uint32_t lo, const uint32_t hi) {
					CORI_PROFILE_SCOPE("Sim grid task");
					for (uint32_t i = lo; i < hi; i++) {
						glm::vec3 position = motionAt[i].position;
						uint32_t cx = static_cast<uint32_t>((position.x + s_HalfExtent) * (s_GridSide / (2.0f * s_HalfExtent)));
						uint32_t cz = static_cast<uint32_t>((position.z + s_HalfExtent) * (s_GridSide / (2.0f * s_HalfExtent)));
						uint32_t cell = std::min(cz, s_GridSide - 1) * s_GridSide + std::min(cx, s_GridSide - 1);
						m_Cells[cell].fetch_add(1, std::memory_order_relaxed);
					}
				});
			}

			{
				CORI_PROFILE_SCOPE("Sim cold");
				uint64_t* slice = m_Cold.data() + static_cast<uint64_t>(update % s_ColdSlices) * s_ColdSliceWords;
				parallelFor(s_ColdSliceWords, [&](const uint32_t lo, const uint32_t hi) {
					CORI_PROFILE_SCOPE("Sim cold task");
					for (uint32_t i = lo; i < hi; i++) {
						slice[i] = slice[i] * 3u + update;
					}
				});
			}
		}
		Cori::Graphics::FrameScheduler::LiftFrameUsage(usageTicket);
	}

	bool SimLoadSystem::Create(const SimLoadSettings& settings) {
		m_Tasks = settings.tasks;
		m_Cells = std::vector<std::atomic<uint32_t>>(s_GridCells);
		m_Cold.resize(static_cast<uint64_t>(s_ColdSlices) * s_ColdSliceWords);

		Cori::Physics::World::Params params;
		params.gravity = { 0.0f, -10.0f };
		params.enableSleep = false;
		m_World = Cori::Physics::World(params);

		Cori::Physics::Shape::Params shape;
		shape.density = 1.0f;
		uint32_t bins = std::max(1u, (settings.bodies + s_BodiesPerBin - 1) / s_BodiesPerBin);
		for (uint32_t b = 0; b < bins; b++) {
			Cori::Physics::Body::Params ground;
			ground.type = b2_staticBody;
			ground.position = { s_BinSpacing * static_cast<float>(b), 0.0f };
			auto bin = m_World.CreateBody(Cori::Physics::DestroyWithParent, ground);
			bin.CreateShape(Cori::Physics::DestroyWithParent, shape, b2MakeOffsetBox(s_BinHalfWidth, 0.5f, { 0.0f, 0.0f }, b2Rot_identity));
			bin.CreateShape(Cori::Physics::DestroyWithParent, shape, b2MakeOffsetBox(0.5f, s_BinHalfHeight, { -s_BinHalfWidth, s_BinHalfHeight }, b2Rot_identity));
			bin.CreateShape(Cori::Physics::DestroyWithParent, shape, b2MakeOffsetBox(0.5f, s_BinHalfHeight, { s_BinHalfWidth, s_BinHalfHeight }, b2Rot_identity));
		}

		for (uint32_t k = 0; k < settings.bodies; k++) {
			uint32_t bin = k / s_BodiesPerBin;
			uint32_t slot = k % s_BodiesPerBin;
			uint32_t column = slot % s_BodiesPerRow;
			uint32_t row = slot / s_BodiesPerRow;
			float rowStart = s_BinSpacing * static_cast<float>(bin) - 0.5f * static_cast<float>(s_BodiesPerRow) * s_BodySpacing;
			float oddRowShift = 0.1f * static_cast<float>(row % 2);
			Cori::Physics::Body::Params box;
			box.type = b2_dynamicBody;
			box.position = { rowStart + s_BodySpacing * static_cast<float>(column) + oddRowShift, 1.0f + s_BodySpacing * static_cast<float>(row) };
			auto body = m_World.CreateBody(Cori::Physics::DestroyWithParent, box);
			body.CreateShape(Cori::Physics::DestroyWithParent, shape, b2MakeBox(0.25f, 0.25f));
		}

		std::mt19937 random(12345);
		std::uniform_real_distribution<float> spot(-s_HalfExtent, s_HalfExtent);
		std::uniform_real_distribution<float> speed(-5.0f, 5.0f);
		std::vector<Cori::World::Entity> created;
		created.reserve(settings.entities);
		for (uint32_t i = 0; i < settings.entities; i++) {
			Cori::World::Entity entity = m_Owner.CreateBlankEntity();
			entity.AddComponent<SimMotion>(glm::vec3{ spot(random), 0.0f, spot(random) }, glm::vec3{ speed(random), 0.0f, speed(random) });
			entity.AddComponent<SimAgent>(std::array<entt::entity, 4>{}, glm::vec3{ 0.0f });
			entity.AddComponent<SimStats>(0.0f, 0u);
			created.push_back(entity);
		}

		std::uniform_int_distribution<uint32_t> pick(0, settings.entities - 1);
		for (Cori::World::Entity& entity : created) {
			for (entt::entity& other : entity.GetComponents<SimAgent>().others) {
				other = created[pick(random)].GetRawEntity();
			}
		}

		return true;
	}
}

namespace {
	using namespace Cori;

	constexpr std::string_view s_SceneName{ "Test Scene" };

	CORI_CONSOLE_COMMAND(StreamSim, "stream.sim", "stream.sim <bodies> <entities> [tasks] - a game-like CPU load, updated every tick, its tasks run on the high priority arena") {
		if (args.size() < 2) {
			return std::unexpected("stream.sim needs a body and an entity count, e.g. `stream.sim 1500 60000 3`.");
		}

		auto parse = [&](const uint32_t index, uint32_t& value) {
			const char* end = args[index].data() + args[index].size();
			auto result = std::from_chars(args[index].data(), end, value);
			return result.ec == std::errc{} && result.ptr == end;
		};

		Snowflake::SimLoadSettings settings;
		if (!parse(0, settings.bodies)) {
			return std::unexpected(std::format("'{}' is not a body count.", args[0]));
		}

		if (!parse(1, settings.entities) || settings.entities == 0) {
			return std::unexpected(std::format("'{}' is not an entity count above 0.", args[1]));
		}

		if (args.size() > 2 && (!parse(2, settings.tasks) || settings.tasks == 0)) {
			return std::unexpected(std::format("'{}' is not a task count above 0.", args[2]));
		}

		auto scene = World::SceneManager::GetScene(s_SceneName);
		if (!scene) {
			return std::unexpected(std::format("Scene '{}' does not exist. Error: {}", s_SceneName, scene.error().what()));
		}

		auto existing = scene->GetSystem<Snowflake::SimLoadSystem>();
		if (existing) {
			return std::unexpected("stream.sim already runs in this scene, restart to run it with other values.");
		}

		existing.error().Ignore();

		scene->RegisterSystem<Snowflake::SimLoadSystem>(settings);
		return std::format("Sim load, updated every tick: {} Box2D boxes on the main thread, {} entities walked in {} tasks per pass on the high priority arena.", settings.bodies, settings.entities, settings.tasks);
	}
}
