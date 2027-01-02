// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

#pragma once

#include <d3d12.h>

// XeFG picks its flow network shaders by the DXGI adapter's VendorId: AMD's set when it reads 0x1002, a slower generic
// one for any other vendor. Adapter spoofers (OptiScaler's, so that games offer DLSS) make an AMD GPU read as NVIDIA.
// While a Scope is alive on a thread, only the selected adapter is reported to libxess_fg as 0x1002, if AMD's driver
// extension answers for the device. The game and OptiScaler see what they saw before.
// DLSSG_TO_XEFG_REAL_VENDOR=0 turns it off for good
namespace RealVendor
{
	// Around XeFG's context creation and init, on the creating thread. Installs the adapter hooks on first use
	class Scope
	{
	public:
		explicit Scope(ID3D12Device* device);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		LUID previousLuid{};
		bool active = false;
	};
} // namespace RealVendor
