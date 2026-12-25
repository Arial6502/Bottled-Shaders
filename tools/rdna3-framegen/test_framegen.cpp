// Runs src/Features/Upscaling/FidelityFX/Rdna3FrameGen.cpp outside the game, set up like CS's DX12 swap chain: a panning
// scene with exact motion vectors goes through the frame generation swap chain, and each generated frame is compared
// with the true halfway image. Build and run with run_test.ps1.
//
// Usage: test_framegen <FidelityFX folder> <ml|stock> [width height]

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "../../src/Features/Upscaling/FidelityFX/Rdna3FrameGen.cpp"

#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.hpp>
#include <dxgi1_6.h>

ffxFunctions ffxModule;

namespace
{
	constexpr int kFrames = 40;
	constexpr int kWarmupFrames = 10;
	constexpr int kPan = 12;  // pixels per frame; even, so the halfway image is exact
	constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R10G10B10A2_UNORM;

	UINT width = 1920, height = 1080;
	winrt::com_ptr<ID3D12Device> device;
	winrt::com_ptr<ID3D12Resource> readback, timestamps;
	winrt::com_ptr<ID3D12QueryHeap> queries;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	ffx::Context frameGen{};
	std::atomic<int> generated = 0;

	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			std::printf("FAIL: %s (device removed reason %#lx)\n", a_what, device ? device->GetDeviceRemovedReason() : 0ul);
			std::exit(1);
		}
	}
	void Check(HRESULT a_result, const char* a_what) { Check(SUCCEEDED(a_result), a_what); }

	// Detailed, non-repeating content in [0, 1023]; x is continuous scene space.
	uint32_t Scene(int x, int y, int channel)
	{
		const float fx = static_cast<float>(x), fy = static_cast<float>(y), c = static_cast<float>(channel);
		const float waves = std::sin(fx * 0.071f + c) * std::cos(fy * 0.053f - c) + std::sin((fx + fy * 1.7f) * 0.013f + c * 2.0f);
		const uint32_t cell = static_cast<uint32_t>((x >> 5) * 73856093 ^ (y >> 5) * 19349663);
		const float block = static_cast<float>((cell * 2654435761u) >> 24) / 255.0f;
		return static_cast<uint32_t>(std::clamp(0.5f + 0.15f * waves + 0.35f * (block - 0.5f), 0.0f, 1.0f) * 1023.0f);
	}
	uint32_t Pixel(int x, int y) { return Scene(x, y, 0) | Scene(x, y, 1) << 10 | Scene(x, y, 2) << 20 | 3u << 30; }

	winrt::com_ptr<ID3D12Resource> MakeBuffer(D3D12_HEAP_TYPE a_type, UINT64 a_size, D3D12_RESOURCE_STATES a_state)
	{
		const CD3DX12_HEAP_PROPERTIES heap(a_type);
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(a_size);
		winrt::com_ptr<ID3D12Resource> buffer;
		Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, a_state, nullptr, IID_PPV_ARGS(buffer.put())), "create buffer");
		return buffer;
	}

	winrt::com_ptr<ID3D12Resource> MakeTexture(DXGI_FORMAT a_format)
	{
		const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(a_format, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		winrt::com_ptr<ID3D12Resource> texture;
		Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.put())), "create texture");
		return texture;
	}

	ffxReturnCode_t OnGenerate(ffxDispatchDescFrameGeneration* a_params, void*)
	{
		a_params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
		const auto list = static_cast<ID3D12GraphicsCommandList*>(a_params->commandList);
		list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
		const auto result = ffxModule.Dispatch(&frameGen, &a_params->header);
		list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
		list->ResolveQueryData(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, timestamps.get(), 0);

		const auto output = static_cast<ID3D12Resource*>(a_params->outputs[0].resource);
		const auto toCopy = CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		const auto toUav = CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		const CD3DX12_TEXTURE_COPY_LOCATION source(output, 0), target(readback.get(), footprint);
		list->ResourceBarrier(1, &toCopy);
		list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
		list->ResourceBarrier(1, &toUav);
		if (result == FFX_API_RETURN_OK)
			++generated;
		return result;
	}

	// PSNR of the last generated frame against the scene panned to a_offset, ignoring the borders where content enters.
	double Psnr(int a_offset)
	{
		uint8_t* data = nullptr;
		Check(readback->Map(0, nullptr, reinterpret_cast<void**>(&data)), "map readback");
		double error = 0.0;
		uint64_t count = 0;
		for (UINT y = 64; y < height - 64; y += 2) {
			const auto row = reinterpret_cast<const uint32_t*>(data + footprint.Offset + y * footprint.Footprint.RowPitch);
			for (UINT x = 64; x < width - 64; x += 2)
				for (int c = 0; c < 3; ++c, ++count) {
					const double d = static_cast<double>((row[x] >> (10 * c)) & 1023) - Scene(static_cast<int>(x) + a_offset, static_cast<int>(y), c);
					error += d * d;
				}
		}
		readback->Unmap(0, nullptr);
		return error == 0.0 ? 99.0 : 10.0 * std::log10(1023.0 * 1023.0 * static_cast<double>(count) / error);
	}

	HMODULE Load(const std::filesystem::path& a_path)
	{
		const auto module = LoadLibraryExW(a_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		Check(module != nullptr, a_path.string().c_str());
		return module;
	}

	std::string ProviderName(ffx::Context& a_context)
	{
		ffxQueryGetProviderVersion query{};
		query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		return ffxModule.Query(&a_context, &query.header) == FFX_API_RETURN_OK && query.versionName ? query.versionName : "unknown";
	}
}

int main(int a_argc, char** a_argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	if (a_argc != 3 && a_argc != 5)
		return std::printf("usage: test_framegen <FidelityFX folder> <ml|stock> [width height]\n"), 2;
	const auto directory = std::filesystem::absolute(a_argv[1]);
	const bool expectMl = std::string_view(a_argv[2]) == "ml";
	if (a_argc == 5) {
		width = std::atoi(a_argv[3]);
		height = std::atoi(a_argv[4]);
	}

	const auto stock = directory / "amd_fidelityfx_framegeneration_dx12.dll";
	Load(expectMl ? Rdna3FrameGen::SelectProvider(stock) : stock);
	ffxLoadFunctions(&ffxModule, Load(directory / "amd_fidelityfx_loader_dx12.dll"));

	winrt::com_ptr<IDXGIFactory6> factory;
	winrt::com_ptr<IDXGIAdapter1> adapter;
	Check(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())), "create factory");
	DXGI_ADAPTER_DESC1 adapterDesc{};
	for (UINT i = 0; adapterDesc.VendorId != 0x1002; ++i) {
		adapter = nullptr;
		Check(factory->EnumAdapters1(i, adapter.put()), "find an AMD GPU");
		adapter->GetDesc1(&adapterDesc);
	}
	Check(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())), "create device");

	const D3D12_COMMAND_QUEUE_DESC queueDesc{ D3D12_COMMAND_LIST_TYPE_DIRECT };
	winrt::com_ptr<ID3D12CommandQueue> queue;
	Check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())), "create queue");

	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = DefWindowProcW;
	windowClass.lpszClassName = L"FrameGenTest";
	RegisterClassW(&windowClass);
	const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, windowClass.lpszClassName, L"Frame generation test", WS_POPUP, 0, 0, width, height, nullptr, nullptr, nullptr, nullptr);
	ShowWindow(window, SW_SHOWNOACTIVATE);

	DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
	swapChainDesc.Width = width;
	swapChainDesc.Height = height;
	swapChainDesc.Format = kFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.BufferCount = 2;
	swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swapChainDesc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	IDXGISwapChain4* swapChain = nullptr;
	ffx::Context swapChainContext{};
	ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 createSwapChain{};
	createSwapChain.swapchain = &swapChain;
	createSwapChain.hwnd = window;
	createSwapChain.desc = &swapChainDesc;
	createSwapChain.dxgiFactory = factory.get();
	createSwapChain.gameQueue = queue.get();
	Check(ffx::CreateContext(swapChainContext, nullptr, createSwapChain) == ffx::ReturnCode::Ok, "create swap chain context");

	ffx::CreateContextDescFrameGeneration createFrameGen{};
	createFrameGen.displaySize = { width, height };
	createFrameGen.maxRenderSize = createFrameGen.displaySize;
	createFrameGen.flags = FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
	createFrameGen.backBufferFormat = ffxApiGetSurfaceFormatDX12(kFormat);
	ffx::CreateBackendDX12Desc backend{};
	backend.device = device.get();
	const auto start = std::chrono::steady_clock::now();
	Check(Rdna3FrameGen::CreateContext(frameGen, createFrameGen, backend) == ffx::ReturnCode::Ok, "create frame generation context");
	const std::chrono::duration<double, std::milli> createTime = std::chrono::steady_clock::now() - start;
	const auto provider = ProviderName(frameGen);

	const auto textureDesc = CD3DX12_RESOURCE_DESC::Tex2D(kFormat, width, height, 1, 1);
	UINT64 textureSize = 0;
	device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &textureSize);
	readback = MakeBuffer(D3D12_HEAP_TYPE_READBACK, textureSize, D3D12_RESOURCE_STATE_COPY_DEST);
	timestamps = MakeBuffer(D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
	const D3D12_QUERY_HEAP_DESC queryDesc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 };
	Check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(queries.put())), "create queries");

	const auto depth = MakeTexture(DXGI_FORMAT_R32_FLOAT);
	const auto motion = MakeTexture(DXGI_FORMAT_R16G16_FLOAT);
	winrt::com_ptr<ID3D12DescriptorHeap> gpuHeap, cpuHeap;
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 };
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(cpuHeap.put())), "create descriptors");
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(gpuHeap.put())), "create descriptors");

	winrt::com_ptr<ID3D12CommandAllocator> allocator;
	winrt::com_ptr<ID3D12GraphicsCommandList> list;
	winrt::com_ptr<ID3D12Fence> fence;
	Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())), "create allocator");
	Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(list.put())), "create command list");
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())), "create fence");
	UINT64 fenceValue = 0;
	const auto submit = [&] {
		Check(list->Close(), "close command list");
		ID3D12CommandList* lists[]{ list.get() };
		queue->ExecuteCommandLists(1, lists);
		queue->Signal(fence.get(), ++fenceValue);
		fence->SetEventOnCompletion(fenceValue, nullptr);
		allocator->Reset();
		list->Reset(allocator.get(), nullptr);
	};

	// The camera pans right: content moves left, and motion vectors point to the previous position in UV units.
	const auto clear = [&](ID3D12Resource* a_texture, UINT a_index, const float (&a_value)[4]) {
		const UINT step = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
		const CD3DX12_CPU_DESCRIPTOR_HANDLE visible(gpuHeap->GetCPUDescriptorHandleForHeapStart(), a_index, step), cpu(cpuHeap->GetCPUDescriptorHandleForHeapStart(), a_index, step);
		device->CreateUnorderedAccessView(a_texture, nullptr, nullptr, visible);
		device->CreateUnorderedAccessView(a_texture, nullptr, nullptr, cpu);
		const auto toUav = CD3DX12_RESOURCE_BARRIER::Transition(a_texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(a_texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		list->ResourceBarrier(1, &toUav);
		list->ClearUnorderedAccessViewFloat(CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuHeap->GetGPUDescriptorHandleForHeapStart(), a_index, step), cpu, a_texture, a_value, 0, nullptr);
		list->ResourceBarrier(1, &toRead);
	};
	ID3D12DescriptorHeap* heaps[]{ gpuHeap.get() };
	list->SetDescriptorHeaps(1, heaps);
	clear(depth.get(), 0, { 0.99f, 0.0f, 0.0f, 0.0f });
	clear(motion.get(), 1, { static_cast<float>(kPan) / static_cast<float>(width), 0.0f, 0.0f, 0.0f });
	submit();

	// One wide image; every frame copies a window of it.
	const UINT sceneWidth = width + kPan * kFrames;
	const auto sceneDesc = CD3DX12_RESOURCE_DESC::Tex2D(kFormat, sceneWidth, height, 1, 1);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT sceneFootprint{};
	UINT64 sceneSize = 0;
	device->GetCopyableFootprints(&sceneDesc, 0, 1, 0, &sceneFootprint, nullptr, nullptr, &sceneSize);
	const auto scene = MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, sceneSize, D3D12_RESOURCE_STATE_GENERIC_READ);
	uint8_t* sceneData = nullptr;
	Check(scene->Map(0, nullptr, reinterpret_cast<void**>(&sceneData)), "map scene");
	for (UINT y = 0; y < height; ++y) {
		const auto row = reinterpret_cast<uint32_t*>(sceneData + y * sceneFootprint.Footprint.RowPitch);
		for (UINT x = 0; x < sceneWidth; ++x)
			row[x] = Pixel(static_cast<int>(x), static_cast<int>(y));
	}
	scene->Unmap(0, nullptr);

	UINT64 frequency = 0;
	queue->GetTimestampFrequency(&frequency);
	double gpuTime = 0.0, truth = 0.0, previous = 0.0, latest = 0.0;
	int measured = 0;
	for (int frame = 0; frame < kFrames; ++frame) {
		MSG message;
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
			DispatchMessageW(&message);

		ffx::ConfigureDescFrameGeneration configure{};
		configure.swapChain = swapChain;
		configure.frameGenerationEnabled = true;
		configure.frameGenerationCallback = OnGenerate;
		configure.allowAsyncWorkloads = true;
		configure.generationRect = { 0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height) };
		configure.frameID = static_cast<uint64_t>(frame);
		Check(ffx::Configure(frameGen, configure) == ffx::ReturnCode::Ok, "configure");

		winrt::com_ptr<ID3D12Resource> backBuffer;
		Check(swapChain->GetBuffer(swapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(backBuffer.put())), "get back buffer");
		const auto toCopy = CD3DX12_RESOURCE_BARRIER::Transition(backBuffer.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
		const auto toPresent = CD3DX12_RESOURCE_BARRIER::Transition(backBuffer.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
		const CD3DX12_TEXTURE_COPY_LOCATION target(backBuffer.get(), 0), source(scene.get(), sceneFootprint);
		const CD3DX12_BOX window2(kPan * frame, 0, kPan * frame + static_cast<LONG>(width), static_cast<LONG>(height));
		list->ResourceBarrier(1, &toCopy);
		list->CopyTextureRegion(&target, 0, 0, 0, &source, &window2);
		list->ResourceBarrier(1, &toPresent);

		ffx::DispatchDescFrameGenerationPrepare prepare{};
		prepare.commandList = list.get();
		prepare.frameID = static_cast<uint64_t>(frame);
		prepare.renderSize = { width, height };
		prepare.motionVectorScale = { static_cast<float>(width), static_cast<float>(height) };
		prepare.frameTimeDelta = 16.67f;
		prepare.cameraNear = 15.0f;
		prepare.cameraFar = 350000.0f;
		prepare.cameraFovAngleVertical = 1.0f;
		prepare.viewSpaceToMetersFactor = 0.01428222656f;
		prepare.depth = ffxApiGetResourceDX12(depth.get());
		prepare.motionVectors = ffxApiGetResourceDX12(motion.get());
		ffx::DispatchDescFrameGenerationPrepareCameraInfo camera{};
		camera.cameraRight[0] = camera.cameraUp[1] = camera.cameraForward[2] = 1.0f;
		Check(ffx::Dispatch(frameGen, prepare, camera) == ffx::ReturnCode::Ok, "dispatch prepare");
		submit();

		Check(swapChain->Present(0, DXGI_PRESENT_ALLOW_TEARING), "present");
		ffx::DispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
		Check(ffx::Dispatch(swapChainContext, wait) == ffx::ReturnCode::Ok, "wait for presents");

		if (frame >= kWarmupFrames) {
			UINT64* ticks = nullptr;
			Check(timestamps->Map(0, nullptr, reinterpret_cast<void**>(&ticks)), "map timestamps");
			gpuTime += static_cast<double>(ticks[1] - ticks[0]) * 1000.0 / static_cast<double>(frequency);
			timestamps->Unmap(0, nullptr);
			++measured;
			if (frame % 10 == 9) {
				truth += Psnr(kPan * frame - kPan / 2);
				previous += Psnr(kPan * (frame - 1));
				latest += Psnr(kPan * frame);
			}
		}
	}

	constexpr double kSamples = (kFrames - kWarmupFrames) / 10;
	truth /= kSamples;
	previous /= kSamples;
	latest /= kSamples;
	std::printf("%ls %ux%u | provider '%s' | created in %.0f ms | %d generated | %.2f ms GPU | PSNR vs halfway %.1f dB (previous %.1f, current %.1f)\n",
		adapterDesc.Description, width, height, provider.c_str(), createTime.count(), generated.load(), gpuTime / measured, truth, previous, latest);
	Check(device->GetDeviceRemovedReason(), "device healthy");
	Check(generated >= kFrames - 2, "every frame generated");
	Check((provider.find("4.0.2") != std::string::npos) == expectMl, "expected provider selected");
	// Without the FP16 weights the result is about 35 dB, with them about 44.
	Check(truth > 40.0, "generated frames show the halfway image");

	ffx::ConfigureDescFrameGeneration off{};
	off.swapChain = swapChain;
	ffx::Configure(frameGen, off);
	ffx::DestroyContext(frameGen);
	swapChain->Release();
	ffx::DestroyContext(swapChainContext);
	std::printf("PASS\n");
	return 0;
}
