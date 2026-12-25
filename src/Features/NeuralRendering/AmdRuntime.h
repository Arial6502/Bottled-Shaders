#pragma once

#include "Runtime.h"

#include <d3d11.h>
#include <d3d12.h>

#include <cstdint>
#include <string>

class Texture2D;

/**
 * @brief Runs Feature 18 on AMD GPUs through RedDukeDev/dlss5-nr-amd-custom (dlss5nr_runtime.dll).
 *
 * Active only on an AMD adapter with that project's dlss5nr folder installed as Shaders/NeuralRendering/Amd.
 * Everywhere else IsSupported() is false and Neural Rendering keeps using NVIDIA's NGX path.
 */
namespace NeuralRenderingNGX::AmdRuntime
{
	/** @brief Whether this GPU uses the AMD runtime and its files are installed. Cached after the first answer. */
	bool IsSupported();

	/**
	 * @brief Set the queue Execute() submits to.
	 * @param queue D3D12Interop's queue; it must outlive the runtime.
	 */
	void SetQueue(ID3D12CommandQueue* queue);

	/**
	 * @brief Load the runtime and start loading the network on its own thread.
	 * @param detail Receives the reason on failure.
	 */
	bool Initialize(ID3D12Device* device, std::string& detail);

	/**
	 * @brief Run the network on a frame and write its unblended answer to @p output.
	 *
	 * Submits its own command lists to the queue, ahead of any list the caller is still recording, so every
	 * resource must be in D3D12_RESOURCE_STATE_COMMON on the queue; they are returned to it. While the network
	 * is loading or resizing, @p output receives a copy of @p color.
	 *
	 * @param detail Receives the reason on failure.
	 */
	bool Execute(ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motionVectors, ID3D12Resource* output,
		std::uint32_t colorWidth, std::uint32_t colorHeight, std::uint32_t guideWidth, std::uint32_t guideHeight,
		float motionVectorScaleX, float motionVectorScaleY, const Tuning& tuning, bool reset, bool depthInverted,
		std::string& detail);

	/**
	 * @brief Wrap the game's main target for After Upscaling. FSR resolves into it in place, where DLSS has a
	 * texture of its own.
	 */
	Texture2D* UpscaledFrame(ID3D11Texture2D* main);
}
