#pragma once
// Stub for 2RadeonNR: GPU-B worker device is always native D3D12.
#include <d3d12.h>

namespace D3D12OnVk
{
	inline bool IsDevice(ID3D12Device*) { return false; }
} // namespace D3D12OnVk
