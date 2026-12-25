#pragma once

#include <d3d12.h>
#include <filesystem>

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <FidelityFX/framegeneration/include/ffx_framegeneration.hpp>

/**
 * @brief Runs AMD's FSR 4 (ML) frame generation on RDNA3, which AMD only enables on RDNA4.
 *
 * Active only when the payload built by tools/rdna3-framegen/build_pack.py is installed in
 * Shaders/Upscaling/FidelityFX/Rdna3. Without it, or on any other GPU, both functions behave like the stock path.
 */
namespace Rdna3FrameGen
{
	/**
	 * @brief Picks the frame generation provider DLL to load.
	 * @param a_stockPath Provider shipped with the feature; returned when the RDNA3 payload is missing or unusable.
	 */
	std::filesystem::path SelectProvider(const std::filesystem::path& a_stockPath);

	/**
	 * @brief Creates the frame generation context, using the ML provider on RDNA3 when the payload allows it.
	 * Falls back to the provider AMD selects for the GPU (FSR 3.1 on RDNA3) if any part of the ML path fails.
	 */
	ffx::ReturnCode CreateContext(ffx::Context& a_context, ffx::CreateContextDescFrameGeneration& a_createDesc, ffx::CreateBackendDX12Desc& a_backendDesc);
}
