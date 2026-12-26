#pragma once
#include "Core/Console/CVar.hpp"

namespace Cori {
	namespace Graphics {
		struct RendererSettings {
			static constexpr std::string_view s_Category{ "r" };

			[[=CVar::Desc{"Enables or disables wireframe mode"}]] [[=CVar::Cheat]]
			bool Wireframe{ false };

			[[=CVar::Desc{"Sets the line width for wireframe mode"}]] [[=CVar::Cheat]]
			[[=CVar::Range{0.1, 5.0}]] [[=CVar::Archive]]
			float WireframeLineWidth{ 1.0f };

			[[=CVar::Desc{"Freezes frustum culling"}]] [[=CVar::Cheat]]
			bool FreezeCulling{ false };

			[[=CVar::Desc{"Disables frustum culling"}]] [[=CVar::Cheat]]
			bool DisableCulling{ false };

			[[=CVar::Desc{"Draws the mesh space AABB of every render object as a wireframe box"}]]
			bool DrawAABBs{ false };
		};

		struct RendererConfig {
			static constexpr std::string_view s_Category{ "rc" };
			static constexpr Core::ApplyTier s_Tier{ Core::ApplyTier::eRestart };

			[[=CVar::Desc{"Vulkan validation layers, read while the instance is being created"}]] [[=CVar::Archive]]
			bool ValidationLayers{ CORI_DEBUG_BOOL };

			[[=CVar::Desc{"SCHED_FIFO priority the render thread takes when it starts, 0 keeps the normal scheduler"}]] [[=CVar::Archive]]
			[[=CVar::Range{ 0, 98 }]]
			uint32_t RenderThreadFifo{ 0 };

			[[=CVar::Desc{"Starts the editor window borderless instead of resizable"}]] [[=CVar::Archive]]
			bool StartBorderless{ false };
		};

		enum class TextureStreamingType {
			eDecodeThenStaging,
			eHostImageCopy,
			eGpuDecompress
		};

		//this is ugly af
		//TODO: add support for bits + flags enums (like vk ones)
		enum class FrameUsagePresets {
			eNone,
			eDram,
			ePCIeLink,
			eDramAndPCIe
		};

		struct GraphicsMemorySettings {
			static constexpr std::string_view s_Category{ "gms" };

			[[=CVar::Desc{"Specifies if everything that is held during eDram frame usage is also held during the game update. Only stream.sim raises it for now."}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool HoldGameUpdate{ false };
		};

		struct GraphicsMemoryConfig {
			static constexpr std::string_view s_Category{ "gmc" };
			static constexpr Core::ApplyTier s_Tier{ Core::ApplyTier::eRestart };

			[[=CVar::Desc{"Forces vulkan upload arena to use staging instead of BAR."}]] [[=CVar::Archive]]
			bool ForceStagingUploadArenaMode{ false };

			[[=CVar::Desc{"Enables or disabled waiting for frame "}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool PauseForASsetReaderReap{ true };

			[[=CVar::Desc{"Enables or disabled buffer prefaulting for DirectReadBuffer during frame pause"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool PauseForDRB{ true };

			[[=CVar::Desc{"Force disables io_uring for AssetReader"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool AssetReaderDisableRing{ false };

			//FIXME: add something like [[=CVar::Multiple{4}]], this will break if value % 4 != 0

			[[=CVar::Desc{"Specifies maximum size of one submit read request used for io_uring in asset streaming. Applies to each ring instance"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			uint32_t IoUringRequestKiB{ 512 };

			[[=CVar::Desc{"Specifies ring depth used for io_uring in asset streaming. Applies to each ring instance"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 1, 16 }]]
			uint32_t IoUringDepth{ 4 };

			[[=CVar::Desc{"Specifies how much bytes can be in flight across all io rings, separate limit from IoUringRequestKiB and IoUringDepth."}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			uint32_t IoUringMaxInFlightKiB{ 32768 };

			[[=CVar::Desc{"Specifies the prefered texture streaming path"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			TextureStreamingType TextureStreamingMode{ TextureStreamingType::eHostImageCopy };

			[[=CVar::Desc{"Force disabled direct DMA into staging"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool StreamingLineDisableDirectDMA{ false };

			[[=CVar::Desc{"Specified during what frame usage host copies are paused (submitting stops). eDram is ignored"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			FrameUsagePresets HostImageCopy_CopyHoldMode{ FrameUsagePresets::ePCIeLink };

			[[=CVar::Desc{"Specifies during what frame usage decode is paused. eDramAndPCIe and ePCIeLink are ignored"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			FrameUsagePresets DecodeHoldMode{ FrameUsagePresets::eNone };

			[[=CVar::Desc{"Specifies during what frame usage AssetIO is held. Applies both to async and sync io. eDramAndPCIe and ePCIeLink are ignored"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			FrameUsagePresets IoHoldMode{ FrameUsagePresets::eNone };

			[[=CVar::Desc{"How much chunks are allowed to be decoded ahead"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 1, 128 }]]
			uint32_t DecodeAhead{ 4 };

			[[=CVar::Desc{"Sets the minimum amount of chunks that should be decoded to issue a host copy command"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 1, 128 }]]
			uint32_t MinHostCopyRequest{ 2 };

			[[=CVar::Desc{"Maximum ammount of host image copy calls in flight"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 1, 16 }]]
			uint32_t HostCopyConcurrency{ 2 };

			//also needs multiple of 4
			[[=CVar::Desc{"Specifies the strip size for sync asset io reads"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 512, 16384 }]]
			uint32_t SyncIOReadStripKiB{ 8192 };

			[[=CVar::Desc{"Specifies the size of one memory block in the texture memory pool"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 16, 2048 }]]
			uint64_t TextueMemoryPoolBlockSizeMiB{ 256 };

			[[=CVar::Desc{"Specifies total size of the texture memory pool"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 64, 32768 }]]
			uint64_t TextueMemoryPoolTotalSizeMiB{ 3584 };

			[[=CVar::Desc{"Specifies the size of staging buffer in the streaming line"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 8, 512 }]]
			uint32_t LineStagingSizeMiB{ 64 };

			[[=CVar::Desc{"Specifies how long the transfer of one submit on the streaming line should take, this limits how much uploads go into it"}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			[[=CVar::Range{ 50, 2000 }]]
			uint32_t StreamingLineTargetUs{ 300 };

			[[=CVar::Desc{"Specifies during what frame usage submit of new chunk on the streaming line is held."}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			FrameUsagePresets StreamingLineSubmitHoldMode{ FrameUsagePresets::eDramAndPCIe };

			[[=CVar::Desc{"Specifies during what frame usage copies into staging buffer of streaming line are held."}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			FrameUsagePresets StreamingLineCopyToStagingHoldMode{ FrameUsagePresets::eNone };

			[[=CVar::Desc{"When set to true, only pumps the io_uring when there are no data to decode, when off pumps every iteration."}]] [[=CVar::Cheat]] [[=CVar::Archive]]
			bool LazyTextureReadSubmits{ false };
		};

		struct GPUBurnSettings {
			static constexpr std::string_view s_Category{ "burn" };

			[[=CVar::Desc{"Length of a compute dispatch at the start of every frame given as a frame rate, it lasts 1000 / TargetFps ms, 0 turns it off"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 0.0, 100000.0 }]]
			float TargetFps{ 0.0f };

			[[=CVar::Desc{"Workgroups of the burn dispatch, a few make a long low occupancy dispatch that leaves most of the GPU to other work"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 1, 4096 }]]
			uint32_t Groups{ 4096 };

			[[=CVar::Desc{"Stops adjusting the dispatch to TargetFps, so every frame gets the same amount of GPU work from then on"}]] [[=CVar::Cheat]]
			bool Freeze{ false };
		};

		struct ContainerLoadSettings {
			static constexpr std::string_view s_Category{ "load" };

			[[=CVar::Desc{"KiB of container elements the render thread changes every frame before the gathers, 0 turns the container load off"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 0, 16384 }]]
			uint32_t KiB{ 0 };

			[[=CVar::Desc{"Percent of a container's elements that change, one changed element at a random spot in every 100 / density"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 5, 100 }]]
			uint32_t Density{ 25 };

			[[=CVar::Desc{"Puts the whole load into the 16, 64, 112 or 256 B container, 0 splits it over all four"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 0, 256 }]]
			uint32_t ElementBytes{ 0 };

			[[=CVar::Desc{"MiB a container spans, every frame writes the next part of it so the writes and the gathers touch cold lines"}]] [[=CVar::Cheat]]
			[[=CVar::Range{ 0, 2048 }]]
			uint32_t SpanMiB{ 0 };

			[[=CVar::Desc{"Writes the changed elements in a shuffled order the prefetcher cannot follow"}]] [[=CVar::Cheat]]
			bool Shuffle{ false };

			bool operator==(const ContainerLoadSettings& other) const = default;
		};

		struct FrameSettings {
			RendererSettings r{};
			GraphicsMemorySettings gms{};
			GPUBurnSettings burn{};
			ContainerLoadSettings load{};
		};

		CORI_SETTINGS(RendererSettings, g_RendererSettings);
		CORI_SETTINGS(RendererConfig, g_RendererConfig);
		CORI_SETTINGS(GraphicsMemoryConfig, g_GraphicsMemoryConfig);
		CORI_SETTINGS(GraphicsMemorySettings, g_GraphicsMemorySettings);
		CORI_SETTINGS(GPUBurnSettings, g_GPUBurnSettings);
		CORI_SETTINGS(ContainerLoadSettings, g_ContainerLoadSettings);
	}
}
