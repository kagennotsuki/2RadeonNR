// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

#pragma once

#include <d3d12.h>

#include <cstdint>
#include <mutex>

// Runs the two hottest layers of XeFG's default network on int8 wave matrices on native D3D12: XeFG's shaders for
// them are replaced by the dll's own when libxess_fg creates them, same output bits. Two ways to reach the matrix units:
// - AMD's driver extension (shader intrinsics), where it reports int8 16x16x16 wave matrices and a one-time
//   multiply-accumulate on the game's device gives the register layout the kernels assume (RDNA4). DLSSG_TO_XEFG_WMMA_SELFTEST=0
//   skips that test and trusts the reported properties
// - Shader Model 6.10 LinAlg, where the D3D12 runtime (Agility SDK 1.621+) and driver have int8 wave32 matrices in a
//   shape the kernels are written for (LinAlgShape), any vendor. XeFG's own shaders are only replaced with 16x16x16
//   ones, the network port has kernels for both shapes
// DLSSG_TO_XEFG_WMMA=0 turns both off for good. Without wave matrices the network port can run on int8 dot products
// (Shader Model 6.6), see Support::dots
namespace WaveMatrix
{
	enum class Path : int32_t
	{
		None, // XeFG's own shaders
		AmdIntrinsics,
		LinAlg,
		CooperativeMatrix, // VK_KHR_cooperative_matrix, D3D12OnVk devices: the network port's kernels only
		DotProduct,        // int8 dot products: the network port's kernels only, DXIL on native D3D12
	};

	// How AMD's int8 16x16x16 wave32 matrices (the driver extension's intrinsics) fill the lanes' registers:
	// - Rdna4: lane l holds row / column l % 16 of A / B with K bytes (l / 16) * 8 .. + 7, and accumulator rows
	//   (l / 16) * 8 + r in dword r
	// - Rdna3: lane l holds row / column l % 16 with all 16 K bytes (the other half of the wave repeats it), and
	//   accumulator rows 2 * r + l / 16 in dword r
	// - Rdna3Emulated: the Rdna3 kernels with the multiply computed by wave reads, on any GPU (dev builds)
	enum class AmdLayout : int32_t
	{
		None,
		Rdna4,
		Rdna3,
		Rdna3Emulated,
	};

	enum class DotProducts { None, Usable, Preferred };
	struct DotSupport
	{
		DotProducts dots = DotProducts::None;
		uint32_t subgroupSize = 32;
	};

	// The LinAlg int8 wave32 matrices the kernels use, A (M x K) x B (K x N):
	// - M16K16N16: AMD, Intel
	// - M16K32N8: NVIDIA
	// - M16K32N8Emulated: the 16x32x8 kernels with their matrices made of 16x16x16 ones (dev builds,
	//   DLSSG_TO_XEFG_LINALG_SHAPE=k32emu)
	enum class LinAlgShape : int32_t
	{
		None,
		M16K16N16,
		M16K32N8,
		M16K32N8Emulated,
	};

	// Which tile configurations the 16x32x8 kernels run in, each measured on one GPU: Rtx30 on an RTX 3080 Ti, Rtx50
	// on an RTX 5090 D. An RTX 5060 Ti is 4 to 5% off its best with Rtx30 and 7 to 15% off with Rtx50, so only the
	// RTX 5090's chip (PCI devices 0x2B80 to 0x2BFF) gets Rtx50; DLSSG_TO_XEFG_LINALG_TUNING=rtx30 / rtx50 picks one
	enum class LinAlgTuning : int32_t
	{
		Rtx30,
		Rtx50,
	};

	struct Support
	{
		bool amdIntrinsics = false;
		bool linAlg = false;
		// The network port's DXIL dot product kernels (dot4add_i8packed, [WaveSize]): Shader Model 6.6 and waves of
		// their size. Auto prefers RDNA2 or DLSSG_TO_XEFG_DOT=1. DOT_WAVE selects 32/64.
		DotSupport dots;
	};

	// A network-only path cannot accelerate a disabled network port.
	constexpr Path AutoPath(const Support& support, bool networkPort)
	{
		if (networkPort && support.dots.dots == DotProducts::Preferred)
			return Path::DotProduct;
		if (support.amdIntrinsics)
			return Path::AmdIntrinsics;
		if (support.linAlg)
			return Path::LinAlg;
		return networkPort && support.dots.dots == DotProducts::Usable ? Path::DotProduct : Path::None;
	}

	// The NVIDIA kernels only replace complete network parts. The official model stays bound.
	constexpr Path NvidiaPath(LinAlgShape shape, DotProducts dots, bool automatic)
	{
		if (shape == LinAlgShape::M16K32N8)
			return Path::LinAlg;
		return automatic && dots != DotProducts::None ? Path::DotProduct : Path::None;
	}

	// What device can, checked once per process. The first time it can do either, enables AMD's shader intrinsics on
	// it where those work and hooks its root signature and compute pipeline creation
	Support Prepare(ID3D12Device* device);

	// The register layout the AMD intrinsics were found to have (None: not usable), after Prepare
	AmdLayout Layout();

	// The LinAlg matrices found on the device (None: no LinAlg), after Prepare
	LinAlgShape LinAlg();

	// The tile configurations for the device's 16x32x8 matrices, after Prepare
	LinAlgTuning Tuning();

	// The wave size of the DXIL dot product kernels, after Prepare
	uint32_t DotWaveSize();

	// Whether AMD's driver extension answers for device, which spoofing the DXGI adapter doesn't change
	bool HasAmdExtension(ID3D12Device* device);
	bool IsRdna4(ID3D12Device* device);
	bool TestedAcoLayout(ID3D12Device* device, AmdLayout expected);

	// XeFG creates pipelines on its own worker threads and joins them during initialization.
	// Only initialization callers serialize. The device hooks never take this lock.
	class Scope
	{
	public:
		Scope(ID3D12Device* device, Path path, uint32_t width, uint32_t height);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		std::unique_lock<std::recursive_mutex> guard;
		ID3D12Device* previousDevice;
		Path previousPath;
		uint64_t previousPixels;
	};

	// Legacy configuration entry point. Does not authorize interception outside Scope.
	void Use(Path path, uint32_t width, uint32_t height);
} // namespace WaveMatrix
