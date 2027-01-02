// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 Overclockers/XeFG-Native-ACO contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 Overclockers/XeFG-Native-ACO v13-preview (network-only subset).

#pragma once

#include "D3D12OnVk.h"
#include "Log.h"
#include "NetworkPort.h"
#include "WaveMatrix.h"

#include <AmdExtD3DDeviceApi.h>
#include <dxcore.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <wrl/client.h>

namespace NativeAco
{
	using Microsoft::WRL::ComPtr;
	using WaveMatrix::AmdLayout;
	using NetworkPort::AcoSupport;

	inline constexpr WORD kRootNetwork = 501;
	inline constexpr WORD kSelfTestClear = 740;
	inline constexpr WORD kSelfTestMatrix = 792;

	inline bool IsRdna4Navi48(UINT deviceId)
	{
		return deviceId >= 0x7550 && deviceId <= 0x755f;
	}

	inline bool IsRdna4Navi44(UINT deviceId)
	{
		return deviceId >= 0x7590 && deviceId <= 0x759f;
	}

	inline bool IsRdna4DeviceId(UINT deviceId)
	{
		return IsRdna4Navi48(deviceId) || IsRdna4Navi44(deviceId);
	}

	inline const char* TargetName(AmdLayout layout, UINT deviceId = 0)
	{
		return layout == AmdLayout::Rdna3 ? "gfx1100" : IsRdna4Navi44(deviceId) ? "gfx1200" : "gfx1201";
	}

	struct Pipeline
	{
		ComPtr<ID3D12RootSignature> root;
		ComPtr<ID3D12PipelineState> pso;
		WORD resource = 0;
		bool Active() const { return pso != nullptr && root != nullptr; }
	};

	// Cached on the device, never on a raw pointer that could be recycled after device recreation.
	inline constexpr GUID kDriverTestGuid = { 0x3262245e, 0x451a, 0x4985, { 0x99, 0x84, 0xe0, 0x5c, 0xd7, 0xf9, 0xec, 0xc2 } };

	struct DriverDetails
	{
		AcoSupport support = AcoSupport::Unsupported;
		AmdLayout expected = AmdLayout::None;
		UINT deviceId = 0;
	};

	inline DriverDetails QueryDriver(ID3D12Device* device, bool log = false)
	{
		if (!device || D3D12OnVk::IsDevice(device))
			return {};

		std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> library(
			LoadLibraryExW(L"dxcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary);
		if (!library)
			return {};

		using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
		auto makeFactory = reinterpret_cast<CreateFactory>(GetProcAddress(library.get(), "DXCoreCreateAdapterFactory"));
		ComPtr<IDXCoreAdapterFactory> factory;
		ComPtr<IDXCoreAdapter> adapter;
		DXCoreHardwareID hw{};
		uint64_t version{};
		if (!makeFactory || FAILED(makeFactory(IID_PPV_ARGS(&factory))) ||
			FAILED(factory->GetAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
			FAILED(adapter->GetProperty(DXCoreAdapterProperty::HardwareID, &hw)) ||
			FAILED(adapter->GetProperty(DXCoreAdapterProperty::DriverVersion, &version)) || !version ||
			hw.vendorID != 0x1002)
			return {};

		const auto expected = hw.deviceID == 0x744c ? AmdLayout::Rdna3 :
			IsRdna4DeviceId(hw.deviceID) ? AmdLayout::Rdna4 : AmdLayout::None;
		if (expected == AmdLayout::None)
			return {};

		// Both RDNA4 and RDNA3 run TestDriver() once per device before enabling PAL ELF import.
		AcoSupport result{};
		UINT bytes = sizeof(result);
		if (SUCCEEDED(device->GetPrivateData(kDriverTestGuid, &bytes, &result)) && bytes == sizeof(result))
			return { result, expected, hw.deviceID };

		if (log)
			Log::Info("Dedicated ACO: PCI 1002:{:04x} driver {}.{}.{}.{} (requires device tests) / {}",
				hw.deviceID, version >> 48, (version >> 32) & 0xffff, (version >> 16) & 0xffff, version & 0xffff,
				TargetName(expected, hw.deviceID));
		return { AcoSupport::NeedsTest, expected, hw.deviceID };
	}

	inline D3D12_SHADER_BYTECODE Resource(HMODULE module, WORD id)
	{
		auto resource = FindResourceW(module, MAKEINTRESOURCEW(id), RT_RCDATA);
		if (!resource)
			return {};
		return { LockResource(LoadResource(module, resource)), SizeofResource(module, resource) };
	}

	inline Pipeline CreatePipeline(ID3D12Device* device, AmdLayout expected, WORD rootId, WORD elfId,
		UINT groupX, UINT groupY, UINT deviceId = 0)
	{
		auto create = reinterpret_cast<PFNAmdExtD3DCreateInterface>(
			GetProcAddress(GetModuleHandleW(L"amdxc64.dll"), "AmdExtD3DCreateInterface"));
		ComPtr<IAmdExtD3DFactory> factory;
		ComPtr<IAmdExtD3DDevice5> ext;
		AmdExtD3DCheckFeatureSupportFlags flags{};
		if (!create || FAILED(create(device, IID_PPV_ARGS(&factory))) ||
			FAILED(factory->CreateInterface(device, IID_PPV_ARGS(&ext))) ||
			FAILED(ext->CheckExtFeatureSupport(AmdExtD3DCheckFeatureSupportType::Flags, &flags, sizeof(flags))) ||
			!flags.pipelinePalElf)
			return {};

		HMODULE module{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&CreatePipeline), &module))
			return {};
		if (expected == AmdLayout::None || expected != WaveMatrix::Layout())
			return {};

		// Combined DLL keeps gfx1201 IDs in 5xx-7xx and gfx1100 IDs in 15xx-17xx; never substitutes across arches.
		WORD resourceId = elfId;
		if (expected == AmdLayout::Rdna3)
			resourceId = WORD(1000 + elfId);

		const auto elf = Resource(module, resourceId);
		Pipeline pipe;
		pipe.resource = elfId;
		if (!elf.pShaderBytecode)
			return {};

		// Strictly validate AMDGPU ELF header and architecture e_flags byte (0x41=gfx1100, 0x4e=gfx1201).
		const auto* bytes = static_cast<const unsigned char*>(elf.pShaderBytecode);
		if (elf.BytecodeLength < 64 || std::memcmp(bytes, "\177ELF", 4) ||
			bytes[4] != 2 || bytes[5] != 1 || bytes[18] != 224 || bytes[19] ||
			bytes[48] != (expected == AmdLayout::Rdna3 ? 0x41 : 0x4e))
			return {};

		if (rootId)
		{
			const auto root = Resource(module, rootId);
			if (!root.pShaderBytecode || FAILED(device->CreateRootSignature(0, root.pShaderBytecode,
				root.BytecodeLength, IID_PPV_ARGS(&pipe.root))))
				return {};
		}

		AmdExtD3DPipelineElfInfo info{};
		info.type = AmdExtD3DStructPipelineElf;
		info.threadsPerGroup = { groupX, groupY, 1 };
		info.pElfBinary = elf.pShaderBytecode;
		info.elfSizeInBytes = elf.BytecodeLength;

		std::vector<unsigned char> patched;
		HRESULT result = E_FAIL;
		if (expected == AmdLayout::Rdna4 && IsRdna4Navi44(deviceId))
		{
			patched.assign(bytes, bytes + elf.BytecodeLength);
			patched[48] = 0x48;
			info.pElfBinary = patched.data();
			result = ext->CreateComputePipelineFromElf(&info, IID_PPV_ARGS(&pipe.pso));
			if (FAILED(result) || !pipe.pso)
			{
				pipe.pso.Reset();
				info.pElfBinary = elf.pShaderBytecode;
				result = ext->CreateComputePipelineFromElf(&info, IID_PPV_ARGS(&pipe.pso));
			}
		}
		else
		{
			result = ext->CreateComputePipelineFromElf(&info, IID_PPV_ARGS(&pipe.pso));
		}

		if (FAILED(result) || !pipe.pso)
		{
			Log::Warn("{} ACO resource {} import failed ({:08x})", TargetName(expected, deviceId), elfId, unsigned(result));
			return {};
		}
		return pipe;
	}

	inline Pipeline Import(ID3D12Device* device, WORD rootId, WORD elfId, UINT groupX, UINT groupY)
	{
		const auto [support, expected, deviceId] = QueryDriver(device);
		if (support != AcoSupport::Known && support != AcoSupport::Passed)
			return {};
		return CreatePipeline(device, expected, rootId, elfId, groupX, groupY, deviceId);
	}

	// Upstream 740 clear-splat-view and 792 2x2x2 WMMA readback self-tests.
	inline bool TestDispatch(ID3D12Device* device, Pipeline& pipe, bool matrix = false)
	{
		constexpr UINT cleared = 512 * 16, size = cleared + 256;
		const D3D12_COMMAND_QUEUE_DESC queueDesc{ D3D12_COMMAND_LIST_TYPE_COMPUTE };
		const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
			D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		ComPtr<ID3D12Fence> fence;
		ComPtr<ID3D12DescriptorHeap> heap;
		ComPtr<ID3D12Resource> upload, scratch, readback;
		auto buffer = [device](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& resource) {
			const D3D12_HEAP_PROPERTIES props{ type };
			const D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
				{ 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, type == D3D12_HEAP_TYPE_DEFAULT ?
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE };
			return device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
				IID_PPV_ARGS(&resource));
		};
		if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
			FAILED(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&allocator))) ||
			FAILED(device->CreateCommandList(0, queueDesc.Type, allocator.Get(), pipe.pso.Get(), IID_PPV_ARGS(&list))) ||
			FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
			FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
			FAILED(buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload)) ||
			FAILED(buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, scratch)) ||
			FAILED(buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)))
			return false;

		void* mapped = nullptr;
		if (FAILED(upload->Map(0, nullptr, &mapped)))
			return false;
		std::memset(mapped, 0xa5, size);
		upload->Unmap(0, nullptr);

		D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_TYPELESS;
		view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = size / 4;
		view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device->CreateUnorderedAccessView(scratch.Get(), nullptr, &view, heap->GetCPUDescriptorHandleForHeapStart());
		list->CopyResource(scratch.Get(), upload.Get());

		D3D12_RESOURCE_BARRIER barrier{ D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
		barrier.Transition = { scratch.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		list->ResourceBarrier(1, &barrier);

		ID3D12DescriptorHeap* heaps[]{ heap.Get() };
		list->SetDescriptorHeaps(1, heaps);
		list->SetComputeRootSignature(pipe.root.Get());
		list->SetComputeRootDescriptorTable(4, heap->GetGPUDescriptorHandleForHeapStart());
		if (matrix)
		{
			UINT words[20]{ 4096 };
			const auto va = upload->GetGPUVirtualAddress();
			words[16] = UINT(va);
			words[17] = UINT(va >> 32) & 0xffffu;
			words[18] = size;
			words[19] = 0x22014facu;
			list->SetComputeRoot32BitConstants(0, 20, words, 0);
			list->Dispatch(2, 2, 2);
		}
		else
		{
			list->Dispatch(1, 1, 1);
		}

		barrier.Transition = { scratch.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		list->ResourceBarrier(1, &barrier);
		list->CopyResource(readback.Get(), scratch.Get());
		if (FAILED(list->Close()))
			return false;

		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!event)
			return false;
		ID3D12CommandList* lists[]{ list.Get() };
		queue->ExecuteCommandLists(1, lists);
		if (FAILED(queue->Signal(fence.Get(), 1)) || FAILED(fence->SetEventOnCompletion(1, event)) ||
			WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)
		{
			Log::Warn("Dedicated ACO: self-test submission did not complete");
			pipe.root.Detach(); pipe.pso.Detach(); queue.Detach(); allocator.Detach(); list.Detach();
			fence.Detach(); heap.Detach(); upload.Detach(); scratch.Detach(); readback.Detach();
			return false;
		}
		CloseHandle(event);

		if (FAILED(device->GetDeviceRemovedReason()) || FAILED(readback->Map(0, nullptr, &mapped)))
			return false;
		bool ok = true;
		for (UINT i = 0; i < size / 4; ++i)
		{
			int expectedVal = i >= cleared / 4 ? int(0xa5a5a5a5u) : 0;
			if (matrix && i < cleared / 4)
			{
				const int row = (i / 16) % 16, col = i % 16;
				expectedVal = int(i / 256) * 4096 + 0xa5;
				for (int k = 0; k < 16; ++k)
					expectedVal += ((row * 7 + k * 3 + 2) % 31 - 15) * ((col * 3 + k * 5 + 1) % 23 - 11);
			}
			if (static_cast<const int*>(mapped)[i] != expectedVal)
			{
				Log::Warn("Dedicated ACO: self-test mismatch at byte {} (resource {})", 4 * i, pipe.resource);
				ok = false;
				break;
			}
		}
		readback->Unmap(0, nullptr);
		return ok;
	}

	inline AcoSupport TestDriver(ID3D12Device* device)
	{
		static std::mutex mutex;
		std::scoped_lock guard(mutex);
		auto [result, expected, deviceId] = QueryDriver(device, true);
		if (result != AcoSupport::NeedsTest)
			return result;
		if (!WaveMatrix::TestedAcoLayout(device, expected))
		{
			result = AcoSupport::MatrixFailed;
		}
		else
		{
			auto pipe = CreatePipeline(device, expected, kRootNetwork, kSelfTestClear, 128, 1, deviceId);
			result = !pipe.pso ? AcoSupport::ImportFailed :
				TestDispatch(device, pipe) ? AcoSupport::Passed : AcoSupport::DispatchFailed;
			if (result == AcoSupport::Passed)
			{
				auto matrix = CreatePipeline(device, expected, kRootNetwork, kSelfTestMatrix, 32, 1, deviceId);
				if (!matrix.pso)
					result = AcoSupport::ImportFailed;
				else if (!TestDispatch(device, matrix, true))
					result = AcoSupport::MatrixReadbackFailed;
			}
		}
		if (FAILED(device->SetPrivateData(kDriverTestGuid, sizeof(result), &result)))
			result = AcoSupport::CacheFailed;
		if (result == AcoSupport::Passed)
			Log::Info("Dedicated ACO: {} PAL 740 clear and 792 WMMA 2x2x2 readback passed", TargetName(expected, deviceId));
		else
			Log::Warn("Dedicated ACO: {}", NetworkPort::AcoBlockReason(result));
		return result;
	}
} // namespace NativeAco
