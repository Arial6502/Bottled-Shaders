#include "AmdRuntime.h"

#include "Buffer.h"
#include "Features/Upscaling.h"
#include "Globals.h"

#include "dlss5nr.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <string_view>
#include <thread>

namespace NeuralRenderingNGX::AmdRuntime
{
	namespace
	{
		constexpr auto kRuntimeFolder = L"Data/Shaders/NeuralRendering/Amd";
		constexpr auto kRuntimeDll = L"dlss5nr_runtime.dll";

		struct Api
		{
			decltype(&dlss5nr_create) create = nullptr;
			decltype(&dlss5nr_default_settings) defaultSettings = nullptr;
			decltype(&dlss5nr_set_settings) setSettings = nullptr;
			decltype(&dlss5nr_process_queue) processQueue = nullptr;
			decltype(&dlss5nr_present) present = nullptr;
			decltype(&dlss5nr_get_status) getStatus = nullptr;
		};

		Api api;
		// Never destroyed: the network's modules cannot be unloaded, and at process exit its threads are already gone.
		dlss5nr_context* context = nullptr;
		ID3D12CommandQueue* submitQueue = nullptr;
		std::int32_t loggedState = -1;
		/// Whether the network ran on the previous frame, so a frame without it is a skip rather than a (re)load.
		bool previousFrameEvaluated = false;

		/// Longest the render thread waits for the runtime to take a frame it skipped.
		constexpr auto kSkipRetryBudget = std::chrono::milliseconds(20);

		void Log(void*, int level, const char* message)
		{
			// "linear ..." traces every step of the first frames.
			if (level == DLSS5NR_LOG_ERROR)
				logger::error("[DLSSNR AMD] {}", message);
			else if (level == 1)
				logger::warn("[DLSSNR AMD] {}", message);
			else if (!std::string_view(message).starts_with("linear "))
				logger::info("[DLSSNR AMD] {}", message);
		}

		std::filesystem::path runtimeFolder;

		/**
		 * @brief The runtime's stand-in for an NVIDIA driver library, or null for any other library.
		 *
		 * The network looks its driver libraries up by bare name, which returns whichever copy the process loaded
		 * first. With an NVIDIA card also installed, Streamline has already loaded the real nvapi64.dll and the
		 * network would refuse to run on that card's architecture.
		 */
		HMODULE StandInFor(const wchar_t* name)
		{
			if (!name)
				return nullptr;
			const auto file = std::filesystem::path(name).filename();
			for (const auto* standIn : { L"nvapi64.dll", L"nvcuda.dll" })
				if (_wcsicmp(file.c_str(), standIn) == 0)
					return LoadLibraryExW((runtimeFolder / L"zluda" / standIn).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			return nullptr;
		}

		HMODULE WINAPI NetworkLoadLibraryW(LPCWSTR name)
		{
			const HMODULE standIn = StandInFor(name);
			return standIn ? standIn : LoadLibraryW(name);
		}

		HMODULE WINAPI NetworkLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
		{
			const HMODULE standIn = StandInFor(name);
			return standIn ? standIn : LoadLibraryExW(name, file, flags);
		}

		HMODULE WINAPI NetworkGetModuleHandleW(LPCWSTR name)
		{
			const HMODULE standIn = StandInFor(name);
			return standIn ? standIn : GetModuleHandleW(name);
		}

		BOOL WINAPI NetworkGetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE* module)
		{
			// With this flag the name is an address inside the module.
			const HMODULE standIn = (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) ? nullptr : StandInFor(name);
			if (!standIn)
				return GetModuleHandleExW(flags, name, module);
			*module = standIn;
			return TRUE;
		}

		/** @brief Load the network's DLL ahead of the runtime and make it find the stand-ins. */
		bool LoadNetwork(std::string& detail)
		{
			const HMODULE network = LoadLibraryExW((runtimeFolder / L"nvngx_dlssnr.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!network) {
				detail = std::format("nvngx_dlssnr.dll could not be loaded (Windows error {})", GetLastError());
				return false;
			}
			const auto redirect = [&](const char* function, auto* replacement) {
				auto** slot = static_cast<void**>(SKSE::GetIATPtr(reinterpret_cast<REX::W32::HMODULE>(network), "KERNEL32.dll", function));
				DWORD protection = 0;
				if (!slot || !VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) {
					detail = std::format("nvngx_dlssnr.dll's {} import could not be redirected", function);
					return false;
				}
				*slot = reinterpret_cast<void*>(replacement);
				VirtualProtect(slot, sizeof(*slot), protection, &protection);
				return true;
			};
			return redirect("LoadLibraryW", &NetworkLoadLibraryW) &&
			       redirect("LoadLibraryExW", &NetworkLoadLibraryExW) &&
			       redirect("GetModuleHandleW", &NetworkGetModuleHandleW) &&
			       redirect("GetModuleHandleExW", &NetworkGetModuleHandleExW);
		}

		bool LoadApi(std::string& detail)
		{
			// The network refuses GPUs older than Blackwell (0x1B0); this is what the stand-in NVAPI reports to it.
			SetEnvironmentVariableW(L"DLSS5NR_ARCH_NEURAL", L"0x1B0");
			// The runtime's stall watchdog suspends every thread of the process to log its stack once frames stop, which
			// loading screens and menus do routinely.
			SetEnvironmentVariableW(L"DLSS5NR_STALL_MS", L"2000000000");

			const HMODULE module = LoadLibraryExW((runtimeFolder / kRuntimeDll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module) {
				detail = std::format("dlss5nr_runtime.dll could not be loaded (Windows error {})", GetLastError());
				return false;
			}
			const auto resolve = [&](auto& function, const char* name) {
				function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
				if (!function)
					detail = std::format("dlss5nr_runtime.dll does not export {}", name);
				return function != nullptr;
			};
			return resolve(api.create, "dlss5nr_create") &&
			       resolve(api.defaultSettings, "dlss5nr_default_settings") &&
			       resolve(api.setSettings, "dlss5nr_set_settings") &&
			       resolve(api.processQueue, "dlss5nr_process_queue") &&
			       resolve(api.present, "dlss5nr_present") &&
			       resolve(api.getStatus, "dlss5nr_get_status");
		}

		void ApplyTuning(const Tuning& tuning)
		{
			dlss5nr_settings settings{};
			api.defaultSettings(&settings);
			settings.style = static_cast<std::int32_t>(tuning.style);
			settings.intensity = tuning.intensity;
			settings.local_tone = tuning.localToneStrength;
			settings.local_structure = tuning.localStructureStrength;
			settings.skin_structure = tuning.skinStructureStrength;
			settings.network_preset = static_cast<std::int32_t>(tuning.network);
			// EncodeColorCS already produced the network's display-referred input, and DecodeColorCS blends the
			// answer into the frame, so the runtime must neither tone-map nor compose.
			settings.encoding = DLSS5NR_ENCODING_DISPLAY;
			settings.composition = DLSS5NR_COMPOSITION_REPLACE;
			api.setSettings(context, &settings);
		}
	}

	bool IsSupported()
	{
		static bool resolved = false;
		static bool supported = false;
		if (!resolved && globals::d3d::device) {
			resolved = true;
			std::error_code error;
			supported = Upscaling::fidelityFX.IsAmdAdapterDetected() &&
			            std::filesystem::exists(std::filesystem::path(kRuntimeFolder) / kRuntimeDll, error);
			if (supported)
				logger::info("[DLSSNR AMD] Runtime found; Neural Rendering is available with FSR");
		}
		return supported;
	}

	void SetQueue(ID3D12CommandQueue* queue) { submitQueue = queue; }

	bool Initialize(ID3D12Device* device, std::string& detail)
	{
		if (context)
			return true;
		std::error_code error;
		runtimeFolder = std::filesystem::absolute(kRuntimeFolder, error).make_preferred();
		if (error || !LoadApi(detail) || !LoadNetwork(detail))
			return false;

		dlss5nr_create_info info{};
		info.struct_size = sizeof(info);
		info.device = device;
		info.runtime_dir = runtimeFolder.c_str();
		info.log = &Log;
		if (const int result = api.create(&info, &context); result != 0) {
			context = nullptr;
			detail = std::format("dlss5nr_create returned {}", result);
			return false;
		}
		return true;
	}

	bool Execute(ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motionVectors, ID3D12Resource* output,
		std::uint32_t colorWidth, std::uint32_t colorHeight, std::uint32_t guideWidth, std::uint32_t guideHeight,
		float motionVectorScaleX, float motionVectorScaleY, const Tuning& tuning, bool reset, bool depthInverted,
		std::string& detail)
	{
		if (!context || !submitQueue) {
			detail = "the AMD runtime is not initialized";
			return false;
		}

		dlss5nr_status status{};
		status.struct_size = sizeof(status);
		api.getStatus(context, &status);
		if (status.state != loggedState) {
			loggedState = status.state;
			logger::info("[DLSSNR AMD] State {}: {}", status.state, status.message);
		}
		if (status.state == DLSS5NR_STATE_FAILED) {
			detail = status.message;
			return false;
		}

		ApplyTuning(tuning);

		dlss5nr_frame frame{};
		frame.struct_size = sizeof(frame);
		frame.input = color;
		frame.input_state = D3D12_RESOURCE_STATE_COMMON;
		frame.output = output;
		frame.output_state = D3D12_RESOURCE_STATE_COMMON;
		frame.width = colorWidth;
		frame.height = colorHeight;
		frame.depth = depth;
		frame.depth_state = D3D12_RESOURCE_STATE_COMMON;
		frame.motion = motionVectors;
		frame.motion_state = D3D12_RESOURCE_STATE_COMMON;
		frame.depth_width = frame.motion_width = guideWidth;
		frame.depth_height = frame.motion_height = guideHeight;
		frame.motion_scale_x = motionVectorScaleX;
		frame.motion_scale_y = motionVectorScaleY;
		frame.depth_inverted = depthInverted;
		frame.pre_exposure = 1.0f;
		frame.reset = reset;
		int result = api.processQueue(context, submitQueue, &frame);
		const auto evaluated = [&] {
			const auto resultsBefore = status.results;
			api.getStatus(context, &status);
			return status.results != resultsBefore;
		};
		bool frameEvaluated = result == 0 && evaluated();
		// The runtime copies a frame through untouched when it arrives while the previous one is still being handed to
		// the GPU, which flashes the unenhanced image. Submit the same frame again until it is taken.
		if (previousFrameEvaluated) {
			const auto deadline = std::chrono::steady_clock::now() + kSkipRetryBudget;
			while (result == 0 && !frameEvaluated && std::chrono::steady_clock::now() < deadline) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				result = api.processQueue(context, submitQueue, &frame);
				frameEvaluated = result == 0 && evaluated();
			}
		}
		previousFrameEvaluated = frameEvaluated;
		// Advances the runtime's frame counter, which its temporal history needs to see consecutive evaluations.
		api.present(context, submitQueue);
		if (result != 0) {
			detail = std::format("dlss5nr_process_queue returned {}", result);
			return false;
		}
		return true;
	}

	Texture2D* UpscaledFrame(ID3D11Texture2D* main)
	{
		static Texture2D* frame = nullptr;
		if (!main)
			return nullptr;
		if (!frame || frame->resource.get() != main) {
			delete frame;
			// Texture2D takes over a reference.
			main->AddRef();
			frame = new Texture2D(main);
		}
		return frame;
	}
}
