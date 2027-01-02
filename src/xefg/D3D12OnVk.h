// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

#pragma once
// Stub for 2RadeonNR: GPU-B worker device is always native D3D12.
#include <d3d12.h>

namespace D3D12OnVk
{
	inline bool IsDevice(ID3D12Device*) { return false; }
} // namespace D3D12OnVk
