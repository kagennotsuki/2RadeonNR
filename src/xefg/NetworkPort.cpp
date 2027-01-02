// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

#include "NetworkPort.h"
#include "NativeAco.h"
#include "Timing.h"
#include "D3D12Vtables.h"
#include "Log.h"
#include "Util.h"
#include "shaders/PortCoarse.h"
#include "shaders/PortCoop.h"
#include "shaders/PortConvAgs.h"
#include "shaders/PortConvAgsEarly.h"
#include "shaders/PortConvLinAlg.h"
#include "shaders/PortConvLinAlgK32.h"
#include "shaders/PortConvLinAlgK32Rtx50.h"
#include "shaders/PortConvRdna3.h"
#include "shaders/PortDot.h"
#include "shaders/PortDotDxil.h"
#include "shaders/PortRefine.h"
#include "shaders/PortRefineDot.h"
#include "shaders/PortRefineLinAlg.h"
#include "shaders/PortRefineRdna3.h"
#include "shaders/PortUNetAgs.h"
#include "shaders/PortUNetAgsEarly.h"
#include "shaders/PortUNetLinAlg.h"
#include "shaders/PortUNetLinAlgK32.h"
#include "shaders/PortUNetLinAlgK32Rtx50.h"
#include "shaders/PortUNetRdna3.h"
#ifdef WMMA_EMULATION
#include "shaders/PortConvLinAlgK32Emu.h"
#include "shaders/PortConvLinAlgK32EmuRtx50.h"
#include "shaders/PortUNetLinAlgK32EmuRtx50.h"
#include "shaders/PortLinAlgK32Emu.h"
#include "shaders/PortUNetLinAlgK32Emu.h"
#include "shaders/PortConvRdna3Emu.h"
#include "shaders/PortRefineRdna3Emu.h"
#include "shaders/PortUNetRdna3Emu.h"
#endif
#include "shaders/PortUNetUp.h"
#include "shaders/XeFGFlowUp.h"
#include "shaders/XeFGSplatPadded.h"
#include "shaders/XeFGSplatPaddedInverted.h"

#include <Windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <initializer_list>
#include <map>
#include <mutex>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using Path = WaveMatrix::Path;

#ifdef NR_XEFG_TEST_BINDINGS
// Implemented only by the isolated D3D12 verification fixture.
namespace XeFgBindings
{
	void Pipeline(ID3D12PipelineState*, size_t, uint64_t, const void*);
	void Dispatch(ID3D12GraphicsCommandList*, ID3D12PipelineState*, const NetworkPort::DispatchProbe&,
		const char*, UINT, UINT, UINT);
}
#endif

namespace
{
	// XeFG 1.3.4's shaders the port replaces, by size and FNV-1a 64 hash of the whole blob. The flow nets' shaders come
	// in two sets, XeFG creates one by the DXGI adapter's vendor (AMD, any other): same dispatches, bindings, constants
	// and weights, and the same outputs, only the shader code differs. The heads and the U-Net's are the same blobs in
	// both. The size comments are those of the AMD set
	enum class Layer : uint8_t
	{
		CoarseIn,    // 6468
		CoarseDown,  // 11764
		CoarseConv,  // 12068
		CoarseHead,  // 6972
		RefineIn,    // 16432
		RefineDown,  // 20336
		RefineConv,  // 20832
		RefineHead,  // 5860
		UNet0,       // 47728, the fusion U-Net's layers in XeFG's order (35852 is layers 9 and 11)
		UNet1,       // 53304
		UNet2,       // 54196
		UNet3,       // 54224
		UNet4,       // 56256
		UNet5,       // 57376
		UNet6,       // 56280
		UNet7,       // 57372
		UNet8,       // 35316
		UNet9,       // 35852
		UNet10,      // 28764
		FlowUp,      // 3892, not ported: replaced by XeFGFlowUp.hlsl, which scales the flows
	};

	struct Known
	{
		size_t size;
		uint64_t hash;
		Layer layer;
		uint32_t clamp; // of the sums before requantizing
	};

	constexpr Known KnownShaders[] = {
		{ 6468, 0x021b07c6f988f1b3, Layer::CoarseIn, 65536 },
		{ 11764, 0xd4442f2667a7866c, Layer::CoarseDown, 131072 },
		{ 12068, 0x1f938761d8d596fb, Layer::CoarseConv, 65536 },
		{ 12068, 0xff2addc12427364c, Layer::CoarseConv, 131072 },
		{ 6972, 0x230a9c2c11eaaf3e, Layer::CoarseHead, 131072 },
		{ 16432, 0x060fddff6d47a1b9, Layer::RefineIn, 131072 },
		{ 20336, 0x84c9f8bc7a65a6e8, Layer::RefineDown, 131072 },
		{ 20832, 0x8fa295ed29c0e8fe, Layer::RefineConv, 65536 },
		{ 20832, 0x4716f16ed792e49f, Layer::RefineConv, 131072 },
		{ 5860, 0x70ecb216a19116ad, Layer::RefineHead, 131072 },
		{ 7004, 0xba22b3367bf2b905, Layer::CoarseIn, 65536 },
		{ 13592, 0x2c92381e99dfe77d, Layer::CoarseDown, 131072 },
		{ 13704, 0x11e9e499a6cc469e, Layer::CoarseConv, 65536 },
		{ 13704, 0xf751af3965a7e809, Layer::CoarseConv, 131072 },
		{ 18264, 0x39a241b9b28c52e6, Layer::RefineIn, 131072 },
		{ 23508, 0xce3d0c05362738f7, Layer::RefineDown, 131072 },
		{ 23912, 0xadd67a1f7bdd508a, Layer::RefineConv, 65536 },
		{ 23912, 0xacdcb7bf292678d8, Layer::RefineConv, 131072 },
		{ 47728, 0xe1baf9b34c7b55d1, Layer::UNet0, 0 },
		{ 53304, 0xc186d009be4ccbd1, Layer::UNet1, 0 },
		{ 54196, 0x10c80c9b41dc5a1f, Layer::UNet2, 0 },
		{ 54224, 0x4aad591e03412844, Layer::UNet3, 0 },
		{ 56256, 0x48ee9d2890e51bd3, Layer::UNet4, 0 },
		{ 57376, 0x7f5d33a6c12587b0, Layer::UNet5, 0 },
		{ 56280, 0xa363875501e17d22, Layer::UNet6, 0 },
		{ 57372, 0x82deeaebb53c1497, Layer::UNet7, 0 },
		{ 35316, 0xcab87d4c156b9173, Layer::UNet8, 0 },
		{ 35852, 0x1f9af5ebb3b64e33, Layer::UNet9, 0 },
		{ 28764, 0xb162cac2c4a02dad, Layer::UNet10, 0 },
		{ 3892, 0x0b7ec63a601e6fc4, Layer::FlowUp, 0 },
	};

	// Where XeFG's root signature puts a register: root parameter and descriptor offset in its table
	struct Range
	{
		D3D12_DESCRIPTOR_RANGE_TYPE type;
		UINT base, count, space, offset;
	};

	struct Param
	{
		D3D12_ROOT_PARAMETER_TYPE type;
		UINT reg = 0, space = 0;
		std::vector<Range> ranges;
	};

	struct Shader
	{
		Layer layer;
		uint32_t clamp;
		std::vector<Param> params;
		// Held so that no other pipeline gets its address while it's known (XeFG recreates its pipelines with its
		// context)
		ComPtr<ID3D12PipelineState> pso;
	};

	// A root argument as XeFG set it
	struct Arg
	{
		D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		uint64_t value = 0; // GPU descriptor handle or virtual address
		std::vector<uint32_t> constants;
	};

	// One of XeFG's dispatches that wasn't recorded
	struct Capture
	{
		const Shader* shader = nullptr;
		ID3D12RootSignature* rootSignature = nullptr;
		ID3D12PipelineState* pso = nullptr;
		std::map<UINT, Arg> args;
		UINT groups[3]{};
	};

	// The layers by part: coarse flow net, refinement flow net, fusion U-Net
	constexpr uint32_t Parts = 3;
	constexpr uint32_t PartOf(Layer layer)
	{
		return layer <= Layer::CoarseHead ? 0 : layer <= Layer::RefineHead ? 1 : 2;
	}
	constexpr const char* PathName(Path path)
	{
		return path == Path::LinAlg ? "LinAlg" : path == Path::CooperativeMatrix ? "cooperative matrices"
			: path == Path::DotProduct ? "int8 dot products" : "AMD intrinsics";
	}
	// The parts the port's kernels run on a path: every part on every path but None
	constexpr bool Ports(Path path, uint32_t)
	{
		return path != Path::None;
	}
	constexpr const char* PartNames[Parts] = { "coarse flow net", "refinement flow net", "fusion U-Net" };
	constexpr const char* LayerNames[] = { "CoarseIn", "CoarseDown", "CoarseConv", "CoarseHead", "RefineIn", "RefineDown",
		"RefineConv", "RefineHead", "UNet0", "UNet1", "UNet2", "UNet3", "UNet4", "UNet5", "UNet6", "UNet7", "UNet8", "UNet9",
		"UNet10", "FlowUp" };

	// Every compute pipeline XeFG created, by blob size and hash: what a part that didn't match should have found
	struct Seen
	{
		size_t size;
		uint64_t hash;
		bool known;
	};

	std::mutex lock;
	// Never destroyed, as the port below
	auto& shaders = *new std::unordered_map<ID3D12PipelineState*, Shader>;
	auto& seen = *new std::vector<Seen>;
	constexpr size_t MaxSeen = 512;
	std::atomic_bool off = false;

	// XeFG's motion vector splat (4000 bytes) and the dll's padded one for the same root signature, which takes its
	// place on a list while padSplat is set (shaders/XeFGSplatPadded.hlsl). splatLock is its own lock: the hook that
	// reads the pairs also runs for pipelines the port sets while it holds lock
	constexpr size_t SplatSize = 4000;
	constexpr uint64_t SplatHash = 0xde5e3e4d72bb12dc;
	struct Splat
	{
		ComPtr<ID3D12PipelineState> xefg, padded;
	};
	auto& splats = *new std::vector<Splat>;
	std::mutex splatLock;
	thread_local bool padSplat = false;

	// A part that didn't match runs XeFG's shaders for good, its dispatches aren't captured any more
	std::atomic_bool partOff[Parts];
	std::atomic<Path> recordedPath[Parts]{};

	// Command list methods, hooked process wide; they only do something on the list and thread XeFG records into
	using SetPipelineStateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
	using SetRootSignatureFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
	using SetTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
	using SetConstantFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
	using SetConstantsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
	using SetViewFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
	using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
	using BarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);

	// The original methods of each command list class XeFG has recorded into, by vtable. Entries are filled before
	// classCount covers them and never change after
	enum Method { SetPipelineState, SetRootSignature, SetTable, SetConstant, SetConstants, SetCbv, SetSrv, SetUav,
		Dispatch, Barrier, Methods };
	struct ListClass
	{
		void** vtable;
		void* original[Methods];
	};
	constexpr size_t MaxListClasses = 8;
	ListClass listClasses[MaxListClasses];
	std::atomic_size_t classCount = 0;

	// Calls a list's original method, whichever class it is of
	template <class F, Method M> struct Original;
	template <class R, class... Args, Method M>
	struct Original<R(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, Args...), M>
	{
		using F = R(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, Args...);
		R operator()(ID3D12GraphicsCommandList* list, Args... args) const
		{
			auto vtable = *reinterpret_cast<void***>(list);
			const size_t count = classCount.load(std::memory_order_acquire);
			size_t i = 0;
			while (i + 1 < count && listClasses[i].vtable != vtable)
				i++;
			return reinterpret_cast<F>(listClasses[i].original[M])(list, args...);
		}
	};

	constexpr Original<SetPipelineStateFn, SetPipelineState> setPipelineState;
	constexpr Original<SetRootSignatureFn, SetRootSignature> setRootSignature;
	constexpr Original<SetTableFn, SetTable> setTable;
	constexpr Original<SetConstantFn, SetConstant> setConstant;
	constexpr Original<SetConstantsFn, SetConstants> setConstants;
	constexpr Original<SetViewFn, SetCbv> setCbv;
	constexpr Original<SetViewFn, SetSrv> setSrv;
	constexpr Original<SetViewFn, SetUav> setUav;
	constexpr Original<DispatchFn, Dispatch> dispatch;
	constexpr Original<BarrierFn, Barrier> barrier;

	// What XeFG set on the list it records into, from Begin to End
	struct Recording
	{
		ID3D12GraphicsCommandList* list = nullptr;
		Path path = Path::None;
		float time = 0.0f;         // the frame's interpolation time when the flows are scaled to it, 0: XeFG's nets get it
		uint32_t retimed = 0;      // flow nets given 0.5 instead of time so far
		ID3D12RootSignature* rootSignature = nullptr;
		ID3D12PipelineState* pso = nullptr;
		const Shader* shader = nullptr;
		std::map<UINT, Arg> args;
		std::vector<Capture> captured;

		// Sharing the flow nets between the generated frames of a pair, see PairFlows
		const void* pair = nullptr;    // the pair's key, null: not shared
		bool reuse = false;            // the flow nets' dispatches are left out, XeFG's buffers hold the pair's flows
		bool between = false;          // inside the flow nets: after the coarse net's first dispatch, before the flow upsample
		bool left = false;             // the flow nets were left out in this evaluation
		bool scaled = false;           // the flow upsample got its scales
		uint32_t span = 0;             // dispatches of the flow nets: counted while they run, expected while left out
		std::vector<Capture> skipped;  // the dispatches left out so far, should XeFG record something else than expected
		NetworkPort::DispatchProbe* probe = nullptr;
		bool splatBound = false;
		bool nativeAco = false;
	};

	thread_local Recording* recording = nullptr;

	Recording* On(ID3D12GraphicsCommandList* list)
	{
		return recording && recording->list == list ? recording : nullptr;
	}

	// The port's kernels, buffers and repacked weights on one device
	constexpr uint32_t Layers = 9;      // XeFG's dispatches per ported flow net
	constexpr uint32_t UNetLayers = 12; // and of the U-Net

	enum class TensorOrder : uint8_t { Planar, ChannelRow };

	struct Kernel
	{
		ComPtr<ID3D12RootSignature> rootSignature;
		ComPtr<ID3D12PipelineState> pso;
		NativeAco::Pipeline acoDedicated, acoCoarseRows, acoRefineRow, acoColumnPool, acoColumnLoad, acoPaddedDecoder;
		uint16_t acoRepackIdx = 0xFFFF;
		bool acoAttempted = false;
	};

	struct Tensor
	{
		ComPtr<ID3D12Resource> buffer;
		uint32_t width = 0, height = 0, channels = 0, padded = 0, rows = 0; // padded: WP, pixels per buffer row; rows
		                                                                // per channel block, halo included
		TensorOrder order = TensorOrder::Planar;
	};

	// A ported part's repacked weights and params per layer and its tensors between the layers (ups: the U-Net's up
	// layers' inputs)
	struct Part
	{
		ComPtr<ID3D12Resource> weights[UNetLayers], params[UNetLayers];
		Tensor tensors[UNetLayers], ups[UNetLayers];
		bool repacked = false, logged = false;
		bool k32 = false; // the 3x3 convs' weights are repacked for 16x32x8 matrices (K32)
	};

	// The 3x3 convs (PortConv*.h)
	enum class ConvKind
	{
		In224,        // 12068
		Stride2In112, // 11764
		In64,         // 20832
		Stride2In32,  // 20336
	};

	struct Blob
	{
		const uint8_t* data;
		size_t size;
	};

	template <size_t N> constexpr Blob B(const uint8_t (&blob)[N]) { return { blob, N }; }

	// Whether the GPU's cooperative matrices have the layout the Vulkan kernels are written for, AMD's of RDNA4
	// (PortMatrixSelfTest.comp): asked once per device, in the game's command buffer, answered some frames later
	enum class MatrixTest { NotRun, Recorded, Passed, Failed };

	struct Port
	{
		ID3D12Device* device = nullptr;
		UINT increment = 0;
		std::map<const uint8_t*, Kernel> kernels; // the created ones, by blob
		ComPtr<ID3D12Resource> magic;             // the AMD intrinsics' UAV
		ComPtr<ID3D12Resource> matrixTestOut;     // the self-test's answer, mapped
		MatrixTest matrixTest = MatrixTest::NotRun;
		uint32_t matrixTestFrames = 0;            // recordings since the test's
		uint32_t dotTable = 0; // 32 or 64 lanes
		Part coarse, refine, unet;
		Tensor refineRowTensors[8];
		std::vector<ComPtr<ID3D12Resource>> retired; // tensors of other sizes, maybe still in flight
		bool failed = false;
		bool earlyLoads = false;
		bool quadUps = false;
		bool acoTested = false;
		NetworkPort::AcoSupport acoSupport = NetworkPort::AcoSupport::Unsupported;
	};

	std::atomic<bool> g_acoActive{ false };
	std::atomic<const char*> g_acoTarget{ "none" };

	// Never destroyed: at process exit the device may be gone before static destructors run
	Port& port = *new Port;

	// Called only for a failed job of the current device generation, with lock held.
	bool FallBackKernel(const uint8_t* blob);
	void PopulateAcoKernel(ID3D12Device* device, const uint8_t* data, Kernel& kernel);

	uint64_t Fnv(const void* data, size_t size)
	{
		uint64_t hash = 0xCBF29CE484222325;
		for (size_t i = 0; i < size; i++)
			hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 0x100000001B3;
		return hash;
	}

	ComPtr<ID3D12Resource> CreateBuffer(uint64_t size)
	{
		D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
			D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
		ComPtr<ID3D12Resource> buffer;
		// Committed resources start zeroed: the tensors' halos stay zero, the kernels never write them
		if (FAILED(port.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
			nullptr, IID_PPV_ARGS(&buffer))))
			return nullptr;
		buffer->SetName(L"dlssg-to-xefg network port");
		return buffer;
	}

	// The kernels a part needs are created on a worker thread; until they're all there the part runs XeFG's own shaders
	struct Job
	{
		uint64_t generation;
		ComPtr<ID3D12Device> device;
		Blob blob;
	};

	struct Queue
	{
		std::mutex mutex; // never held together with lock the other way round: lock, then this
		std::condition_variable wake, idle;
		std::deque<Job> jobs;
		std::set<std::pair<uint64_t, const uint8_t*>> pending; // queued or being created, by generation and blob
		std::atomic_uint32_t total = 0, done = 0;              // of the work since the queue was last empty
		bool started = false;
		bool busy = false; // the worker holds a job
	};

	// Never destroyed, the worker waits on it for the life of the process
	Queue& queue = *new Queue;
	// Counts the port's devices: a job of an older one is dropped instead of written into the port
	std::atomic_uint64_t generation = 0;

	// Set while this thread creates one of the port's own pipelines, which OnPipeline then leaves alone
	thread_local bool creatingKernel = false;

	bool CreateKernel(const Job& job, Kernel& kernel)
	{
		const auto [data, size] = job.blob;
		// DXIL carries its root signature, the SPIR-V kernels' are apart
		Blob rootSignature = job.blob;
		for (const auto& k : PortCoopKernels)
			if (k.blob == data)
				rootSignature = { k.rootSignature, k.size };

		if (FAILED(job.device->CreateRootSignature(0, rootSignature.data, rootSignature.size,
			IID_PPV_ARGS(&kernel.rootSignature))))
			return false;

		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{ kernel.rootSignature.Get(), { data, size } };
		creatingKernel = true;
		const HRESULT result = job.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&kernel.pso));
		creatingKernel = false;
		if (SUCCEEDED(result) && (WaveMatrix::Layout() == WaveMatrix::AmdLayout::Rdna4 ||
			WaveMatrix::Layout() == WaveMatrix::AmdLayout::Rdna3))
		{
			const auto details = NativeAco::QueryDriver(job.device.Get());
			if (details.support == NetworkPort::AcoSupport::Known || details.support == NetworkPort::AcoSupport::Passed)
				PopulateAcoKernel(job.device.Get(), data, kernel);
		}
		return SUCCEEDED(result);
	}

	void Work()
	{
		std::chrono::steady_clock::time_point started;
		uint32_t created = 0;

		for (;;)
		{
			Job job;
			{
				std::unique_lock guard(queue.mutex);
				queue.wake.wait(guard, [] { return !queue.jobs.empty(); });
				job = std::move(queue.jobs.front());
				queue.jobs.pop_front();
				queue.busy = true;
			}

			const bool stale = job.generation != generation;
			Kernel kernel;
			bool ok = true, fallback = false;
			if (!stale)
			{
				if (!created)
					started = std::chrono::steady_clock::now();
				ok = CreateKernel(job, kernel);
				created++;
			}

			{
				std::scoped_lock guard(lock);
				if (job.generation == generation)
				{
					if (ok)
						port.kernels[job.blob.data] = std::move(kernel);
					else if (!(fallback = FallBackKernel(job.blob.data)))
						port.failed = true;
				}
			}

			if (fallback)
				Log::Warn("Network port: optional RDNA4 kernel failed, retrying with the standard kernels");
			else if (!ok && !stale)
				Log::Error("Network port: creating a kernel failed, XeFG's shaders run");

			// Nothing of the job's device is held once the worker is idle (Release waits for that)
			job.device.Reset();
			kernel = {};

			bool drained;
			{
				std::scoped_lock guard(queue.mutex);
				queue.pending.erase({ job.generation, job.blob.data });
				queue.done++;
				if (drained = queue.jobs.empty())
					queue.total = queue.done = 0;
				queue.busy = false;
			}
			queue.idle.notify_all();

			if (drained && created)
			{
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
				Log::Info("Network port: {} kernels created in {:.0f} ms", created, ms);
				created = 0;
			}
		}
	}

	// Queues the kernels that aren't queued yet, with lock held. False: no worker
	bool Enqueue(ID3D12Device* device, const std::vector<Blob>& blobs)
	{
		std::scoped_lock guard(queue.mutex);
		if (!queue.started)
		{
			try
			{
				std::thread(Work).detach();
			}
			catch (const std::exception&)
			{
				return false;
			}
			queue.started = true;
			// The worker runs dll code, which must stay mapped for as long as it does
			PinThisModule();
		}

		for (const auto& blob : blobs)
			if (queue.pending.insert({ generation, blob.data }).second)
			{
				queue.jobs.push_back({ generation, device, blob });
				queue.total++;
			}
		queue.wake.notify_one();
		return true;
	}

	// The kernels are all created. The ones that aren't are queued, with lock held
	bool Ready(ID3D12Device* device, const std::vector<Blob>& blobs)
	{
		std::vector<Blob> missing;
		for (const auto& blob : blobs)
			if (!port.kernels.contains(blob.data))
				missing.push_back(blob);

		if (missing.empty())
			return true;

		if (!Enqueue(device, missing))
		{
			Log::Error("Network port: starting its worker thread failed, XeFG's shaders run");
			port.failed = true;
		}
		return false;
	}

	const Kernel& K(const uint8_t* blob) { return port.kernels.at(blob); }

	// Size classes of the 3x3 convs by tensor width: 1/64 (coarse net) and 1/16 (refinement net) of about 1080p,
	// 1440p, 4K
	int CoarseSizeClass(uint32_t width) { return width <= 32 ? 0 : width <= 48 ? 1 : 2; }
	int RefineSizeClass(uint32_t width) { return width <= 128 ? 0 : width <= 192 ? 1 : 2; }
	// and of the U-Net by the pixels of its half-resolution input (1080p: 518400, 1440p: 921600, 4K: 2073600)
	int UNetSizeClass(uint32_t width, uint32_t height)
	{
		const uint64_t pixels = uint64_t(width) * height;
		return pixels <= 700000 ? 0 : pixels <= 1500000 ? 1 : 2;
	}

	struct ConvConfig
	{
		uint32_t MT, NT, WAVES, KSPLIT;
		uint32_t OC = 0, PX = 0, LANES = 0;
	};

	const PortDotConv& DotConv(ConvKind kind, int sizeClass)
	{
		return PortDotDxilConvs[port.dotTable][int(kind)][sizeClass];
	}

	// Whether path's kernels are LinAlg's for 16x32x8 matrices, which take the 3x3 convs' weights in 16x32 tiles
	// (shaders/PortLinAlg.hlsli)
	bool K32(Path path)
	{
		return path == Path::LinAlg && WaveMatrix::LinAlg() != WaveMatrix::LinAlgShape::M16K16N16;
	}

	// As build.py compiles them
	ConvConfig Config(Path path, ConvKind kind, int sizeClass)
	{
		if (path == Path::CooperativeMatrix)
		{
			const auto& conv = PortCoopConvs[int(kind)][sizeClass];
			return { conv.MT, conv.NT, conv.WAVES, conv.KSPLIT };
		}

		if (path == Path::DotProduct)
		{
			const auto& conv = DotConv(kind, sizeClass);
			return { 0, 0, conv.WAVES, conv.KSPLIT, conv.OC, conv.PX, conv.LANES };
		}

		if (K32(path))
		{
			// [tuning][In224, Stride2In112, In64, Stride2In32][size class], build.py's k32_convs
			constexpr ConvConfig k32[2][4][3] = { {
				{ { 2, 2, 6, 3 }, { 1, 2, 8, 1 }, { 4, 2, 2, 1 } }, { { 2, 2, 6, 3 }, { 1, 2, 4, 1 }, { 4, 2, 2, 1 } },
				{ { 4, 2, 2, 1 }, { 2, 2, 4, 1 }, { 2, 4, 1, 1 } }, { { 2, 2, 1, 1 }, { 2, 2, 1, 1 }, { 2, 2, 1, 1 } }
				}, {
				{ { 2, 2, 3, 3 }, { 2, 2, 6, 3 }, { 2, 2, 3, 3 } }, { { 2, 2, 3, 3 }, { 1, 2, 6, 3 }, { 2, 2, 3, 3 } },
				{ { 2, 1, 8, 1 }, { 2, 2, 1, 1 }, { 4, 2, 1, 1 } }, { { 1, 2, 4, 1 }, { 1, 2, 1, 1 }, { 2, 4, 1, 1 } }
				} };
			return k32[int(WaveMatrix::Tuning())][int(kind)][sizeClass];
		}

		const bool linAlg = path == Path::LinAlg;
		if (kind == ConvKind::In224 || kind == ConvKind::Stride2In112)
		{
			constexpr ConvConfig configs[3] = { { 2, 2, 6, 3 }, { 1, 2, 4, 1 }, { 2, 2, 8, 1 } };
			return sizeClass == 2 && linAlg ? ConvConfig{ 2, 2, 2, 1 } : configs[sizeClass];
		}
		constexpr ConvConfig stride2In32[2][3] = { { { 2, 1, 2, 1 }, { 2, 2, 2, 1 }, { 1, 4, 2, 1 } },
			{ { 1, 2, 2, 1 }, { 2, 2, 2, 1 }, { 1, 2, 2, 1 } } };
		constexpr ConvConfig in64[2][3] = { { { 2, 1, 2, 1 }, { 2, 2, 2, 1 }, { 2, 2, 2, 1 } },
			{ { 2, 1, 2, 1 }, { 1, 2, 4, 1 }, { 1, 2, 2, 1 } } };
		return (kind == ConvKind::In64 ? in64 : stride2In32)[linAlg][sizeClass];
	}

	Blob ConvBlob(Path path, ConvKind kind, int sizeClass, bool early)
	{
#define PORT_CONV(prefix, layer) \
	{ { prefix##layer##Small, sizeof(prefix##layer##Small) }, { prefix##layer##Medium, sizeof(prefix##layer##Medium) }, \
	  { prefix##layer##Large, sizeof(prefix##layer##Large) } }
		static constexpr Blob agsEarly[4][3] = { PORT_CONV(PortConvAgsEarly, In224), PORT_CONV(PortConvAgsEarly, Stride2In112),
			PORT_CONV(PortConvAgsEarly, In64), PORT_CONV(PortConvAgsEarly, Stride2In32) };
		static constexpr Blob ags[4][3] = { PORT_CONV(PortConvAgs, In224), PORT_CONV(PortConvAgs, Stride2In112),
			PORT_CONV(PortConvAgs, In64), PORT_CONV(PortConvAgs, Stride2In32) };
		static constexpr Blob linAlg[4][3] = { PORT_CONV(PortConvLinAlg, In224), PORT_CONV(PortConvLinAlg, Stride2In112),
			PORT_CONV(PortConvLinAlg, In64), PORT_CONV(PortConvLinAlg, Stride2In32) };
		static constexpr Blob linAlgK32[2][4][3] = { { PORT_CONV(PortConvLinAlgK32, In224),
			PORT_CONV(PortConvLinAlgK32, Stride2In112), PORT_CONV(PortConvLinAlgK32, In64),
			PORT_CONV(PortConvLinAlgK32, Stride2In32) }, { PORT_CONV(PortConvLinAlgK32Rtx50, In224),
			PORT_CONV(PortConvLinAlgK32Rtx50, Stride2In112), PORT_CONV(PortConvLinAlgK32Rtx50, In64),
			PORT_CONV(PortConvLinAlgK32Rtx50, Stride2In32) } };
		static constexpr Blob rdna3[4][3] = { PORT_CONV(PortConvRdna3, In224), PORT_CONV(PortConvRdna3, Stride2In112),
			PORT_CONV(PortConvRdna3, In64), PORT_CONV(PortConvRdna3, Stride2In32) };
#ifdef WMMA_EMULATION
		static constexpr Blob rdna3Emu[4][3] = { PORT_CONV(PortConvRdna3Emu, In224),
			PORT_CONV(PortConvRdna3Emu, Stride2In112), PORT_CONV(PortConvRdna3Emu, In64),
			PORT_CONV(PortConvRdna3Emu, Stride2In32) };
		static constexpr Blob linAlgK32Emu[2][4][3] = { { PORT_CONV(PortConvLinAlgK32Emu, In224),
			PORT_CONV(PortConvLinAlgK32Emu, Stride2In112), PORT_CONV(PortConvLinAlgK32Emu, In64),
			PORT_CONV(PortConvLinAlgK32Emu, Stride2In32) }, { PORT_CONV(PortConvLinAlgK32EmuRtx50, In224),
			PORT_CONV(PortConvLinAlgK32EmuRtx50, Stride2In112), PORT_CONV(PortConvLinAlgK32EmuRtx50, In64),
			PORT_CONV(PortConvLinAlgK32EmuRtx50, Stride2In32) } };
#endif
#undef PORT_CONV
		if (path == Path::LinAlg)
		{
			switch (WaveMatrix::LinAlg())
			{
			case WaveMatrix::LinAlgShape::M16K32N8:
				return linAlgK32[int(WaveMatrix::Tuning())][int(kind)][sizeClass];
#ifdef WMMA_EMULATION
			case WaveMatrix::LinAlgShape::M16K32N8Emulated:
				return linAlgK32Emu[int(WaveMatrix::Tuning())][int(kind)][sizeClass];
#endif
			default:
				return linAlg[int(kind)][sizeClass];
			}
		}
		if (path == Path::CooperativeMatrix)
			return { PortCoopConvs[int(kind)][sizeClass].blob, PortCoopConvs[int(kind)][sizeClass].size };
		if (path == Path::DotProduct)
			return { DotConv(kind, sizeClass).blob, DotConv(kind, sizeClass).size };
		switch (WaveMatrix::Layout())
		{
		case WaveMatrix::AmdLayout::Rdna3:
			return rdna3[int(kind)][sizeClass];
#ifdef WMMA_EMULATION
		case WaveMatrix::AmdLayout::Rdna3Emulated:
			return rdna3Emu[int(kind)][sizeClass];
#endif
		default:
			return (early ? agsEarly : ags)[int(kind)][sizeClass];
		}
	}

	// LinAlg's refinement input kernel for the matrices found
	Blob LinAlgRefineIn()
	{
		switch (WaveMatrix::LinAlg())
		{
		case WaveMatrix::LinAlgShape::M16K32N8:
			return B(PortRefineInLinAlgK32);
#ifdef WMMA_EMULATION
		case WaveMatrix::LinAlgShape::M16K32N8Emulated:
			return B(PortRefineInLinAlgK32Emu);
#endif
		default:
			return B(PortRefineInLinAlg);
		}
	}

	// The AMD intrinsics' refinement input kernel for the register layout found
	Blob RefineInBlob()
	{
		switch (WaveMatrix::Layout())
		{
		case WaveMatrix::AmdLayout::Rdna3:
			return B(PortRefineInRdna3);
#ifdef WMMA_EMULATION
		case WaveMatrix::AmdLayout::Rdna3Emulated:
			return B(PortRefineInRdna3Emu);
#endif
		default:
			return B(PortRefineInAgs);
		}
	}

	// The U-Net's kernels per size class and layer
	const PortUNetVariant (*UNetVariants(Path path, bool early))[12]
	{
		if (path == Path::LinAlg)
		{
			switch (WaveMatrix::LinAlg())
			{
			case WaveMatrix::LinAlgShape::M16K32N8:
				return WaveMatrix::Tuning() == WaveMatrix::LinAlgTuning::Rtx50 ? PortUNetLinAlgK32Rtx50Layers :
					PortUNetLinAlgK32Layers;
#ifdef WMMA_EMULATION
			case WaveMatrix::LinAlgShape::M16K32N8Emulated:
				return WaveMatrix::Tuning() == WaveMatrix::LinAlgTuning::Rtx50 ? PortUNetLinAlgK32EmuRtx50Layers :
					PortUNetLinAlgK32EmuLayers;
#endif
			default:
				return PortUNetLinAlgLayers;
			}
		}
		if (path == Path::CooperativeMatrix)
			return PortUNetCoopLayers;

		switch (WaveMatrix::Layout())
		{
		case WaveMatrix::AmdLayout::Rdna3:
			return PortUNetRdna3Layers;
#ifdef WMMA_EMULATION
		case WaveMatrix::AmdLayout::Rdna3Emulated:
			return PortUNetRdna3EmuLayers;
#endif
		default:
			return early ? PortUNetAgsEarlyLayers : PortUNetAgsLayers;
		}
	}

	// Build 35 SetFailed: only a distinct early blob can retry on the standard set.
	// Several entries intentionally alias the standard kernel.
	bool FallBackKernel(const uint8_t* blob)
	{
		if (blob == PortUNetUpQuad || blob == PortUNetUpTexQuad)
		{
			port.quadUps = false;
			return true;
		}
		for (int size = 0; size < 3; size++)
		{
			for (const auto kind : { ConvKind::In224, ConvKind::Stride2In112, ConvKind::In64, ConvKind::Stride2In32 })
				if (blob == ConvBlob(Path::AmdIntrinsics, kind, size, true).data &&
					blob != ConvBlob(Path::AmdIntrinsics, kind, size, false).data)
				{
					port.earlyLoads = false;
					return true;
				}
			for (int layer = 0; layer < 12; layer++)
				if (blob == PortUNetAgsEarlyLayers[size][layer].blob && blob != PortUNetAgsLayers[size][layer].blob)
				{
					port.earlyLoads = false;
					return true;
				}
		}
		return false;
	}

	bool Early(Path path)
	{
		return port.earlyLoads && path == Path::AmdIntrinsics && WaveMatrix::Layout() == WaveMatrix::AmdLayout::Rdna4;
	}

	// PortUNetConvDot.comp's (and .hlsl's) groups along x for outW x outH output pixels (its header comment)
	uint32_t UNetDotGroups(const PortUNetDotVariant& v, uint32_t outW, uint32_t outH)
	{
		const auto up = [](uint32_t a, uint32_t b) { return (a + b - 1) / b; };
		const uint32_t threads = v.LANES * v.WAVES / (v.OSPLIT * v.BSPLIT);
		if (v.TW)
		{
			const uint32_t tileW = v.patch ? v.TW * v.PX : v.TW, tileH = v.patch ? threads / v.TW : threads * v.PX / v.TW;
			return up(outW, tileW) * up(outH, tileH);
		}
		return v.patch ? up(up(outW, v.PX) * outH, threads) : up(outW * outH, threads * v.PX);
	}

	// Moves the port to a device. Its kernels come from the worker as they're needed (Ready)
	bool Prepare(ID3D12Device* device)
	{
		if (port.device == device)
			return !port.failed;

		for (auto& recorded : recordedPath)
			recorded.store(Path::None, std::memory_order_relaxed);
		g_acoActive.store(false, std::memory_order_relaxed);
		g_acoTarget.store("none", std::memory_order_relaxed);
		port = Port{};
		port.device = device;
		generation++;
		port.increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		port.dotTable = WaveMatrix::DotWaveSize() == 64;
		if (WaveMatrix::IsRdna4(device))
		{
			char setting[8]{};
			port.earlyLoads = !GetEnvironmentVariableA("DLSSG_TO_XEFG_EARLY_LOADS", setting, sizeof(setting)) || setting[0] != '0';
			port.quadUps = !GetEnvironmentVariableA("DLSSG_TO_XEFG_QUAD_UPS", setting, sizeof(setting)) || setting[0] != '0';
		}
		if (!(port.magic = CreateBuffer(4096)))
		{
			port.failed = true;
			Log::Error("Network port: creating its buffers failed, XeFG's shaders run");
		}

		return !port.failed;
	}

	// XeFG's descriptor for register reg of type type in the captured dispatch
	template<class Bindings>
	D3D12_GPU_DESCRIPTOR_HANDLE Descriptor(const Bindings& c, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg)
	{
		for (UINT i = 0; i < c.shader->params.size(); i++)
		{
			const auto& p = c.shader->params[i];
			auto arg = c.args.find(i);
			if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || arg == c.args.end())
				continue;
			for (const auto& r : p.ranges)
				if (r.type == type && r.space == 0 && reg >= r.base && reg - r.base < r.count)
					return { arg->second.value + uint64_t(r.offset + reg - r.base) * port.increment };
		}
		return { 0 };
	}

	constexpr auto Srv = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	constexpr auto Uav = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;

	// XeFG's root constants (b0) of the captured dispatch
	const std::vector<uint32_t>* Constants(const Capture& c)
	{
		for (UINT i = 0; i < c.shader->params.size(); i++)
		{
			const auto& p = c.shader->params[i];
			auto arg = c.args.find(i);
			if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && p.reg == 0 && p.space == 0 && arg != c.args.end())
				return &arg->second.constants;
		}
		return nullptr;
	}

	// XeFG's root constants of every captured dispatch, at least count words each
	bool AllConstants(const std::vector<Capture>& c, const std::vector<uint32_t>* (&k)[Layers], const uint32_t (&count)[Layers])
	{
		for (uint32_t i = 0; i < Layers; i++)
			if (k[i] = Constants(c[i]); !k[i] || k[i]->size() < count[i])
				return false;
		return true;
	}

	void UavBarrier(ID3D12GraphicsCommandList* list)
	{
		D3D12_RESOURCE_BARRIER b{ D3D12_RESOURCE_BARRIER_TYPE_UAV };
		barrier(list, 1, &b);
		if (auto* r = On(list); r && r->probe)
			++r->probe->barriers;
	}

	void Use(ID3D12GraphicsCommandList* list, const Kernel& kernel)
	{
		setRootSignature(list, kernel.rootSignature.Get());
		setPipelineState(list, kernel.pso.Get());
	}

	// The cooperative matrices of list's device have the kernels' layout. Until the self-test has answered they don't:
	// it's recorded into list once its kernel is there, and read on a later recording, when the GPU has run it
	bool MatricesTested(ID3D12GraphicsCommandList* list)
	{
		std::scoped_lock guard(lock);
		ComPtr<ID3D12Device> device;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !Prepare(device.Get()))
			return false;

		constexpr uint32_t Words = 33, Sentinel = 0xD0E5 | 32 << 16, WaitFrames = 240;
		if (port.matrixTest == MatrixTest::NotRun && Ready(device.Get(), { B(PortMatrixSelfTest) }))
		{
			D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
			D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
				D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
			// Only D3D12OnVk takes a shader's writes into mapped memory, and only it has cooperative matrices
			if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
				nullptr, IID_PPV_ARGS(&port.matrixTestOut))))
			{
				port.matrixTest = MatrixTest::Failed;
				Log::Error("Network port: creating the matrix self-test's buffer failed, XeFG's shaders run");
				return false;
			}

			Use(list, K(PortMatrixSelfTest));
			setUav(list, 0, port.matrixTestOut->GetGPUVirtualAddress());
			dispatch(list, 1, 1, 1);
			UavBarrier(list);
			port.matrixTest = MatrixTest::Recorded;
		}
		else if (port.matrixTest == MatrixTest::Recorded)
		{
			const uint32_t* words = nullptr;
			if (FAILED(port.matrixTestOut->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint32_t**>(&words)))))
				words = nullptr;

			if (words && words[Words - 1] == Sentinel)
			{
				const bool ok = std::all_of(words, words + Words - 1, [](uint32_t w) { return w >> 16 == 0x600D; });
				port.matrixTest = ok ? MatrixTest::Passed : MatrixTest::Failed;
				if (ok)
					Log::Info("Network port: cooperative matrices have the kernels' layout");
				else
					Log::Warn("Network port: cooperative matrices have another layout ({:08X} {:08X} .. {:08X}), XeFG's "
						"shaders run", words[0], words[1], words[31]);
			}
			else if (!words || ++port.matrixTestFrames > WaitFrames)
			{
				port.matrixTest = MatrixTest::Failed;
				Log::Warn("Network port: the cooperative matrix self-test never answered, XeFG's shaders run");
			}
		}

		return port.matrixTest == MatrixTest::Passed;
	}

	void PopulateAcoKernel(ID3D12Device* device, const uint8_t* data, Kernel& kernel)
	{
		if (!device || !data || kernel.acoAttempted)
			return;
		kernel.acoAttempted = true;
		auto load = [&](WORD id, UINT threads, NativeAco::Pipeline& dst) {
			dst = NativeAco::Import(device, NativeAco::kRootNetwork, id, threads, 1);
		};
		const uint8_t* const repacks[8] = {
			PortRepack6468, PortRepackConv, PortRepackParams, PortRepackHead,
			PortRepackHeadBias, PortRepack16432, PortRepackUNet, PortRepackUNetParams
		};
		for (uint16_t i = 0; i < 8; ++i)
		{
			if (data == repacks[i])
			{
				kernel.acoRepackIdx = i;
				load(WORD(530 + i), 64, kernel.acoDedicated);
				return;
			}
		}
		if (data == PortCoarseIn) { load(541, 128, kernel.acoDedicated); return; }
		if (data == PortCoarseHead) { load(542, 128, kernel.acoDedicated); return; }
		if (data == RefineInBlob().data) { load(610, 128, kernel.acoRefineRow); return; }
		if (data == PortRefineHead) { load(613, 128, kernel.acoRefineRow); return; }

		for (int sc = 0; sc < 3; ++sc)
		{
			for (bool early : { false, true })
			{
				if (data == ConvBlob(Path::AmdIntrinsics, ConvKind::Stride2In112, sc, early).data)
				{
					load(505, 128, kernel.acoDedicated);
					return;
				}
				if (data == ConvBlob(Path::AmdIntrinsics, ConvKind::In224, sc, early).data)
				{
					load(653, 128, kernel.acoCoarseRows);
					return;
				}
				if (data == ConvBlob(Path::AmdIntrinsics, ConvKind::Stride2In32, sc, early).data)
				{
					load(611, 128, kernel.acoRefineRow);
					return;
				}
				if (data == ConvBlob(Path::AmdIntrinsics, ConvKind::In64, sc, early).data)
				{
					load(612, 128, kernel.acoRefineRow);
					return;
				}
			}
		}

		const auto matchUNetTable = [&](const PortUNetVariant (*table)[12]) -> bool {
			for (int sc = 0; sc < 3; ++sc)
			{
				for (uint32_t i = 0; i <= 10; ++i)
				{
					if (table[sc][i].blob == data)
					{
						if (i <= 3)
							load(WORD(645 + i), 128, kernel.acoColumnPool);
						else if (i % 2 == 0)
							load(WORD(641 + (i - 4) / 2), 128, kernel.acoColumnLoad);
						else if (i == 5 || i == 7 || i == 9)
							load(WORD(669 + (i - 5) / 2), 128, kernel.acoPaddedDecoder);
						return true;
					}
				}
			}
			return false;
		};
		if (matchUNetTable(PortUNetAgsLayers)) return;
		if (matchUNetTable(PortUNetAgsEarlyLayers)) return;
		matchUNetTable(PortUNetRdna3Layers);
	}

	bool EnsureAcoReady(ID3D12Device* device, bool requested)
	{
		if (!requested)
		{
			g_acoActive.store(false, std::memory_order_relaxed);
			return false;
		}
		if (!port.acoTested)
		{
			port.acoTested = true;
			port.acoSupport = NativeAco::TestDriver(device);
			const auto details = NativeAco::QueryDriver(device);
			g_acoTarget.store(NativeAco::TargetName(details.expected, details.deviceId), std::memory_order_relaxed);
		}
		if (port.acoSupport != NetworkPort::AcoSupport::Known &&
			port.acoSupport != NetworkPort::AcoSupport::Passed)
		{
			g_acoActive.store(false, std::memory_order_relaxed);
			return false;
		}
		for (auto& [blob, k] : port.kernels)
			if (!k.acoAttempted)
				PopulateAcoKernel(device, blob, k);
		return true;
	}

	struct NativeArgs
	{
		UINT words[48]{};

		void Buffer(UINT slot, ID3D12Resource* resource, UINT offset = 0)
		{
			const auto va = resource->GetGPUVirtualAddress() + offset;
			UINT* descriptor = words + 16 + 4 * slot;
			descriptor[0] = UINT(va);
			descriptor[1] = UINT(va >> 32) & 0xffffu;
			descriptor[2] = UINT(std::min<UINT64>(resource->GetDesc().Width - offset, UINT_MAX));
			descriptor[3] = 0x22014facu;
		}

		void Bind(ID3D12GraphicsCommandList* list, const NativeAco::Pipeline& pipeline, UINT usedSlots) const
		{
			setRootSignature(list, pipeline.root.Get());
			setPipelineState(list, pipeline.pso.Get());
			setConstants(list, 0, 16 + 4 * usedSlots, words, 0);
		}
	};

	struct TableBind { UINT slot; D3D12_GPU_DESCRIPTOR_HANDLE handle; };

	template<size_t N>
	bool AcoEdgePass(ID3D12GraphicsCommandList* list, const NativeAco::Pipeline& pipeline, const UINT (&constants)[N],
		std::initializer_list<ID3D12Resource*> buffers, std::initializer_list<TableBind> tables,
		UINT x, UINT y, UINT z)
	{
		if (!pipeline.Active())
			return false;
		NativeArgs args;
		std::copy_n(constants, N, args.words);
		UINT slot = 0;
		for (auto* buffer : buffers)
			args.Buffer(slot++, buffer);
		args.Bind(list, pipeline, slot);
		for (const auto& t : tables)
			setTable(list, t.slot, t.handle);
		dispatch(list, x, y, z);
		g_acoActive.store(true, std::memory_order_relaxed);
		return true;
	}

	// halo: rows of zeros around the image (the U-Net's pooling convs read 2 past it)
	bool EnsureTensor(Tensor& t, uint32_t width, uint32_t height, uint32_t channels, uint32_t halo = 2,
		TensorOrder order = TensorOrder::Planar)
	{
		const uint32_t pitch = order == TensorOrder::Planar ? (width + 15) / 16 * 16 + 18 : (width + 24 + 15) / 16 * 16;
		if (t.buffer && t.width == width && t.height == height && t.channels == channels &&
			t.rows == height + halo && t.order == order && t.padded == pitch)
			return true;
		if (t.buffer)
			port.retired.push_back(std::move(t.buffer));
		t = { nullptr, width, height, channels, pitch, height + halo, order };
		// The tail takes the reads of pixels past the image and the convs' stores of lanes outside it
		t.buffer = CreateBuffer(uint64_t(channels / 16) * t.rows * t.padded * 16 + 65536);
		return t.buffer != nullptr;
	}

	// One repacking dispatch (PortCoarse.hlsl KIND 10..15): count threads, XeFG's buffers t0 / t1 -> out
	void Repack(ID3D12GraphicsCommandList* list, const Kernel& kernel, ID3D12Resource* out, uint32_t count,
		uint32_t cout, uint32_t chunks, uint32_t group, D3D12_GPU_DESCRIPTOR_HANDLE t0, D3D12_GPU_DESCRIPTOR_HANDLE t1 = {},
		bool useAco = false)
	{
		if (useAco && kernel.acoDedicated.Active() && kernel.acoRepackIdx < 8)
		{
			constexpr UINT perLane[8] = { 4, 16, 4, 4, 4, 8, 16, 8 };
			const UINT n = count / perLane[kernel.acoRepackIdx];
			NativeArgs args{ n, cout, chunks, group };
			args.Buffer(0, out);
			args.Bind(list, kernel.acoDedicated, 1);
			setTable(list, 2, t0);
			if (t1.ptr)
				setTable(list, 3, t1);
			dispatch(list, (n + 63) / 64, 1, 1);
			g_acoActive.store(true, std::memory_order_relaxed);
			return;
		}
		Use(list, kernel);
		const uint32_t constants[4] = { count, cout, chunks, group };
		setConstants(list, 0, 4, constants, 0);
		setTable(list, 1, t0);
		setTable(list, 2, t1.ptr ? t1 : t0);
		setUav(list, 3, out->GetGPUVirtualAddress());
		dispatch(list, (count + 63) / 64, 1, 1);
	}

	// A layer's buffers; the ones it had (another weight layout's) may still be in flight
	bool CreateLayer(Part& part, uint32_t i, uint64_t weightBytes, uint64_t paramBytes)
	{
		if (part.weights[i])
			port.retired.push_back(std::move(part.weights[i]));
		if (part.params[i])
			port.retired.push_back(std::move(part.params[i]));
		part.weights[i] = CreateBuffer(weightBytes);
		part.params[i] = CreateBuffer(paramBytes);
		return part.weights[i] && part.params[i];
	}

	// Whether part's weights are repacked for path's kernels: the LinAlg 16x32x8 ones take other tiles than the rest
	bool Repacked(const Part& part, Path path)
	{
		return part.repacked && part.k32 == K32(path);
	}

	// The repacked buffers are read-only from here on: after each ExecuteCommandLists they decay to common and get
	// promoted on reads
	void ToRead(ID3D12GraphicsCommandList* list, Part& part, bool k32)
	{
		part.k32 = k32;
		std::vector<D3D12_RESOURCE_BARRIER> barriers;
		for (uint32_t i = 0; i < UNetLayers; i++)
			for (ID3D12Resource* r : { part.weights[i].Get(), part.params[i].Get() })
				if (r)
				{
					D3D12_RESOURCE_BARRIER b{ D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
					b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
					barriers.push_back(b);
				}
		barrier(list, UINT(barriers.size()), barriers.data());
		part.repacked = true;
	}

	// One of the port's 3x3 convs (PortConv.hlsl, PortConvDot.comp / .hlsl) from tensor src to dst, UAV barrier after it
	void RecordConv(ID3D12GraphicsCommandList* list, Path path, const Kernel& kernel, const ConvConfig& cfg,
		const Tensor& src, const Tensor& dst, ID3D12Resource* weights, ID3D12Resource* params, uint32_t posScale,
		uint32_t shifts, uint32_t clamp, bool useAco = false)
	{
		if (useAco && path == Path::AmdIntrinsics && dst.order == src.order)
		{
			const NativeAco::Pipeline* selected = nullptr;
			if (dst.order == TensorOrder::ChannelRow && kernel.acoRefineRow.Active())
				selected = &kernel.acoRefineRow;
			else if (dst.order == TensorOrder::Planar && kernel.acoCoarseRows.Active())
				selected = &kernel.acoCoarseRows;
			else if (dst.order == TensorOrder::Planar && kernel.acoDedicated.Active())
				selected = &kernel.acoDedicated;
			if (selected)
			{
				NativeArgs args{ dst.width, dst.height, dst.padded, dst.rows, posScale, shifts, clamp,
					src.width, src.height, src.padded, src.rows };
				args.Buffer(0, weights);
				args.Buffer(1, params);
				args.Buffer(2, dst.buffer.Get());
				args.Buffer(3, src.buffer.Get());
				args.Bind(list, *selected, 4);
				if (selected == &kernel.acoRefineRow)
					dispatch(list, (dst.width + 15) / 16, (dst.height + 3) / 4, 1);
				else if (selected == &kernel.acoCoarseRows)
					dispatch(list, (dst.width + 15) / 16, (dst.height + 3) / 4, (dst.channels + 63) / 64);
				else
					dispatch(list, (dst.width + 3) / 4, (dst.height + 3) / 4, (dst.channels + 63) / 64);
				g_acoActive.store(true, std::memory_order_relaxed);
				UavBarrier(list);
				return;
			}
		}
		Use(list, kernel);
		const bool dot = path == Path::DotProduct;
		const uint32_t unitsX = dot ? 0 : ((dst.width + 15) / 16 + cfg.MT - 1) / cfg.MT;
		const uint32_t k[12] = { dst.width, dst.height, dst.padded, posScale, shifts, unitsX, src.height, src.padded,
			clamp, 0, 0, 0 };
		setConstants(list, 0, 12, k, 0);
		setUav(list, 1, src.buffer->GetGPUVirtualAddress());
		setSrv(list, 2, weights->GetGPUVirtualAddress());
		setSrv(list, 3, params->GetGPUVirtualAddress());
		setUav(list, 4, dst.buffer->GetGPUVirtualAddress());
		if (path == Path::AmdIntrinsics)
			setUav(list, 5, port.magic->GetGPUVirtualAddress());
		if (dot)
		{
			// Pixels of the row-major image and OC output channels per group
			const uint32_t pixels = cfg.LANES * cfg.WAVES / cfg.KSPLIT * cfg.PX;
			dispatch(list, (dst.width * dst.height + pixels - 1) / pixels, dst.channels / cfg.OC, 1);
		}
		else
		{
			const uint32_t perGroup = cfg.WAVES / cfg.KSPLIT;
			dispatch(list, (unitsX * dst.height + perGroup - 1) / perGroup, dst.channels / 16 / cfg.NT, 1);
		}
		UavBarrier(list);
	}

	// XeFG's weights of the coarse net -> the port's layouts, on the GPU, once, in the game's list ahead of the chain
	bool RepackCoarse(ID3D12GraphicsCommandList* list, const std::vector<Capture>& c, bool k32)
	{
		auto& part = port.coarse;
		for (uint32_t i = 0; i < Layers; i++)
		{
			const auto& l = c[i];
			const auto w = Descriptor(l, Srv, i == 8 ? 2 : 1);
			const auto bias = Descriptor(l, Srv, i == 8 ? 3 : 2);
			const auto neg = Descriptor(l, Srv, 3);
			if (!w.ptr || !bias.ptr || (i < 8 && !neg.ptr))
				return false;

			const uint32_t cout = i == 0 ? 128 : i == 8 ? 20 : 224, chunks = i == 1 ? 7 : 14;
			// The 3x3 convs' tiles: 9 taps of 16 bytes per chunk and output channel, or (k32) 6 steps of 32
			const uint64_t weightBytes = i == 0 ? 128 * 9 * 4 : i == 8 ? 20 * 56 * 4 :
				uint64_t(cout) * chunks * (k32 ? 6 * 32 : 9 * 16);
			if (!CreateLayer(part, i, weightBytes, i == 8 ? 20 * 4 : cout * 8))
				return false;

			const uint32_t dwords = uint32_t(weightBytes / 4);
			if (i == 0)
				Repack(list, K(PortRepack6468), part.weights[i].Get(), dwords, cout, 0, 0, w);
			else if (i == 8)
				Repack(list, K(PortRepackHead), part.weights[i].Get(), dwords, cout, 0, 0, w);
			else
				Repack(list, k32 ? K(PortRepackConvK32) : K(PortRepackConv), part.weights[i].Get(), dwords, cout, chunks,
					8, w);

			if (i == 8)
				Repack(list, K(PortRepackHeadBias), part.params[i].Get(), 20, 20, 0, 0, bias);
			else
				Repack(list, K(PortRepackParams), part.params[i].Get(), cout, cout, 0, 0, bias, neg);
		}
		ToRead(list, part, k32);
		return true;
	}

	// NotReady: kernels are still being created, nothing recorded
	enum class Result { Failed, NotReady, Done };

	// The captured coarse net, the port's way. Failed: nothing recorded
	Result RecordCoarse(Recording& r)
	{
		// Before any descriptor offset: it sets the descriptor size
		ComPtr<ID3D12Device> device;
		if (FAILED(r.list->GetDevice(IID_PPV_ARGS(&device))) || !Prepare(device.Get()))
			return Result::Failed;

		const auto& c = r.captured;
		const std::vector<uint32_t>* k[Layers];
		const auto features = Descriptor(c[0], Srv, 0);
		const auto flow = Descriptor(c[8], Uav, 0);
		if (!AllConstants(c, k, { 12, 11, 11, 11, 11, 11, 11, 11, 9 }) || !features.ptr || !flow.ptr)
			return Result::Failed;

		const auto& k0 = *k[0];
		const uint32_t w0 = k0[4], h0 = k0[5], w1 = (*k[1])[4], h1 = (*k[1])[5];
		const int sizeClass = CoarseSizeClass(w1);
		const Blob convDown = ConvBlob(r.path, ConvKind::Stride2In112, sizeClass, Early(r.path));
		const Blob conv = ConvBlob(r.path, ConvKind::In224, sizeClass, Early(r.path));
		const bool k32 = K32(r.path);
		if (!Ready(device.Get(), { B(PortCoarseIn), B(PortCoarseHead), B(PortRepack6468),
			k32 ? B(PortRepackConvK32) : B(PortRepackConv), B(PortRepackParams), B(PortRepackHead),
			B(PortRepackHeadBias), convDown, conv }))
			return Result::NotReady;

		auto& part = port.coarse;
		auto& t = part.tensors;
		if (!EnsureTensor(t[0], w0, h0, 128))
			return Result::Failed;
		for (uint32_t i = 1; i < 8; i++)
			if (!EnsureTensor(t[i], w1, h1, 224))
				return Result::Failed;

		auto list = r.list;
		const bool useAco = (r.path == Path::AmdIntrinsics) && EnsureAcoReady(device.Get(), r.nativeAco);
		if (!Repacked(part, r.path) && !RepackCoarse(list, c, k32))
			return Result::Failed;

		if (!part.logged)
		{
			part.logged = true;
			Log::Info("Network port ({}): coarse flow net {}x{} -> {}x{} -> {}x{} on the port's kernels",
				PathName(r.path), k0[2], k0[3], w0, h0, w1, h1);
		}

		UavBarrier(list);

		// 6468: features + t -> 128 channels
		const uint32_t c0[12] = { w0, h0, t[0].padded, k0[9], k0[10], k0[2], k0[3], k0[6], k0[7], k0[11],
			c[0].shader->clamp, 0 };
		if (!(useAco && AcoEdgePass(list, K(PortCoarseIn).acoDedicated, c0,
			{ part.weights[0].Get(), part.params[0].Get(), t[0].buffer.Get() }, { { 1, features } },
			(w0 + 3) / 4, (h0 + 3) / 4, 2)))
		{
			Use(list, K(PortCoarseIn));
			setConstants(list, 0, 12, c0, 0);
			setTable(list, 1, features);
			setSrv(list, 2, part.weights[0]->GetGPUVirtualAddress());
			setSrv(list, 3, part.params[0]->GetGPUVirtualAddress());
			setUav(list, 4, t[0].buffer->GetGPUVirtualAddress());
			dispatch(list, (w0 * h0 + 63) / 64, 128 / 16, 1);
		}
		UavBarrier(list);

		// 11764 and 12068 x6: 3x3 convs on wave matrices or dot products
		for (uint32_t i = 1; i < 8; i++)
			RecordConv(list, r.path, K(i == 1 ? convDown.data : conv.data),
				Config(r.path, i == 1 ? ConvKind::Stride2In112 : ConvKind::In224, sizeClass), t[i - 1], t[i],
				part.weights[i].Get(), part.params[i].Get(), (*k[i])[9], (*k[i])[10], c[i].shader->clamp, useAco);

		// 6972: head on (last + first 224-channel tensor) -> XeFG's flow buffer
		const auto& kh = *k[8];
		const uint32_t ch[12] = { t[7].width, t[7].height, kh[2], kh[7], kh[8], t[7].padded, t[1].padded,
			c[8].shader->clamp, 0, 0, 0, 0 };
		if (!(useAco && AcoEdgePass(list, K(PortCoarseHead).acoDedicated, ch,
			{ t[7].buffer.Get(), t[1].buffer.Get(), part.weights[8].Get(), part.params[8].Get() }, { { 4, flow } },
			((kh[2] / 2) * t[7].height + 7) / 8, 1, 1)))
		{
			Use(list, K(PortCoarseHead));
			setConstants(list, 0, 12, ch, 0);
			setUav(list, 1, t[7].buffer->GetGPUVirtualAddress());
			setUav(list, 2, t[1].buffer->GetGPUVirtualAddress());
			setSrv(list, 3, part.weights[8]->GetGPUVirtualAddress());
			setSrv(list, 4, part.params[8]->GetGPUVirtualAddress());
			setTable(list, 5, flow);
			dispatch(list, kh[2] / 2 * t[7].height, 1, 1);
		}
		UavBarrier(list);
		return Result::Done;
	}

	// XeFG's weights of the refinement net's layers 0..7 -> the port's layouts (5860 reads XeFG's own)
	bool RepackRefine(ID3D12GraphicsCommandList* list, const std::vector<Capture>& c, bool k32)
	{
		auto& part = port.refine;
		for (uint32_t i = 0; i < 8; i++)
		{
			const auto w = Descriptor(c[i], Srv, 1), bias = Descriptor(c[i], Srv, 2), neg = Descriptor(c[i], Srv, 3);
			if (!w.ptr || !bias.ptr || !neg.ptr)
				return false;

			const uint32_t cout = i == 0 ? 32 : 64, chunks = i == 1 ? 2 : 4;
			const uint64_t weightBytes = i == 0 ? cout * 10 * 8 : uint64_t(cout) * chunks * (k32 ? 6 * 32 : 9 * 16);
			// The 16x32x8 input kernel's last A row reads 16 bytes past 16432's weights
			if (!CreateLayer(part, i, weightBytes + (i == 0 ? 16 : 0), cout * 8))
				return false;

			if (i == 0)
				Repack(list, K(PortRepack16432), part.weights[i].Get(), uint32_t(weightBytes / 4), cout, 0, 0, w);
			else
				Repack(list, k32 ? K(PortRepackConvK32) : K(PortRepackConv), part.weights[i].Get(),
					uint32_t(weightBytes / 4), cout, chunks, 16, w);
			Repack(list, K(PortRepackParams), part.params[i].Get(), cout, cout, 0, 0, bias, neg);
		}
		ToRead(list, part, k32);
		return true;
	}

	// The captured refinement net, the port's way. Failed: nothing recorded
	Result RecordRefine(Recording& r)
	{
		ComPtr<ID3D12Device> device;
		if (FAILED(r.list->GetDevice(IID_PPV_ARGS(&device))) || !Prepare(device.Get()))
			return Result::Failed;

		const auto& c = r.captured;
		const std::vector<uint32_t>* k[Layers];
		const auto flow = Descriptor(c[0], Srv, 0), features = Descriptor(c[0], Srv, 4);
		const auto headWeights = Descriptor(c[8], Srv, 2), headBias = Descriptor(c[8], Srv, 3);
		const auto out = Descriptor(c[8], Uav, 0);
		if (!AllConstants(c, k, { 12, 11, 11, 11, 11, 11, 11, 11, 9 }) || !flow.ptr || !features.ptr ||
			!headWeights.ptr || !headBias.ptr || !out.ptr)
			return Result::Failed;

		const auto& k0 = *k[0];
		const uint32_t w0 = k0[4], h0 = k0[5], w1 = (*k[1])[4], h1 = (*k[1])[5];
		for (uint32_t i = 2; i < 8; i++)
			if ((*k[i])[4] != w1 || (*k[i])[5] != h1)
				return Result::Failed;

		const int sizeClass = RefineSizeClass(w1);
		const bool k32 = K32(r.path);
		const Blob in = r.path == Path::LinAlg ? LinAlgRefineIn()
			: r.path == Path::CooperativeMatrix ? B(PortRefineInCoop)
			: r.path == Path::DotProduct ? B(PortRefineInDot) : RefineInBlob();
		const Blob convDown = ConvBlob(r.path, ConvKind::Stride2In32, sizeClass, Early(r.path));
		const Blob conv = ConvBlob(r.path, ConvKind::In64, sizeClass, Early(r.path));
		if (!Ready(device.Get(), { B(PortRefineHead), B(PortRepack16432), k32 ? B(PortRepackConvK32) : B(PortRepackConv),
			B(PortRepackParams), in, convDown, conv }))
			return Result::NotReady;

		auto& part = port.refine;
		const bool useAco = (r.path == Path::AmdIntrinsics) && EnsureAcoReady(device.Get(), r.nativeAco);
		const bool useAcoRow = useAco && K(in.data).acoRefineRow.Active() &&
			K(convDown.data).acoRefineRow.Active() && K(conv.data).acoRefineRow.Active() &&
			K(PortRefineHead).acoRefineRow.Active();
		const TensorOrder order = useAcoRow ? TensorOrder::ChannelRow : TensorOrder::Planar;
		Tensor* t = useAcoRow ? port.refineRowTensors : part.tensors;
		if (!EnsureTensor(t[0], w0, h0, 32, 2, order))
			return Result::Failed;
		for (uint32_t i = 1; i < 8; i++)
			if (!EnsureTensor(t[i], w1, h1, 64, 2, order))
				return Result::Failed;

		auto list = r.list;
		if (!Repacked(part, r.path) && !RepackRefine(list, c, k32))
			return Result::Failed;

		if (!part.logged)
		{
			part.logged = true;
			Log::Info("Network port ({}): refinement flow net {}x{} -> {}x{} on the port's kernels",
				PathName(r.path), w0, h0, w1, h1);
		}

		UavBarrier(list);

		// 16432: warped features + 1/4 flow + t -> 32 channels, on wave matrices or (one thread per pixel and 16
		// channels) dot products
		uint32_t c0[16] = {};
		std::copy_n(k0.begin(), 12, c0);
		c0[12] = t[0].padded, c0[13] = (w0 + 15) / 16;
		if (!(useAcoRow && AcoEdgePass(list, K(in.data).acoRefineRow, c0,
			{ part.weights[0].Get(), part.params[0].Get(), t[0].buffer.Get() }, { { 1, flow }, { 2, features } },
			(w0 + 7) / 8, (h0 + 3) / 4, 1)))
		{
			Use(list, K(in.data));
			setConstants(list, 0, 16, c0, 0);
			setTable(list, 1, flow);
			setTable(list, 2, features);
			setSrv(list, 3, part.weights[0]->GetGPUVirtualAddress());
			setSrv(list, 4, part.params[0]->GetGPUVirtualAddress());
			setUav(list, 5, t[0].buffer->GetGPUVirtualAddress());
			if (r.path == Path::AmdIntrinsics)
				setUav(list, 6, port.magic->GetGPUVirtualAddress());
			if (r.path == Path::DotProduct)
				dispatch(list, (w0 * h0 + 63) / 64, 32 / 16, 1);
			else
				dispatch(list, (c0[13] * h0 + 3) / 4, 1, 1);
		}
		UavBarrier(list);

		// 20336 and 20832 x6
		for (uint32_t i = 1; i < 8; i++)
			RecordConv(list, r.path, K(i == 1 ? convDown.data : conv.data),
				Config(r.path, i == 1 ? ConvKind::Stride2In32 : ConvKind::In64, sizeClass), t[i - 1], t[i],
				part.weights[i].Get(), part.params[i].Get(), (*k[i])[9], (*k[i])[10], c[i].shader->clamp, useAcoRow);

		// 5860: head on (last + first 64-channel tensor) -> XeFG's flow buffer
		const auto& kh = *k[8];
		uint32_t ch[16] = {};
		std::copy_n(kh.begin(), (std::min)(kh.size(), size_t(12)), ch);
		// XeFG's threads: 8 x 8 per group of its dispatch
		const uint32_t gx = c[8].groups[0] * 8, gy = c[8].groups[1] * 8;
		const uint32_t headH = (std::min)(kh[5] / 2, gy);
		ch[12] = t[7].padded, ch[13] = t[1].padded, ch[14] = h1, ch[15] = gx | gy << 16;
		if (!(useAcoRow && AcoEdgePass(list, K(PortRefineHead).acoRefineRow, ch,
			{ t[7].buffer.Get(), t[1].buffer.Get() }, { { 1, headWeights }, { 2, headBias }, { 4, out } },
			(gx + 15) / 16, (headH + 3) / 4, 1)))
		{
			Use(list, K(PortRefineHead));
			setConstants(list, 0, 16, ch, 0);
			setUav(list, 1, t[7].buffer->GetGPUVirtualAddress());
			setUav(list, 2, t[1].buffer->GetGPUVirtualAddress());
			setTable(list, 3, headWeights);
			setTable(list, 4, headBias);
			setTable(list, 5, out);
			dispatch(list, (gx * headH * 4 + 63) / 64, 1, 1);
		}
		UavBarrier(list);
		return Result::Done;
	}

	// The U-Net's layers: channels, kind, the layer whose output an up layer adds (-1: XeFG's input texture)
	enum class UNetKind : uint8_t { Pool, Conv, Up };

	struct UNetLayer
	{
		uint32_t cin, cout;
		UNetKind kind;
		int skip;
	};

	constexpr UNetLayer UNetDefs[UNetLayers] = {
		{ 16, 16, UNetKind::Pool, 0 }, { 16, 32, UNetKind::Pool, 0 }, { 32, 64, UNetKind::Pool, 0 },
		{ 64, 128, UNetKind::Pool, 0 }, { 128, 64, UNetKind::Conv, 0 }, { 64, 64, UNetKind::Up, 2 },
		{ 64, 32, UNetKind::Conv, 0 }, { 32, 32, UNetKind::Up, 1 }, { 32, 16, UNetKind::Conv, 0 },
		{ 16, 16, UNetKind::Up, 0 }, { 16, 16, UNetKind::Conv, 0 }, { 16, 16, UNetKind::Up, -1 },
	};

	// XeFG's U-Net weights -> the port's tiles, its scales and biases -> one buffer per layer (scale, then bias)
	bool RepackUNet(ID3D12GraphicsCommandList* list, const std::vector<Capture>& c, bool k32)
	{
		auto& part = port.unet;
		for (uint32_t i = 0; i < UNetLayers; i++)
		{
			const auto w = Descriptor(c[i], Srv, 1), scale = Descriptor(c[i], Srv, 2), bias = Descriptor(c[i], Srv, 3);
			if (!w.ptr || !scale.ptr || !bias.ptr)
				return false;

			const auto& d = UNetDefs[i];
			const uint32_t dwords = d.cout * d.cin * (k32 ? 6 * 2 : 9) / 4;
			if (!CreateLayer(part, i, uint64_t(dwords) * 4, d.cout * 8))
				return false;

			Repack(list, k32 ? K(PortRepackUNetK32) : K(PortRepackUNet), part.weights[i].Get(), dwords, d.cout, d.cin, 0,
				w);
			Repack(list, K(PortRepackUNetParams), part.params[i].Get(), 2 * d.cout, d.cout, 0, 0, scale, bias);
		}
		ToRead(list, part, k32);
		return true;
	}

	// The captured U-Net, the port's way: XeFG's input texture (R81, half resolution, 16 channels) -> its output
	// texture, the 11 textures between them (read by nothing else) stay unwritten. Failed: nothing recorded
	Result RecordUNet(Recording& r)
	{
		ComPtr<ID3D12Device> device;
		if (FAILED(r.list->GetDevice(IID_PPV_ARGS(&device))) || !Prepare(device.Get()))
			return Result::Failed;

		const auto& c = r.captured;
		const auto input = Descriptor(c[0], Srv, 0), output = Descriptor(c[11], Uav, 0);
		const std::vector<uint32_t>* k[UNetLayers];
		for (uint32_t i = 0; i < UNetLayers; i++)
			if (k[i] = Constants(c[i]); !k[i] || k[i]->size() < 2)
				return Result::Failed;
		if (!input.ptr || !output.ptr)
			return Result::Failed;

		// Sizes from the input's: pooling halves (rounding up), up layers take their skip's; XeFG's constants hold each
		// layer's input size for the pooling ones and the output size for the others
		const uint32_t W = (*k[0])[0], H = (*k[0])[1];
		const int sizeClass = UNetSizeClass(W, H);
		const bool dot = r.path == Path::DotProduct;
		const auto& variants = UNetVariants(r.path, Early(r.path))[sizeClass];
		const auto& dots = PortUNetDotDxilLayers[port.dotTable][sizeClass];
		// A layer's kernel, and whether it computes the up layer's input itself
		const auto blobOf = [&](uint32_t i)
			{ return dot ? Blob{ dots[i].blob, dots[i].size } : Blob{ variants[i].blob, variants[i].size }; };
		const auto fused = [&](uint32_t i) { return dot ? dots[i].fused : variants[i].fused; };
		auto& part = port.unet;
		auto& t = part.tensors;
		uint32_t widths[UNetLayers], heights[UNetLayers];
		uint32_t w = W, h = H;
		for (uint32_t i = 0; i < UNetLayers; i++)
		{
			const auto& d = UNetDefs[i];
			if (d.kind == UNetKind::Pool && ((*k[i])[0] != w || (*k[i])[1] != h))
				return Result::Failed;
			if (d.kind == UNetKind::Pool)
				w = (w + 1) / 2, h = (h + 1) / 2;
			else if (d.kind == UNetKind::Up)
				w = d.skip < 0 ? W : widths[d.skip], h = d.skip < 0 ? H : heights[d.skip];
			if (d.kind != UNetKind::Pool && ((*k[i])[0] != w || (*k[i])[1] != h))
				return Result::Failed;
			widths[i] = w, heights[i] = h;
		}

		// The SPIR-V paths' up pass is PortUNetUp.comp
		const bool vulkan = r.path == Path::CooperativeMatrix;
		const bool quads = !vulkan && port.quadUps;
		const Blob upKernel = vulkan ? B(PortUNetUpCoop) : quads ? B(PortUNetUpQuad) : B(PortUNetUp);
		const Blob upTexKernel = vulkan ? B(PortUNetUpTexCoop) : quads ? B(PortUNetUpTexQuad) : B(PortUNetUpTex);
		const bool k32 = K32(r.path);
		std::vector<Blob> wanted = { k32 ? B(PortRepackUNetK32) : B(PortRepackUNet), B(PortRepackUNetParams), upKernel,
			upTexKernel };
		for (uint32_t i = 0; i < UNetLayers; i++)
			wanted.push_back(blobOf(i));
		if (!Ready(device.Get(), wanted))
			return Result::NotReady;

		for (uint32_t i = 0; i < UNetLayers; i++)
		{
			const auto& d = UNetDefs[i];
			if (d.kind == UNetKind::Up && !fused(i) && !EnsureTensor(part.ups[i], widths[i], heights[i], d.cin, 4))
				return Result::Failed;
			if (i < UNetLayers - 1 && !EnsureTensor(t[i], widths[i], heights[i], d.cout, 4))
				return Result::Failed;
		}

		auto list = r.list;
		const bool useAco = (r.path == Path::AmdIntrinsics) && EnsureAcoReady(device.Get(), r.nativeAco);
		if (!Repacked(part, r.path) && !RepackUNet(list, c, k32))
			return Result::Failed;

		if (!part.logged)
		{
			part.logged = true;
			Log::Info("Network port ({}): fusion U-Net {}x{} on the port's kernels",
				PathName(r.path), W, H);
		}

		UavBarrier(list);

		for (uint32_t i = 0; i < UNetLayers; i++)
		{
			const auto& d = UNetDefs[i];
			const auto& v = variants[i];
			const Tensor* in = i > 0 ? &t[i - 1] : nullptr;
			const Tensor* skip = d.kind == UNetKind::Up && d.skip >= 0 ? &t[d.skip] : nullptr;

			if (useAco && i <= 3 && K(v.blob).acoColumnPool.Active())
			{
				const auto& dst = t[i];
				const auto& kernel = K(v.blob);
				const UINT blocksPerWave = i >= 2 ? 2u : 1u;
				const UINT channelWaves = (std::min)(4u, dst.channels / (16u * blocksPerWave));
				const UINT tileHeight = 4u / channelWaves;
				NativeArgs args{ dst.width, dst.height, dst.padded, dst.rows, in ? in->width : W, in ? in->height : H,
					in ? in->padded : 0u, in ? in->rows : 0u };
				args.Buffer(0, part.weights[i].Get());
				args.Buffer(1, part.params[i].Get());
				args.Buffer(2, dst.buffer.Get());
				if (in)
					args.Buffer(3, in->buffer.Get());
				args.Bind(list, kernel.acoColumnPool, in ? 4u : 3u);
				if (!in)
					setTable(list, 1, input);
				dispatch(list, (dst.width + 15) / 16, (dst.height + tileHeight - 1) / tileHeight,
					dst.channels / (channelWaves * blocksPerWave * 16));
				g_acoActive.store(true, std::memory_order_relaxed);
				UavBarrier(list);
				continue;
			}
			if (useAco && i >= 4 && i <= 10 &&
				(K(v.blob).acoColumnLoad.Active() || K(v.blob).acoPaddedDecoder.Active()))
			{
				const auto& dst = t[i];
				const auto& kernel = K(v.blob);
				const auto& pipe = kernel.acoPaddedDecoder.Active() ? kernel.acoPaddedDecoder : kernel.acoColumnLoad;
				const UINT channels = (std::min)(4u, dst.channels / 16u);
				NativeArgs args{ dst.width, dst.height, dst.padded, dst.rows, in->width, in->height, in->padded, in->rows,
					skip ? skip->padded : 0u, skip ? skip->rows : 0u, 0u, 0u };
				args.Buffer(0, part.weights[i].Get());
				args.Buffer(1, part.params[i].Get());
				args.Buffer(2, dst.buffer.Get());
				args.Buffer(3, in->buffer.Get());
				if (skip)
				{
					args.Buffer(4, skip->buffer.Get());
					args.Buffer(5, in->buffer.Get());
				}
				args.Bind(list, pipe, skip ? 6u : 4u);
				dispatch(list, (dst.width + 15) / 16, (dst.height + 16 / channels - 1) / (16 / channels),
					dst.channels / (16 * channels));
				g_acoActive.store(true, std::memory_order_relaxed);
				UavBarrier(list);
				continue;
			}

			if (d.kind == UNetKind::Up && !fused(i))
			{
				// skip + upsampled previous output -> the conv's input
				const Tensor& up = part.ups[i];
				Use(list, K((skip ? upKernel : upTexKernel).data));
				const uint32_t ku[12] = { up.width, up.height, up.padded, up.rows, in->padded, in->rows,
					skip ? skip->padded : 0, skip ? skip->rows : 0, 0, 0, 0, 0 };
				setConstants(list, 0, 12, ku, 0);
				setUav(list, 1, in->buffer->GetGPUVirtualAddress());
				setUav(list, 2, (skip ? skip : in)->buffer->GetGPUVirtualAddress());
				setUav(list, 3, up.buffer->GetGPUVirtualAddress());
				if (!skip)
					setTable(list, 4, input);
				const uint32_t threads = quads ? (up.width + 1) / 2 * ((up.height + 1) / 2) : up.width * up.height;
				dispatch(list, (threads + 63) / 64, d.cin / 16, 1);
				UavBarrier(list);
				in = &up;
			}

			// Conv positions in units of MT x 16 pixels of a row, or (pooling, fused up) 16 pixels x MT rows; the dot
			// product kernels have no units
			const bool pool = d.kind == UNetKind::Pool, vertical = pool || fused(i);
			const uint32_t outW = widths[i], outH = heights[i];
			const uint32_t convW = pool ? 2 * outW : outW, convH = pool ? 2 * outH : outH;
			const uint32_t tilesX = (convW + 15) / 16;
			const uint32_t unitsX = dot ? 0 : vertical ? tilesX : (tilesX + v.MT - 1) / v.MT;
			const uint32_t unitsY = dot ? 0 : pool ? outH : vertical ? (convH + v.MT - 1) / v.MT : convH;
			const Tensor* out = i < UNetLayers - 1 ? &t[i] : nullptr;
			const uint32_t kc[12] = { convW, convH, out ? out->padded : 0, unitsX, in ? in->rows : 0, in ? in->padded : 0,
				outW, outH, out ? out->rows : 0, unitsY, skip ? skip->padded : 0, skip ? skip->rows : 0 };
			const auto params = part.params[i]->GetGPUVirtualAddress();
			Use(list, K(blobOf(i).data));
			setConstants(list, 0, 12, kc, 0);
			setUav(list, 1, (in ? in->buffer : port.magic)->GetGPUVirtualAddress());
			setSrv(list, 2, part.weights[i]->GetGPUVirtualAddress());
			setSrv(list, 3, params);
			setSrv(list, 4, params + d.cout * 4);
			setUav(list, 5, (out ? out->buffer : port.magic)->GetGPUVirtualAddress());
			UINT slot = 6;
			if (i == 0 || (fused(i) && !skip))
				setTable(list, slot++, input);
			else if (fused(i))
				setUav(list, slot++, skip->buffer->GetGPUVirtualAddress());
			if (!out)
				setTable(list, slot++, output);
			if (r.path == Path::AmdIntrinsics)
				setUav(list, slot++, port.magic->GetGPUVirtualAddress());
			if (dot)
				dispatch(list, UNetDotGroups(dots[i], outW, outH), d.cout / (dots[i].OC * dots[i].OSPLIT), 1);
			else
				dispatch(list, (unitsX * unitsY + v.WAVES - 1) / v.WAVES, d.cout / 16 / v.NT, 1);
			UavBarrier(list);
		}
		return Result::Done;
	}

	void Apply(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rootSignature, ID3D12PipelineState* pso,
		const std::map<UINT, Arg>& args)
	{
		if (rootSignature)
			setRootSignature(list, rootSignature);
		for (const auto& [i, a] : args)
		{
			switch (a.type)
			{
			case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: setTable(list, i, { a.value }); break;
			case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
				setConstants(list, i, UINT(a.constants.size()), a.constants.data(), 0);
				break;
			case D3D12_ROOT_PARAMETER_TYPE_CBV: setCbv(list, i, a.value); break;
			case D3D12_ROOT_PARAMETER_TYPE_SRV: setSrv(list, i, a.value); break;
			case D3D12_ROOT_PARAMETER_TYPE_UAV: setUav(list, i, a.value); break;
			}
		}
		if (pso)
			setPipelineState(list, pso);
	}

	// XeFG's own dispatches as captured, when the port can't take them
	void Replay(Recording& r)
	{
		if (r.probe)
			r.probe->replayed += static_cast<uint32_t>(r.captured.size());
		for (const auto& c : r.captured)
		{
			Apply(r.list, c.rootSignature, c.pso, c.args);
			dispatch(r.list, c.groups[0], c.groups[1], c.groups[2]);
			UavBarrier(r.list);
		}
	}

	// The captured dispatches are a whole part: first, down, 6 convs, head (the head is the last one captured)
	bool IsPart(const std::vector<Capture>& c, Layer first)
	{
		if (c.size() != Layers || c[0].shader->layer != first || c[1].shader->layer != Layer(int(first) + 1))
			return false;
		for (uint32_t i = 2; i < 8; i++)
			if (c[i].shader->layer != Layer(int(first) + 2))
				return false;
		return true;
	}

	// The captured dispatches are the whole U-Net (the last one is its second 35852)
	bool IsUNet(const std::vector<Capture>& c)
	{
		if (c.size() != UNetLayers)
			return false;
		for (uint32_t i = 0; i < UNetLayers; i++)
			if (c[i].shader->layer != (i < 11 ? Layer(int(Layer::UNet0) + i) : Layer::UNet9))
				return false;
		return true;
	}

	// What XeFG recorded of a part that didn't match and every pipeline it created: no entry of the part's first shader's
	// size means the pipelines never reached OnPipeline or are other blobs
	void LogSeen(uint32_t part, const std::vector<Capture>& c)
	{
		// The sizes of the part's first layer, in every set
		std::set<size_t> firsts;
		const Layer first = Layer(part == 0 ? int(Layer::CoarseIn) : part == 1 ? int(Layer::RefineIn) : int(Layer::UNet0));
		for (const auto& k : KnownShaders)
			if (k.layer == first)
				firsts.insert(k.size);

		std::string layers;
		for (const auto& cap : c)
			layers += std::format("{}{}", layers.empty() ? "" : ", ", LayerNames[int(cap.shader->layer)]);

		std::vector<Seen> list;
		{
			std::scoped_lock guard(lock);
			list = seen;
		}

		const auto sameSize = std::ranges::count_if(list, [&](const Seen& s) { return firsts.contains(s.size); });
		Log::Info("Network port: {} captured [{}], XeFG created {} distinct compute pipelines, {} of the first shader's sizes "
			"(size:hash, ? unknown)", PartNames[part], layers, list.size(), sameSize);

		std::string line;
		uint32_t n = 0;
		for (const auto& s : list)
		{
			line += std::format("{}{}:{:016x}{}", line.empty() ? "" : " ", s.size, s.hash, s.known ? "" : "?");
			if (++n % 6 == 0 || n == list.size())
			{
				Log::Info("Network port: pipelines {}", line);
				line.clear();
			}
		}
	}

	// A part that didn't match: its captured dispatches run as XeFG recorded them, from now on its shaders are left alone
	void Fail(Recording& r, uint32_t part)
	{
		Log::Error("Network port: XeFG's {} wasn't as expected ({} dispatches), XeFG's shaders run from now on",
			PartNames[part], r.captured.size());
		LogSeen(part, r.captured);
		partOff[part] = true;
		Replay(r);
		r.captured.clear();
		// XeFG's state as it left it
		Apply(r.list, r.rootSignature, r.pso, r.args);
	}

	// Set when the flow upsample runs XeFG's own shader, which can't scale
	std::atomic<bool> flowUnscaled = false;

	// With both flow nets at 0.5 their outputs don't depend on the generated frame: the coarse flow at 1/4 and the
	// refinement's residual at 1/16 are the same for every frame of a pair, and nothing but the nets writes XeFG's two
	// buffers that hold them. So only a pair's first evaluation runs the nets (with what feeds them: the coarse flow's
	// upsamples and the feature warp), the others leave everything from the coarse net's first dispatch up to the flow
	// upsample out and only scale the flows again. This is the pair whose flows the buffers hold
	struct PairFlows
	{
		const void* key = nullptr;
		uint32_t dispatches = 0; // of the flow nets in the first evaluation
	};
	PairFlows pairFlows;
	// XeFG didn't record the flow nets the same way in a later evaluation: every evaluation runs them from then on
	std::atomic<bool> shareOff = false;

	// XeFG recorded something else than the first evaluation's flow nets: the dispatches left out run after all, as
	// XeFG set them up (with the frame's own time, so its flows aren't scaled either)
	void Unshare(Recording& r)
	{
		Log::Error("Network port: XeFG recorded {} dispatches where the pair's first evaluation had {} for its flow nets, "
			"every generated frame runs them from now on", r.skipped.size(), r.span);
		shareOff = true;
		for (const auto& c : r.skipped)
		{
			Apply(r.list, c.rootSignature, c.pso, c.args);
			dispatch(r.list, c.groups[0], c.groups[1], c.groups[2]);
			UavBarrier(r.list);
		}
		r.skipped.clear();
		r.reuse = r.between = false;
		r.time = 0.0f;
		// XeFG's state as it left it
		Apply(r.list, r.rootSignature, r.pso, r.args);
	}

	// True for a dispatch of the flow nets that is left out. In the evaluation that runs them it only counts them
	bool Shared(Recording& r, UINT x, UINT y, UINT z)
	{
		if (!r.pair)
			return false;

		const bool first = r.shader && r.shader->layer == Layer::CoarseIn;
		const bool up = r.shader && r.shader->layer == Layer::FlowUp;

		if (!r.reuse)
		{
			if (r.between && up)
				r.between = false;
			else if (r.between)
				r.span++;
			else if (first && r.span == 0)
				r.between = true, r.span = 1;
			return false;
		}

		if (r.between)
		{
			if (up)
			{
				r.between = false;
				if (r.skipped.size() != r.span)
					Unshare(r);
				r.skipped.clear();
				return false;
			}

			r.skipped.push_back({ r.shader, r.rootSignature, r.pso, r.args, { x, y, z } });
			if (r.skipped.size() > r.span)
				Unshare(r);
			return true;
		}

		if (!first || r.left)
			return false;

		r.between = r.left = true;
		r.skipped.push_back({ r.shader, r.rootSignature, r.pso, r.args, { x, y, z } });
		return true;
	}

	// The time XeFG's flow nets take, as their first layers get it in word 11 of their root constants
	constexpr uint32_t NetTime(float time) { return uint32_t(std::clamp(int(time * 127.0f), 0, 127)); }

	// A time to scale the flows to: the first layer of both flow nets gets 0.5 instead, and the flow upsample the scales
	// from the middle frame's flows to the time's. Just before the dispatch, when the shader and its constants are known
	void Retime(Recording& r)
	{
		if (r.time <= 0.0f || !r.shader || flowUnscaled)
			return;

		const Layer layer = r.shader->layer;
		const bool net = layer == Layer::CoarseIn || layer == Layer::RefineIn;
		if (!net && layer != Layer::FlowUp)
			return;

		if (net)
		{
			// Without the upsample that scales, the nets keep the time
			std::scoped_lock guard(lock);
			if (std::ranges::none_of(shaders, [](const auto& s) { return s.second.layer == Layer::FlowUp; }))
				return;
		}

		for (auto& [index, arg] : r.args)
		{
			if (arg.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
				continue;

			if (net)
			{
				if (arg.constants.size() != 12 || arg.constants[11] != NetTime(r.time))
					continue;
				arg.constants[11] = NetTime(0.5f);
				r.retimed++;
			}
			else
			{
				// Only flows of nets that ran at 0.5 are the middle frame's
				if (arg.constants.size() != 13 || r.retimed != 2)
					continue;
				const float scales[2] = { 2.0f * r.time, 2.0f * (1.0f - r.time) };
				memcpy(&arg.constants[1], &scales[0], sizeof(float));
				memcpy(&arg.constants[5], &scales[1], sizeof(float));
				r.scaled = true;

				static bool logged = false;
				if (!std::exchange(logged, true))
					Log::Info("Interpolation time: XeFG's flow nets run at 0.5, their flows are scaled to the frame's time");
			}

			setConstants(r.list, index, UINT(arg.constants.size()), arg.constants.data(), 0);
		}
	}

	// The hooks below run for every list of the class, the game's and other mods' too. Unless XeFG records into it
	// they only tail call the original, so hooks behind them see their caller's return address and no frame of the
	// dll's. The recording's work is in functions of its own, which keep the hooks free of anything needing a frame

	__declspec(noinline) ID3D12PipelineState* SetPipelineStateSeen(ID3D12GraphicsCommandList* list,
		ID3D12PipelineState* pso)
	{
		if (auto r = On(list))
		{
			r->pso = pso;
			std::scoped_lock guard(lock);
			auto it = shaders.find(pso);
			r->shader = it == shaders.end() ? nullptr : &it->second;
		}
		auto* observed = On(list);
		if (observed)
			observed->splatBound = false;
		if (padSplat || (observed && observed->probe && observed->probe->timer))
		{
			std::scoped_lock guard(splatLock);
			for (const auto& splat : splats)
				if (splat.xefg.Get() == pso)
				{
					if (observed) observed->splatBound = true;
					if (padSplat) pso = splat.padded.Get();
				}
		}
		return pso;
	}

	void STDMETHODCALLTYPE HookSetPipelineState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
	{
		if (On(list) || padSplat)
			pso = SetPipelineStateSeen(list, pso);
		return setPipelineState(list, pso);
	}

	__declspec(noinline) void RootSignatureSeen(Recording& r, ID3D12RootSignature* rootSignature)
	{
		r.rootSignature = rootSignature;
		r.args.clear();
	}

	void STDMETHODCALLTYPE HookSetRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rootSignature)
	{
		if (auto r = On(list))
			RootSignatureSeen(*r, rootSignature);
		return setRootSignature(list, rootSignature);
	}

	__declspec(noinline) void ArgSeen(Recording& r, UINT i, D3D12_ROOT_PARAMETER_TYPE type, uint64_t value)
	{
		r.args[i] = { type, value };
	}

	void STDMETHODCALLTYPE HookSetTable(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE handle)
	{
		if (auto r = On(list))
			ArgSeen(*r, i, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, handle.ptr);
		return setTable(list, i, handle);
	}

	__declspec(noinline) void ConstantsSeen(Recording& r, UINT i, UINT count, const void* values, UINT offset)
	{
		auto& a = r.args[i];
		a.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		if (a.constants.size() < offset + count)
			a.constants.resize(offset + count);
		memcpy(a.constants.data() + offset, values, count * 4);
	}

	__declspec(noinline) void ConstantSeen(Recording& r, UINT i, UINT value, UINT offset)
	{
		auto& a = r.args[i];
		a.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		if (a.constants.size() <= offset)
			a.constants.resize(offset + 1);
		a.constants[offset] = value;
	}

	void STDMETHODCALLTYPE HookSetConstant(ID3D12GraphicsCommandList* list, UINT i, UINT value, UINT offset)
	{
		if (auto r = On(list))
			ConstantSeen(*r, i, value, offset);
		return setConstant(list, i, value, offset);
	}

	void STDMETHODCALLTYPE HookSetConstants(ID3D12GraphicsCommandList* list, UINT i, UINT count, const void* values,
		UINT offset)
	{
		if (auto r = On(list))
			ConstantsSeen(*r, i, count, values, offset);
		return setConstants(list, i, count, values, offset);
	}

	void STDMETHODCALLTYPE HookSetCbv(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_VIRTUAL_ADDRESS address)
	{
		if (auto r = On(list))
			ArgSeen(*r, i, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
		return setCbv(list, i, address);
	}

	void STDMETHODCALLTYPE HookSetSrv(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_VIRTUAL_ADDRESS address)
	{
		if (auto r = On(list))
			ArgSeen(*r, i, D3D12_ROOT_PARAMETER_TYPE_SRV, address);
		return setSrv(list, i, address);
	}

	void STDMETHODCALLTYPE HookSetUav(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_VIRTUAL_ADDRESS address)
	{
		if (auto r = On(list))
			ArgSeen(*r, i, D3D12_ROOT_PARAMETER_TYPE_UAV, address);
		return setUav(list, i, address);
	}

	__declspec(noinline) void DispatchSeen(ID3D12GraphicsCommandList* list, Recording* r, UINT x, UINT y, UINT z)
	{
		if (auto* probe = r->probe)
		{
			++probe->seen;
#ifdef NR_XEFG_TEST_BINDINGS
			XeFgBindings::Dispatch(list, r->pso, *probe,
				r->shader ? LayerNames[int(r->shader->layer)] : "unknown", x, y, z);
#endif
			if (!r->shader)
				++probe->unknown;
			else
			{
				switch (r->shader->layer)
				{
				case Layer::CoarseIn: ++probe->coarse; break;
				case Layer::RefineIn: ++probe->refine; break;
				case Layer::FlowUp: ++probe->up; break;
				case Layer::UNet0: ++probe->fusion; break;
				default: break;
				}
			}
		}
		if (Shared(*r, x, y, z))
		{
			if (r->probe)
				++r->probe->skipped;
			return;
		}
		Retime(*r);

		if (r->path == Path::None)
			return dispatch(list, x, y, z);

		// A dispatch that isn't of the part being captured: the part is incomplete and must run before it
		if (!r->captured.empty() &&
			(!r->shader || PartOf(r->shader->layer) != PartOf(r->captured.front().shader->layer)))
			Fail(*r, PartOf(r->captured.front().shader->layer));

		if (r->probe && (r->splatBound || (r->shader && r->shader->layer == Layer::FlowUp)))
		{
			const auto& probe = *r->probe;
			const auto stage = r->splatBound ? Timing::Stage::Splat : Timing::Stage::Upsample;
			if (!r->splatBound)
			{
				std::scoped_lock guard(lock);
				Log::Info("XeFG-Up cycle={} first={} ordinal={} dispatch={} srv0={} srv1={} uav0={} barriers={}",
					probe.cycle, probe.first, probe.up, probe.seen, Descriptor(*r, Srv, 0).ptr,
					Descriptor(*r, Srv, 1).ptr, Descriptor(*r, Uav, 0).ptr, probe.barriers);
			}
			Timing::MarkStage(probe.timer, stage, true);
			dispatch(list, x, y, z);
			Timing::MarkStage(probe.timer, stage, false);
			return;
		}
		if (!r->shader || r->shader->layer == Layer::FlowUp || partOff[PartOf(r->shader->layer)] ||
			!Ports(r->path, PartOf(r->shader->layer)))
			return dispatch(list, x, y, z);

		r->captured.push_back({ r->shader, r->rootSignature, r->pso, r->args, { x, y, z } });
		// The last dispatch of a part: a head, or the U-Net's second 35852
		const Layer layer = r->shader->layer;
		const bool unet = layer == Layer::UNet9 && r->captured.size() == UNetLayers;
		if (layer != Layer::CoarseHead && layer != Layer::RefineHead && !unet)
			return;

		const auto stage = unet ? Timing::Stage::Fusion :
			layer == Layer::CoarseHead ? Timing::Stage::Coarse : Timing::Stage::Refine;
		const auto timer = r->probe ? r->probe->timer : nullptr;
		Timing::MarkStage(timer, stage, true);
		auto result = Result::Failed;
		{
			std::scoped_lock guard(lock);
			if (!port.failed)
				result = layer == Layer::CoarseHead ? IsPart(r->captured, Layer::CoarseIn) ? RecordCoarse(*r) : Result::Failed :
					layer == Layer::RefineHead ? IsPart(r->captured, Layer::RefineIn) ? RecordRefine(*r) : Result::Failed :
					IsUNet(r->captured) ? RecordUNet(*r) : Result::Failed;
		}

		recordedPath[PartOf(layer)].store(result == Result::Done ? r->path : Path::None, std::memory_order_relaxed);
		if (r->probe && result == Result::Done)
		{
			if (layer == Layer::CoarseHead) ++r->probe->coarsePorted;
			if (layer == Layer::RefineHead) ++r->probe->refinePorted;
		}

		if (result == Result::NotReady)
		{
			// The kernels are being created, XeFG's own shaders run meanwhile
			Replay(*r);
		}
		else if (result == Result::Failed)
		{
			Fail(*r, PartOf(layer));
			Timing::MarkStage(timer, stage, false);
			return;
		}

		Timing::MarkStage(timer, stage, false);
		if (r->probe && !unet)
		{
			const auto& probe = *r->probe;
			const bool coarse = layer == Layer::CoarseHead;
			const auto ordinal = coarse ? probe.coarse : probe.refine;
			const auto phase = probe.first + ordinal;
			const auto* words = Constants(r->captured.front());
			const int raw = words && words->size() == 12 ? int((*words)[11]) : -1;
			std::scoped_lock guard(lock);
			Log::Info("XeFG-Phase cycle={} first={} net={} ordinal={} dispatch={} predicted={}/{} b0word11={} "
				"srv0={} uav0={} barriers={} ported={}", probe.cycle, probe.first, coarse ? "coarse" : "refine",
				ordinal, probe.seen, phase, probe.total + 1, raw, Descriptor(r->captured.front(), Srv, 0).ptr,
				Descriptor(r->captured.back(), Uav, 0).ptr, probe.barriers, int(result == Result::Done));
		}
		r->captured.clear();
		// XeFG's state as it left it
		Apply(list, r->rootSignature, r->pso, r->args);
	}

	void STDMETHODCALLTYPE HookDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
	{
		if (auto r = On(list))
			return DispatchSeen(list, r, x, y, z);
		return dispatch(list, x, y, z);
	}

	void Hook(ID3D12GraphicsCommandList* list)
	{
		// ponytail: patches the shared vtable of each command list class XeFG records into for good, other lists pass
		// through
		static std::mutex hookLock;
		std::scoped_lock guard(hookLock);
		auto vtable = *reinterpret_cast<void***>(list);
		const size_t count = classCount;
		for (size_t i = 0; i < count; i++)
			if (listClasses[i].vtable == vtable)
				return;
		if (count == MaxListClasses)
		{
			Log::Warn("Network port: XeFG records into more than {} command list classes, not ported", MaxListClasses);
			off = true;
			return;
		}

		static constexpr std::pair<std::string_view, void*> hooks[Methods]{
			{ "SetPipelineState", &HookSetPipelineState }, { "SetComputeRootSignature", &HookSetRootSignature },
			{ "SetComputeRootDescriptorTable", &HookSetTable }, { "SetComputeRoot32BitConstant", &HookSetConstant },
			{ "SetComputeRoot32BitConstants", &HookSetConstants }, { "SetComputeRootConstantBufferView", &HookSetCbv },
			{ "SetComputeRootShaderResourceView", &HookSetSrv }, { "SetComputeRootUnorderedAccessView", &HookSetUav },
			{ "Dispatch", &HookDispatch }, { "ResourceBarrier", nullptr },
		};
		size_t slots[Methods];
		ListClass& entry = listClasses[count];
		entry.vtable = vtable;
		for (size_t m = 0; m < Methods; m++)
		{
			slots[m] = 0;
			while (D3D12Vtables::GraphicsCommandListMethods[slots[m]] != hooks[m].first)
				slots[m]++;
			entry.original[m] = vtable[slots[m]];
		}
		// The originals are in place before any hook of this class can run
		classCount.store(count + 1, std::memory_order_release);
		PinThisModule();
		size_t minSlot = SIZE_MAX, maxSlot = 0;
		for (size_t m = 0; m < Methods; m++)
		{
			if (!hooks[m].second)
				continue;
			if (slots[m] < minSlot) minSlot = slots[m];
			if (slots[m] > maxSlot) maxSlot = slots[m];
		}
		if (minSlot <= maxSlot)
		{
			DWORD protection = 0;
			const size_t spanBytes = (maxSlot - minSlot + 1) * sizeof(void*);
			if (VirtualProtect(&vtable[minSlot], spanBytes, PAGE_READWRITE, &protection))
			{
				for (size_t m = 0; m < Methods; m++)
				{
					if (!hooks[m].second)
						continue;
					InterlockedExchangePointer(&vtable[slots[m]], hooks[m].second);
				}
				DWORD ignored = 0;
				VirtualProtect(&vtable[minSlot], spanBytes, protection, &ignored);
			}
			else
			{
				Log::Warn("Network port: VirtualProtect failed on command list vtable (err={}), disabling port", GetLastError());
				off = true;
				return;
			}
		}
		if (count > 0)
			Log::Info("Network port: XeFG records into another command list class ({} so far)", count + 1);
	}
} // namespace

void NetworkPort::OnPipeline(ID3D12PipelineState* pso, ID3D12RootSignature* xefgRootSignature, const void* blob, size_t size)
{
	if (!pso || !blob || creatingKernel)
		return;

	const uint64_t hash = Fnv(blob, size);
#ifdef NR_XEFG_TEST_BINDINGS
	XeFgBindings::Pipeline(pso, size, hash, blob);
#endif

	// Build 35 Model 18 inverted depth. Preserve the existing default for this newly recognized variant.
	const bool inverted = size == 4004 && hash == 0x93ba36c35641a467;
	if (inverted || (size == SplatSize && hash == SplatHash))
	{
		char setting[8]{};
		if (inverted && (GetEnvironmentVariableA("DLSSG_TO_XEFG_PADDED_SPLAT", setting, sizeof(setting)) != 1 || setting[0] != '1'))
			return;
		// Use XeFG's actual signature: ReShade add-ons can extend the embedded one.
		ComPtr<ID3D12Device> device;
		Splat splat{ pso };
		const auto padded = inverted ? B(XeFGSplatPaddedInverted) : B(XeFGSplatPadded);
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{ xefgRootSignature, { padded.data, padded.size } };
		creatingKernel = true;
		const bool created = xefgRootSignature && SUCCEEDED(pso->GetDevice(IID_PPV_ARGS(&device))) &&
			SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&splat.padded)));
		creatingKernel = false;

		if (!created)
			Log::Warn("Padded motion vector splat: the pipeline couldn't be created, XeFG's own is used");
		else
		{
			std::scoped_lock guard(splatLock);
			splats.push_back(std::move(splat));
		}

		return;
	}

	if (off)
		return;
	const Known* known = nullptr;
	for (const auto& k : KnownShaders)
		if (k.size == size && !known && hash == k.hash)
			known = &k;

	{
		std::scoped_lock guard(lock);
		if (seen.size() < MaxSeen && !std::ranges::any_of(seen, [&](const Seen& s) { return s.size == size && s.hash == hash; }))
			seen.push_back({ size, hash, known != nullptr });
	}

	if (!known)
		return;

	Shader shader{ known->layer, known->clamp, {}, pso };
	ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
	if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&deserializer))) ||
		FAILED(deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)))
		return;

	for (UINT i = 0; i < desc->Desc_1_1.NumParameters; i++)
	{
		const auto& rp = desc->Desc_1_1.pParameters[i];
		Param param{ rp.ParameterType };
		if (rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
		{
			UINT offset = 0;
			for (UINT k = 0; k < rp.DescriptorTable.NumDescriptorRanges; k++)
			{
				const auto& range = rp.DescriptorTable.pDescriptorRanges[k];
				if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
					offset = range.OffsetInDescriptorsFromTableStart;
				param.ranges.push_back({ range.RangeType, range.BaseShaderRegister, range.NumDescriptors,
					range.RegisterSpace, offset });
				offset += range.NumDescriptors;
			}
		}
		else if (rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
			param.reg = rp.Constants.ShaderRegister, param.space = rp.Constants.RegisterSpace;
		else
			param.reg = rp.Descriptor.ShaderRegister, param.space = rp.Descriptor.RegisterSpace;
		shader.params.push_back(std::move(param));
	}

	std::scoped_lock guard(lock);
	shaders[pso] = std::move(shader);
}

void NetworkPort::Release(ID3D12Device* device)
{
	{
		// Their Vulkan objects can't outlive the device, whatever else keeps the pipelines alive. Not only when the port
		// ran on it: the splats are kept without it too
		std::scoped_lock guard(splatLock);
		std::erase_if(splats, [device](const Splat& s)
			{
				ComPtr<ID3D12Device> owner;
				return SUCCEEDED(s.xefg->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device;
			});
	}

	{
		std::scoped_lock guard(lock);
		if (port.device != device)
			return;

		for (auto& recorded : recordedPath)
			recorded.store(Path::None, std::memory_order_relaxed);
		g_acoActive.store(false, std::memory_order_relaxed);
		g_acoTarget.store("none", std::memory_order_relaxed);
		port = Port{};
		generation++;
		shaders.clear();
	}

	// The kernels still queued are that device's, and so is the one the worker may be creating
	std::unique_lock guard(queue.mutex);
	queue.jobs.clear();
	queue.pending.clear();
	queue.total = queue.done = 0;
	queue.idle.wait(guard, [] { return !queue.busy; });
}

bool NetworkPort::Active(Path path)
{
	for (uint32_t part = 0; part < Parts; part++)
		if (partOff[part] || recordedPath[part].load(std::memory_order_relaxed) != path)
			return false;
	return true;
}

NetworkPort::KernelProgress NetworkPort::Progress()
{
	const uint32_t total = queue.total, done = (std::min)(uint32_t(queue.done), total);
	return { done, total };
}

std::span<const uint8_t> NetworkPort::Replacement(const void* blob, size_t size)
{
	if (!blob || flowUnscaled)
		return {};

	for (const auto& k : KnownShaders)
		if (k.layer == Layer::FlowUp && k.size == size && Fnv(blob, size) == k.hash)
			return XeFGFlowUp;

	return {};
}

void NetworkPort::ReplacementFailed()
{
	flowUnscaled = true;
}

NetworkPort::AcoSupport NetworkPort::TestAcoDevice(ID3D12Device* device)
{
	return NativeAco::TestDriver(device);
}

const char* NetworkPort::AcoBlockReason(AcoSupport support)
{
	switch (support)
	{
	case AcoSupport::Unsupported: return "Requires native DX12, AMD RX 9000 (755x/759x) or Navi 31 (744C) and readable driver version.";
	case AcoSupport::MatrixFailed: return "WMMA layout self-test failed, mismatched the GPU or was skipped.";
	case AcoSupport::ImportFailed: return "AMD PAL ELF support or ACO test pipeline import failed.";
	case AcoSupport::DispatchFailed: return "ACO GPU self-test failed during dispatch or readback.";
	case AcoSupport::MatrixReadbackFailed: return "ACO matrix or workgroup coordinate readback failed.";
	case AcoSupport::CacheFailed: return "Could not save the ACO self-test result on this device.";
	default: return "";
	}
}

bool NetworkPort::AcoActive()
{
	return g_acoActive.load(std::memory_order_relaxed);
}

const char* NetworkPort::AcoTargetName()
{
	return g_acoTarget.load(std::memory_order_relaxed);
}

void NetworkPort::Begin(ID3D12GraphicsCommandList* list, Path path, float time, Pair pair, bool paddedSplat,
	DispatchProbe* probe, bool nativeAco)
{
	static const bool ownSplat = []
		{
			char setting[8]{};
			const bool zero = GetEnvironmentVariableA("DLSSG_TO_XEFG_PADDED_SPLAT", setting, sizeof(setting)) && setting[0] == '0';
			if (zero)
				Log::Info("Half-res motion vectors: XeFG's own splat (DLSSG_TO_XEFG_PADDED_SPLAT=0)");
			return zero;
		}();

	if (paddedSplat && !ownSplat && list)
	{
		Hook(list);
		padSplat = true;

		// Pairs XeFG released its pipeline of (only this list holds it): XeFG's previous contexts'
		std::scoped_lock guard(splatLock);
		std::erase_if(splats, [](const Splat& s) { s.xefg->AddRef(); return s.xefg->Release() == 1; });
	}

	{
		// Whatever this evaluation turns out to record, a pair's first one ends the flows of the pair before
		std::scoped_lock guard(lock);
		if (pair.first || !pair.key)
			pairFlows = {};
	}

	static const bool disabled = []
		{
			char setting[8]{};
			const bool zero = GetEnvironmentVariableA("DLSSG_TO_XEFG_PORT", setting, sizeof(setting)) && setting[0] == '0';
			if (zero)
				Log::Info("Network port: off (DLSSG_TO_XEFG_PORT=0)");
			return zero;
		}();

	static const bool ownTime = []
		{
			char setting[8]{};
			const bool zero = GetEnvironmentVariableA("DLSSG_TO_XEFG_FLOW_TIME", setting, sizeof(setting)) && setting[0] == '0';
			if (zero)
				Log::Info("Interpolation time: XeFG's flow nets get the frame's time (DLSSG_TO_XEFG_FLOW_TIME=0)");
			return zero;
		}();

	if (disabled)
		path = Path::None;
	if (ownTime)
		time = 0.0f;

	if (off || (path == Path::None && time <= 0.0f) || !list)
		return;

	Hook(list);
	if (off)
		return;

	// Before XeFG sets anything on the list: the self-test leaves its own pipeline and root signature there
	if (path == Path::CooperativeMatrix && !MatricesTested(list))
		path = Path::None;
	if (path == Path::None && time <= 0.0f)
		return;

	static thread_local Recording r;
	r = Recording{ list, path, time };
	r.probe = probe;
	r.nativeAco = nativeAco && (path == Path::AmdIntrinsics);
	if (!r.nativeAco)
		g_acoActive.store(false, std::memory_order_relaxed);
	if (probe)
		probe->attached = true;
	recording = &r;

	std::scoped_lock guard(lock);
	if (time > 0.0f && !shareOff)
	{
		r.pair = pair.key;
		// The buffers hold flows of nets that ran at 0.5, which is what the flow upsample scales
		if (!pair.first && pair.key && pairFlows.key == pair.key && pairFlows.dispatches)
			r.reuse = true, r.retimed = 2, r.span = pairFlows.dispatches;
	}
	// Pipelines XeFG released (only the map holds them): XeFG's previous contexts'
	for (auto it = shaders.begin(); it != shaders.end();)
	{
		it->second.pso->AddRef();
		it = it->second.pso->Release() == 1 ? shaders.erase(it) : std::next(it);
	}
	// Tensors of other sizes are surely done after a while
	if (port.retired.size() > 64)
		port.retired.erase(port.retired.begin(), port.retired.begin() + 32);
}

void NetworkPort::End()
{
	padSplat = false;

	if (recording && recording->pair)
	{
		auto& r = *recording;
		// XeFG never got to the flow upsample
		if (r.reuse && r.between)
			Unshare(r);

		std::scoped_lock guard(lock);
		if (!r.reuse && !r.between && r.span && r.retimed == 2 && r.scaled && !shareOff)
			pairFlows = { r.pair, r.span };
		else if (!r.left)
			pairFlows = {};
	}

	if (recording && !recording->captured.empty())
	{
		// XeFG stopped in the middle of a ported part: that part is XeFG's from here on, the others stay
		Log::Error("Network port: {} of XeFG's dispatches left over, recording them", recording->captured.size());
		partOff[PartOf(recording->captured.front().shader->layer)] = true;
		Replay(*recording);
		Apply(recording->list, recording->rootSignature, recording->pso, recording->args);
	}
	recording = nullptr;
}
