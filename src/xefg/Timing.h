// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

// GPU time of the dll's evaluations per real frame, for the OptiScaler tab
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

namespace Timing
{
	// Someone reads the times: the tab was drawn a moment ago
	bool Wanted();
	void TabDrawn();

	// A real frame's first evaluation is about to be recorded
	void RealFrame();
	uint64_t CurrentFrame();

	// GPU time of one evaluation of real frame
	void Add(uint64_t frame, float ms);

	// The average over the last real frames, generated 0 while there is none yet
	struct Times
	{
		float perGenerated = 0.0f;
		float perReal = 0.0f;
		uint32_t generated = 0; // frames between two real frames
	};

	Times Get();

	// Optional diagnostics. Only a sampled Execute on the submitting thread may
	// append queries. Present seals the batch and polls older batches without waiting.
	enum class Stage : uint8_t { Coarse, Refine, Upsample, Fusion, Splat, Count };
	struct StageSample;
	void ConfigureStages(ID3D12Device* device, ID3D12CommandQueue* queue);
	void PrepareStages(uint64_t submit);
	StageSample* BeginStages(ID3D12GraphicsCommandList* list, uint64_t submit, uint64_t cycle, uint32_t first);
	void MarkStage(StageSample* sample, Stage stage, bool start);
	void EndStages(StageSample* sample, bool success);
	void PollStages();
	void CloseStages();
} // namespace Timing

// Times what is recorded into the game's command list between Begin and End with timestamp queries, and hands the
// result to Timing some evaluations later, when the GPU is surely done with it
class GpuTimer
{
public:
	void Begin(ID3D12Device* device, ID3D12GraphicsCommandList* list);
	void End(ID3D12GraphicsCommandList* list);

private:
	// Evaluations between recording one and reading its timestamps, as DeferredDestroy waits
	static constexpr uint32_t Slots = 32;

	struct Slot
	{
		uint64_t frame = 0;
		bool pending = false;
	};

	bool Create(ID3D12Device* device);

	Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
	Microsoft::WRL::ComPtr<ID3D12Resource> readback;
	uint64_t frequency = 0;
	Slot slots[Slots];
	uint32_t next = 0;
	bool open = false;
	bool failed = false;
};
