// FSR 4 frame generation on RDNA3.
//
// AMD's 4.0.2 provider runs 31 of its network passes (156-186) on FP8 matrix hardware that RDNA3 lacks. RDNA3 has the
// same matrix instructions for FP16, so those passes are replaced with FP16 versions working on widened copies of the
// FP8 data, placed past the end of the provider's own scratch and weight buffers. Everything happens while the context
// is created; afterwards the provider runs unmodified.
//
// Buffer layout, provider offsets and shader generators: https://github.com/versodv/noexcuse-fg at tag v1.5.5.1 (MIT,
// license in tools/rdna3-framegen/LICENSE).

#include "Rdna3FrameGen.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <directx/d3dx12.h>
#include <winrt/base.h>

namespace
{
	constexpr uint32_t kPackMagic = 0x47463352;  // 'R3FG', written by build_pack.py
	constexpr uint32_t kFirstFp8Pass = 156;
	constexpr uint32_t kLastFp8Pass = 186;

	// Sizes of the 4.0.2.4555 provider's buffers, which also identify them at creation. The generated shaders address
	// the FP16 data at exactly these offsets.
	constexpr uint64_t kScratchSize = 58397248;
	constexpr uint64_t kScratchFp16Size = 32ull << 20;
	constexpr uint64_t kWeightsSize = 10657152;
	constexpr uint64_t kWeightsFp8Offset = 10385664;
	constexpr uint64_t kWeightsFp8Count = 262016;
	constexpr uint64_t kWeightsFp16Size = 512ull << 10;
	static_assert(kWeightsFp8Count * sizeof(uint16_t) <= kWeightsFp16Size);

	// The widened scratch region covers the provider's 4K network; larger displays use a different one.
	constexpr uint32_t kMaxWidth = 3840;
	constexpr uint32_t kMaxHeight = 2160;

	// Entry of the provider's "is the ML path supported" check, and its replacement: mov eax, 1; ret
	constexpr size_t kSupportCheckRva = 0x1060B0;
	constexpr std::array<uint8_t, 6> kSupportCheckStock{ 0x48, 0x89, 0x5C, 0x24, 0x10, 0x55 };
	constexpr std::array<uint8_t, 6> kSupportCheckForced{ 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3 };

	uint8_t* supportCheck = nullptr;
	std::vector<uint8_t> packData;
	std::unordered_map<uint32_t, D3D12_SHADER_BYTECODE> packShaders;

	bool LoadPack(const std::filesystem::path& a_path)
	{
		packShaders.clear();
		std::ifstream file(a_path, std::ios::binary);
		packData.assign(std::istreambuf_iterator<char>(file), {});

		struct Entry
		{
			uint32_t pass, offset, size;
		};
		uint32_t header[2]{};
		if (packData.size() < sizeof(header))
			return false;
		std::memcpy(header, packData.data(), sizeof(header));
		if (header[0] != kPackMagic || header[1] > (packData.size() - sizeof(header)) / sizeof(Entry))
			return false;

		for (uint32_t i = 0; i < header[1]; ++i) {
			Entry entry;
			std::memcpy(&entry, packData.data() + sizeof(header) + i * sizeof(Entry), sizeof(Entry));
			if (entry.offset > packData.size() || entry.size > packData.size() - entry.offset)
				return false;
			packShaders[entry.pass] = { packData.data() + entry.offset, entry.size };
		}
		for (uint32_t pass = kFirstFp8Pass; pass <= kLastFp8Pass; ++pass)
			if (!packShaders.contains(pass))
				return false;
		return true;
	}

	uint8_t* FindSupportCheck(HMODULE a_module)
	{
		const auto base = reinterpret_cast<uint8_t*>(a_module);
		const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (nt->OptionalHeader.SizeOfImage < kSupportCheckRva + kSupportCheckStock.size())
			return nullptr;
		const auto check = base + kSupportCheckRva;
		return std::equal(kSupportCheckStock.begin(), kSupportCheckStock.end(), check) ? check : nullptr;
	}

	bool WriteSupportCheck(const std::array<uint8_t, 6>& a_code)
	{
		DWORD protection = 0;
		if (!VirtualProtect(supportCheck, a_code.size(), PAGE_EXECUTE_READWRITE, &protection))
			return false;
		std::copy(a_code.begin(), a_code.end(), supportCheck);
		VirtualProtect(supportCheck, a_code.size(), protection, &protection);
		FlushInstructionCache(GetCurrentProcess(), supportCheck, a_code.size());
		return true;
	}

	// AMD driver extension interfaces (amdxc64.dll).
	constexpr GUID kAmdFactoryIid{ 0x014937ec, 0x9288, 0x446f, { 0xa9, 0xac, 0xd7, 0x5a, 0x8e, 0x3a, 0x98, 0x4f } };
	constexpr GUID kAmdDevice8Iid{ 0xf714e11a, 0xb54e, 0x4e0f, { 0xab, 0xc5, 0xdf, 0x58, 0xb1, 0x81, 0x33, 0xd1 } };
	constexpr GUID kAmdIntrinsicsIid{ 0xba019d53, 0xccab, 0x4cbd, { 0xb5, 0x6a, 0x72, 0x30, 0xed, 0x43, 0x30, 0xad } };

	struct AmdFactory : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE CreateInterface(IUnknown*, REFIID, void**) = 0;
	};
	struct AmdIntrinsics : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE GetInfo(void*) = 0;
		virtual HRESULT STDMETHODCALLTYPE CheckSupport(uint32_t) = 0;
		virtual HRESULT STDMETHODCALLTYPE Enable() = 0;
	};
	struct AmdMatrixProperties
	{
		uint64_t m, n, k;
		uint32_t aType, bType, cType, dType;
		uint8_t saturating;
		uint8_t padding[7];
	};

	// True on GPUs with FP16 but not FP8 matrix hardware (RDNA3), with the driver's shader intrinsics enabled on the device.
	bool EnableFp16Matrices(ID3D12Device* a_device)
	{
		constexpr uint32_t kFp16 = 0, kFp8 = 11;
		constexpr size_t kGetWaveMatrixPropertiesSlot = 16;

		const auto driver = GetModuleHandleW(L"amdxc64.dll");
		if (!driver)
			return false;
		const auto createInterface = reinterpret_cast<HRESULT(WINAPI*)(IUnknown*, REFIID, void**)>(GetProcAddress(driver, "AmdExtD3DCreateInterface"));
		winrt::com_ptr<AmdFactory> factory;
		winrt::com_ptr<IUnknown> device8;
		winrt::com_ptr<AmdIntrinsics> intrinsics;
		if (!createInterface ||
			FAILED(createInterface(a_device, kAmdFactoryIid, factory.put_void())) ||
			FAILED(factory->CreateInterface(a_device, kAmdDevice8Iid, device8.put_void())) ||
			FAILED(factory->CreateInterface(a_device, kAmdIntrinsicsIid, intrinsics.put_void())))
			return false;

		std::array<AmdMatrixProperties, 32> properties{};
		uint64_t count = properties.size();
		const auto vtable = *reinterpret_cast<void***>(device8.get());
		const auto getProperties = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint64_t*, AmdMatrixProperties*)>(vtable[kGetWaveMatrixPropertiesSlot]);
		if (FAILED(getProperties(device8.get(), &count, properties.data())))
			return false;

		const auto last = properties.begin() + std::min<uint64_t>(count, properties.size());
		const auto supports = [&](uint32_t a_type) {
			return std::any_of(properties.begin(), last, [&](const auto& p) {
				return p.m == 16 && p.n == 16 && p.k == 16 && p.aType == a_type && p.bType == a_type;
			});
		};
		return supports(kFp16) && !supports(kFp8) && SUCCEEDED(intrinsics->Enable());
	}

	std::optional<uint32_t> FindPass(const D3D12_SHADER_BYTECODE& a_shader)
	{
		constexpr std::string_view kPrefix = "mlfi_4k_pass";
		const std::string_view code(static_cast<const char*>(a_shader.pShaderBytecode), a_shader.BytecodeLength);
		const auto name = code.find(kPrefix);
		uint32_t pass = 0;
		if (name == code.npos || std::from_chars(code.data() + name + kPrefix.size(), code.data() + code.size(), pass).ec != std::errc{})
			return std::nullopt;
		return pass;
	}

	// Intercepts the provider's device calls for the lifetime of the object, on the creating thread only.
	class CreationHooks
	{
	public:
		explicit CreationHooks(ID3D12Device* a_device) :
			vtable(*reinterpret_cast<void***>(a_device))
		{
			installed = VirtualProtect(vtable, kVtableSize, PAGE_READWRITE, &protection);
			if (!installed)
				return;
			current = this;

			// All originals first: a hook can run on another thread as soon as its slot is written.
			createPipeline = reinterpret_cast<CreatePipelineFn*>(vtable[kCreatePipelineSlot]);
			createSrv = reinterpret_cast<CreateSrvFn*>(vtable[kCreateSrvSlot]);
			createUav = reinterpret_cast<CreateUavFn*>(vtable[kCreateUavSlot]);
			createResource = reinterpret_cast<CreateResourceFn*>(vtable[kCreateResourceSlot]);
			Write(kCreatePipelineSlot, &CreateComputePipelineState);
			Write(kCreateSrvSlot, &CreateShaderResourceView);
			Write(kCreateUavSlot, &CreateUnorderedAccessView);
			Write(kCreateResourceSlot, &CreateCommittedResource);
		}

		~CreationHooks()
		{
			if (installed) {
				Write(kCreatePipelineSlot, createPipeline);
				Write(kCreateSrvSlot, createSrv);
				Write(kCreateUavSlot, createUav);
				Write(kCreateResourceSlot, createResource);
				VirtualProtect(vtable, kVtableSize, protection, &protection);
			}
			current = nullptr;
		}

		CreationHooks(const CreationHooks&) = delete;
		CreationHooks& operator=(const CreationHooks&) = delete;

		bool IsComplete() const
		{
			return installed && scratch && weights && weightsUpload && replacedFp8Passes == kLastFp8Pass - kFirstFp8Pass + 1;
		}

		// Owned by the provider's context.
		ID3D12Resource* scratch = nullptr;
		ID3D12Resource* weights = nullptr;
		ID3D12Resource* weightsUpload = nullptr;
		uint32_t replacedFp8Passes = 0;

	private:
		static constexpr size_t kCreatePipelineSlot = 11;
		static constexpr size_t kCreateSrvSlot = 18;
		static constexpr size_t kCreateUavSlot = 19;
		static constexpr size_t kCreateResourceSlot = 27;
		static constexpr size_t kVtableSize = (kCreateResourceSlot + 1) * sizeof(void*);

		using CreatePipelineFn = HRESULT STDMETHODCALLTYPE(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
		using CreateSrvFn = void STDMETHODCALLTYPE(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
		using CreateUavFn = void STDMETHODCALLTYPE(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
		using CreateResourceFn = HRESULT STDMETHODCALLTYPE(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);

		// The vtable is shared by every device in the process, so another thread can enter a hook. The originals are
		// static for that case and stay valid after the hooks are removed.
		static inline CreatePipelineFn* createPipeline = nullptr;
		static inline CreateSrvFn* createSrv = nullptr;
		static inline CreateUavFn* createUav = nullptr;
		static inline CreateResourceFn* createResource = nullptr;
		static inline thread_local CreationHooks* current = nullptr;

		template <class Fn>
		void Write(size_t a_slot, Fn* a_function)
		{
			InterlockedExchangePointer(&vtable[a_slot], reinterpret_cast<void*>(a_function));
		}

		static HRESULT STDMETHODCALLTYPE CreateComputePipelineState(ID3D12Device* a_device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* a_desc, REFIID a_riid, void** a_pipeline)
		{
			if (current && a_desc && a_desc->CS.pShaderBytecode) {
				const auto pass = FindPass(a_desc->CS);
				const auto shader = pass ? packShaders.find(*pass) : packShaders.end();
				if (shader != packShaders.end()) {
					auto desc = *a_desc;
					desc.CS = shader->second;
					const HRESULT result = createPipeline(a_device, &desc, a_riid, a_pipeline);
					if (FAILED(result))
						logger::error("[FidelityFX] RDNA3 shader for frame generation pass {} was rejected ({:#x})", *pass, static_cast<uint32_t>(result));
					else if (*pass >= kFirstFp8Pass && *pass <= kLastFp8Pass)
						++current->replacedFp8Passes;
					return result;
				}
			}
			return createPipeline(a_device, a_desc, a_riid, a_pipeline);
		}

		static HRESULT STDMETHODCALLTYPE CreateCommittedResource(ID3D12Device* a_device, const D3D12_HEAP_PROPERTIES* a_heap, D3D12_HEAP_FLAGS a_flags, const D3D12_RESOURCE_DESC* a_desc,
			D3D12_RESOURCE_STATES a_state, const D3D12_CLEAR_VALUE* a_clear, REFIID a_riid, void** a_resource)
		{
			ID3D12Resource** captured = nullptr;
			uint64_t extraSize = 0;
			if (current && a_heap && a_desc && a_resource && a_desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				if (a_desc->Width == kScratchSize && a_heap->Type == D3D12_HEAP_TYPE_DEFAULT) {
					captured = &current->scratch;
					extraSize = kScratchFp16Size;
				} else if (a_desc->Width == kWeightsSize && a_heap->Type == D3D12_HEAP_TYPE_DEFAULT) {
					captured = &current->weights;
					extraSize = kWeightsFp16Size;
				} else if (a_desc->Width == kWeightsSize && a_heap->Type == D3D12_HEAP_TYPE_UPLOAD) {
					captured = &current->weightsUpload;
				}
			}
			if (!captured)
				return createResource(a_device, a_heap, a_flags, a_desc, a_state, a_clear, a_riid, a_resource);

			auto desc = *a_desc;
			desc.Width += extraSize;
			const HRESULT result = createResource(a_device, a_heap, a_flags, &desc, a_state, a_clear, a_riid, a_resource);
			if (SUCCEEDED(result))
				*captured = static_cast<ID3D12Resource*>(*a_resource);
			return result;
		}

		// Full-buffer raw views must also cover the FP16 region.
		static bool WidenView(ID3D12Resource* a_resource, UINT& a_elements)
		{
			if (!current || !a_resource)
				return false;
			if (a_resource == current->scratch && a_elements == kScratchSize / 4)
				a_elements = static_cast<UINT>((kScratchSize + kScratchFp16Size) / 4);
			else if (a_resource == current->weights && a_elements == kWeightsSize / 4)
				a_elements = static_cast<UINT>((kWeightsSize + kWeightsFp16Size) / 4);
			else
				return false;
			return true;
		}

		static void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Device* a_device, ID3D12Resource* a_resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* a_desc, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			if (a_desc && a_desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
				auto desc = *a_desc;
				if (WidenView(a_resource, desc.Buffer.NumElements))
					return createSrv(a_device, a_resource, &desc, a_handle);
			}
			createSrv(a_device, a_resource, a_desc, a_handle);
		}

		static void STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D12Device* a_device, ID3D12Resource* a_resource, ID3D12Resource* a_counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* a_desc, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			if (a_desc && a_desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
				auto desc = *a_desc;
				if (WidenView(a_resource, desc.Buffer.NumElements))
					return createUav(a_device, a_resource, a_counter, &desc, a_handle);
			}
			createUav(a_device, a_resource, a_counter, a_desc, a_handle);
		}

		void** vtable;
		DWORD protection = 0;
		bool installed = false;
	};

	// OCP FP8 E4M3 (bias 7, no infinities) to IEEE FP16 (bias 15). Every FP8 value is exact in FP16.
	constexpr uint16_t Fp8ToFp16(uint8_t a_value)
	{
		const uint32_t sign = (a_value & 0x80u) << 8;
		uint32_t exponent = (a_value >> 3) & 0xFu;
		uint32_t mantissa = a_value & 7u;
		if (exponent == 15 && mantissa == 7)
			return static_cast<uint16_t>(sign | 0x7E00u);
		if (exponent == 0) {
			if (mantissa == 0)
				return static_cast<uint16_t>(sign);
			// Subnormal: mantissa * 2^-9, always a normal FP16.
			exponent = 1;
			uint32_t bias = 8;
			while (!(mantissa & 8u)) {
				mantissa <<= 1;
				--bias;
			}
			return static_cast<uint16_t>(sign | ((exponent + bias) << 10) | ((mantissa & 7u) << 7));
		}
		return static_cast<uint16_t>(sign | ((exponent + 8) << 10) | (mantissa << 7));
	}
	static_assert(Fp8ToFp16(0x38) == 0x3C00);  // 1.0
	static_assert(Fp8ToFp16(0xC4) == 0xC200);  // -3.0
	static_assert(Fp8ToFp16(0x7E) == 0x5F00);  // 448, largest finite
	static_assert(Fp8ToFp16(0x01) == 0x1800);  // 2^-9, smallest subnormal
	static_assert(Fp8ToFp16(0x07) == 0x2300);  // 7 * 2^-9
	static_assert(Fp8ToFp16(0x08) == 0x2400);  // 2^-6, smallest normal
	static_assert(Fp8ToFp16(0x80) == 0x8000);  // -0.0

	// Fills the FP16 region of the weights buffer. The provider's own first-dispatch upload only writes the original range.
	void UploadFp16Weights(ID3D12Device* a_device, const CreationHooks& a_hooks)
	{
		constexpr uint64_t kSize = kWeightsFp8Count * sizeof(uint16_t);

		const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(kSize);
		winrt::com_ptr<ID3D12Resource> staging;
		winrt::check_hresult(a_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging.put())));
		staging->SetName(L"FidelityFX::Rdna3WeightsStaging");

		uint8_t* source = nullptr;
		uint16_t* target = nullptr;
		const CD3DX12_RANGE readRange(kWeightsFp8Offset, kWeightsFp8Offset + kWeightsFp8Count);
		const CD3DX12_RANGE noRead(0, 0);
		winrt::check_hresult(a_hooks.weightsUpload->Map(0, &readRange, reinterpret_cast<void**>(&source)));
		winrt::check_hresult(staging->Map(0, &noRead, reinterpret_cast<void**>(&target)));
		std::transform(source + kWeightsFp8Offset, source + kWeightsFp8Offset + kWeightsFp8Count, target, Fp8ToFp16);
		staging->Unmap(0, nullptr);
		a_hooks.weightsUpload->Unmap(0, &noRead);

		constexpr D3D12_COMMAND_QUEUE_DESC queueDesc{ D3D12_COMMAND_LIST_TYPE_DIRECT };
		winrt::com_ptr<ID3D12CommandQueue> queue;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commandList;
		winrt::com_ptr<ID3D12Fence> fence;
		winrt::check_hresult(a_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())));
		winrt::check_hresult(a_device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(allocator.put())));
		winrt::check_hresult(a_device->CreateCommandList(0, queueDesc.Type, allocator.get(), nullptr, IID_PPV_ARGS(commandList.put())));
		winrt::check_hresult(a_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));

		// Buffers start in COMMON and decay back to it, so the provider's state tracking stays valid without a barrier.
		commandList->CopyBufferRegion(a_hooks.weights, kWeightsSize, staging.get(), 0, kSize);
		winrt::check_hresult(commandList->Close());
		ID3D12CommandList* lists[]{ commandList.get() };
		queue->ExecuteCommandLists(1, lists);
		winrt::check_hresult(queue->Signal(fence.get(), 1));
		winrt::check_hresult(fence->SetEventOnCompletion(1, nullptr));
	}
}

std::filesystem::path Rdna3FrameGen::SelectProvider(const std::filesystem::path& a_stockPath)
{
	supportCheck = nullptr;

	const auto directory = a_stockPath.parent_path() / "Rdna3";
	// Same file name as the stock DLL: the FidelityFX loader finds providers by the name of the loaded module.
	const auto providerPath = directory / a_stockPath.filename();
	std::error_code error;
	if (!std::filesystem::is_regular_file(providerPath, error))
		return a_stockPath;

	if (!LoadPack(directory / "rdna3_framegen.bin")) {
		logger::error("[FidelityFX] RDNA3 frame generation shaders are missing or damaged; using the stock provider");
		return a_stockPath;
	}

	const auto module = LoadLibraryExW(providerPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	supportCheck = module ? FindSupportCheck(module) : nullptr;
	if (!supportCheck) {
		logger::error("[FidelityFX] The RDNA3 frame generation DLL is not AMD's 4.0.2 provider; using the stock provider");
		if (module)
			FreeLibrary(module);
		return a_stockPath;
	}
	return providerPath;
}

ffx::ReturnCode Rdna3FrameGen::CreateContext(ffx::Context& a_context, ffx::CreateContextDescFrameGeneration& a_createDesc, ffx::CreateBackendDX12Desc& a_backendDesc)
{
	const auto device = a_backendDesc.device;
	const bool fits = a_createDesc.displaySize.width <= kMaxWidth && a_createDesc.displaySize.height <= kMaxHeight;
	if (supportCheck && fits && EnableFp16Matrices(device) && WriteSupportCheck(kSupportCheckForced)) {
		CreationHooks hooks(device);
		const auto result = ffx::CreateContext(a_context, nullptr, a_createDesc, a_backendDesc);
		if (result == ffx::ReturnCode::Ok) {
			if (hooks.IsComplete()) {
				try {
					UploadFp16Weights(device, hooks);
					logger::info("[FidelityFX] FSR 4 frame generation active on RDNA3");
					return result;
				} catch (const winrt::hresult_error& e) {
					logger::error("[FidelityFX] Failed to upload RDNA3 frame generation weights ({:#x})", static_cast<uint32_t>(e.code()));
				}
			}
			ffx::DestroyContext(a_context);
		}
		a_context = nullptr;
		logger::error("[FidelityFX] FSR 4 frame generation is unavailable on this RDNA3 setup (code {}, {} passes replaced); using FSR 3.1",
			static_cast<uint32_t>(result), hooks.replacedFp8Passes);
		WriteSupportCheck(kSupportCheckStock);
	}
	return ffx::CreateContext(a_context, nullptr, a_createDesc, a_backendDesc);
}
