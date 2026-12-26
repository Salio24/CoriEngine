#include "StreamTestLayer.hpp"
#if defined(__linux__)
#include <fcntl.h>
#endif

#include "LogTags.hpp"
#include "Core/IO.hpp"

namespace Snowflake {
	StreamTestLayer::StreamTestLayer(const std::string_view schedule) : Layer("Stream Test"), m_Cube(Cori::Core::AssetManager2::Load<Cori::Graphics::Mesh>("assets://test_mesh.json")) {
		for (auto entry : std::views::split(schedule, ';')) {
			std::string_view text(entry.begin(), entry.end());
			text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
			if (text.empty()) {
				continue;
			}

			double seconds = 0.0;
			uint64_t colon = text.find(':');
			const char* end = text.data() + (colon == std::string_view::npos ? 0 : colon);
			auto parsed = std::from_chars(text.data(), end, seconds);
			if (parsed.ec != std::errc{} || parsed.ptr != end) {
				CORI_WARN_TAGGED({ Tags::Snowflake::Self, Tags::Snowflake::StreamTest }, "CORI_STREAM_TEST step '{}' is not '<seconds>:<console line>', it is skipped.", text);
				continue;
			}

			m_Steps.push_back({ .seconds = seconds, .command = std::string(text.substr(colon + 1)) });
		}

		std::ranges::stable_sort(m_Steps, {}, &Step::seconds);
	}

	void StreamTestLayer::OnUpdate(Cori::Core::GameTimer& gameTimer) {
		while (m_NextStep < m_Steps.size() && m_Steps[m_NextStep].seconds <= gameTimer.GetElapsedSeconds()) {
			const std::string& command = m_Steps[m_NextStep].command;
			Cori::Core::ConsoleResult result = Cori::Core::Console::Execute(command);
			if (result) {
				CORI_INFO_TAGGED({ Tags::Snowflake::Self, Tags::Snowflake::StreamTest }, "CORI_STREAM_TEST ran '{}': {}", command, result.value());
			} else {
				CORI_ERROR_TAGGED({ Tags::Snowflake::Self, Tags::Snowflake::StreamTest }, "CORI_STREAM_TEST step '{}' failed. Error: {}", command, result.error());
			}
			m_NextStep++;
		}
	}
}

namespace {
	using namespace Cori;
	using namespace Cori::Core;

	struct StreamTestCopies {
		std::vector<World::Entity> entities;
		uint32_t nextCopy{ 0 };
	};

	constexpr std::string_view s_SceneName{ "Test Scene" };
	constexpr uint32_t s_MaterialsPerCopy{ 25 };
	constexpr uint32_t s_CopiesPerRow{ 6 };
	constexpr float s_CopySpacing{ 40.0f };
	constexpr float s_CopyRowSpacing{ 25.0f };
	constexpr uint32_t s_CubesPerRow{ 5 };
	constexpr float s_CubeSpacing{ 3.0f };

	CORI_CONSOLE_COMMAND(StreamSpawn, "stream.spawn", "stream.spawn <set> [count] - spawns the next copies of a texture set, e.g. 4k, from assets/StreamTest, one cube per material, the copy number goes on across sets until stream.clear") {
		if (args.empty()) {
			return std::unexpected("stream.spawn needs a set, e.g. `stream.spawn 4k 12`.");
		}

		uint32_t count = 1;
		if (args.size() > 1) {
			const char* end = args[1].data() + args[1].size();
			if (auto parsed = std::from_chars(args[1].data(), end, count); parsed.ec != std::errc{} || parsed.ptr != end || count == 0) {
				return std::unexpected(std::format("'{}' is not a copy count above 0.", args[1]));
			}
		}

		auto scene = World::SceneManager::GetScene(s_SceneName);
		if (!scene) {
			return std::unexpected(std::format("Scene '{}' does not exist. Error: {}", s_SceneName, scene.error().what()));
		}

		if (!scene->HasContextComponent<StreamTestCopies>()) {
			scene->AddContextComponent<StreamTestCopies>();
		}
		auto& copies = scene->GetContextComponent<StreamTestCopies>();

		std::filesystem::path root = FileSystem::PathManager::GetAliasedPath("ASSET_DIR") / "StreamTest";
		auto cube = Core::AssetManager2::Load<Graphics::Mesh>("assets://test_mesh.json");
		std::vector<std::string> spawned;
		for (uint32_t n = 0; n < count; n++) {
			std::string name = std::format("TestTex_{}_{:02}", args[0], copies.nextCopy);
			if (!std::filesystem::exists(root / name)) {
				break;
			}
			uint32_t slot = copies.nextCopy++;

			std::vector<Core::AssetRef<Graphics::Material>> materials;
			materials.reserve(s_MaterialsPerCopy);
			for (uint32_t i = 0; i < s_MaterialsPerCopy; i++) {
				materials.emplace_back(Core::AssetManager2::Load<Graphics::Material>(std::format("assets://StreamTest/{}/materials/TestTex_Mat_{:02}.json", name, i).c_str()));
			}

			glm::vec3 offset{ s_CopySpacing * static_cast<float>(1 + slot % s_CopiesPerRow), s_CopyRowSpacing * static_cast<float>(slot / s_CopiesPerRow), 0.0f };
			for (uint32_t i = 0; i < s_MaterialsPerCopy; i++) {
				auto entity = scene->CreateEntity(std::format("{}_{:02}", name, i));
				entity.AddComponent<World::Components::Entity::Rendering>(cube, materials[i], glm::vec4{ 0.0f, 0.0f, 1.0f, 1.0f });

				auto& transform = entity.GetComponents<World::Components::Entity::Transform>();
				transform.SetLocalPosition(offset + glm::vec3{ s_CubeSpacing * static_cast<float>(i % s_CubesPerRow), s_CubeSpacing * static_cast<float>(i / s_CubesPerRow), 0.0f });

				copies.entities.push_back(entity);
			}

			spawned.push_back(name);
		}

		if (spawned.empty()) {
			return std::unexpected(std::format("No unused {} copies under '{}', run stream.clear to start at copy 00 again, otherwise the TestTex_{}_NN folders are missing.", args[0], root.string(), args[0]));
		}

		return std::format("Spawned {} of {} copies ({} .. {}) on one cube per material.", spawned.size(), count, spawned.front(), spawned.back());
	}

	CORI_CONSOLE_COMMAND(StreamClear, "stream.clear", "stream.clear - destroys every copy stream.spawn made, so spawning them again streams them again, except in the same frame, where the old textures are still loaded") {
		auto scene = World::SceneManager::GetScene(s_SceneName);
		if (!scene) {
			return std::unexpected(std::format("Scene '{}' does not exist. Error: {}", s_SceneName, scene.error().what()));
		}

		uint64_t destroyed = 0;
		if (scene->HasContextComponent<StreamTestCopies>()) {
			auto& copies = scene->GetContextComponent<StreamTestCopies>();
			for (auto& entity : copies.entities) {
				scene->DestroyEntity(entity);
			}

			destroyed = copies.entities.size();
			scene->RemoveContextComponent<StreamTestCopies>();
		}

		return std::format("Destroyed {} stream test entities.", destroyed);
	}

	CORI_CONSOLE_COMMAND(StreamDropCache, "stream.dropcache", "stream.dropcache - drops the page cache of every file under assets/StreamTest") {
		std::filesystem::path root = FileSystem::PathManager::GetAliasedPath("ASSET_DIR") / "StreamTest";
		uint64_t files = 0;
		uint64_t bytes = 0;
		std::error_code error;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(root, std::filesystem::directory_options::follow_directory_symlink, error)) {
			if (!entry.is_regular_file(error)) {
				continue;
			}

			#if defined(__linux__)
			int32_t fd = Core::OpenFileRDO(entry.path(), false);
			if (fd < 0) {
				continue;
			}

			if (posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0) {
				files++;
				bytes += entry.file_size(error);
			}

			Core::FileClose(fd);
			#endif
		}

		if (files == 0) {
			return std::unexpected(std::format("No file under '{}' could be dropped from the page cache.", root.string()));
		}

		return std::format("Dropped the page cache of {} files ({:.2f} GiB of files).", files, static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
	}
}
