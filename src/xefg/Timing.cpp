// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

#include "Timing.h"
#include "Log.h"

#include <Windows.h>

#include <atomic>
#include <algorithm>
#include <memory>
#include <deque>
#include <mutex>
#include <numeric>

namespace
{
	// Real frames the tab's line covers
	constexpr size_t Window = 60;
	constexpr ULONGLONG TabIdleMs = 2000;

	std::mutex mutex;
	std::atomic<ULONGLONG> tabDrawnAt = 0;
	uint64_t currentFrame = 0;

	// The real frame whose evaluations are coming in
	uint64_t openFrame = 0;
	float openMs = 0.0f;
	uint32_t openEvaluations = 0;

	std::deque<float> window; // GPU ms per real frame
	uint32_t generated = 0;   // evaluations of the real frame that came in last
} // namespace

bool Timing::Wanted() { return GetTickCount64() - tabDrawnAt < TabIdleMs; }

void Timing::TabDrawn() { tabDrawnAt = GetTickCount64(); }

void Timing::RealFrame()
{
	std::scoped_lock lock(mutex);
	currentFrame++;
}

uint64_t Timing::CurrentFrame()
{
	std::scoped_lock lock(mutex);
	return currentFrame;
}

void Timing::Add(uint64_t frame, float ms)
{
	std::scoped_lock lock(mutex);
	if (openEvaluations && frame != openFrame)
	{
		// All evaluations of the open real frame are in
		window.push_back(openMs);
		if (window.size() > Window)
			window.pop_front();
		generated = openEvaluations;
		openMs = 0.0f;
		openEvaluations = 0;
	}

	openFrame = frame;
	openMs += ms;
	openEvaluations++;
}

Timing::Times Timing::Get()
{
	std::scoped_lock lock(mutex);
	if (window.empty() || !generated)
		return {};

	const float perReal = std::accumulate(window.begin(), window.end(), 0.0f) / float(window.size());
	return { perReal / float(generated), perReal, generated };
}

bool GpuTimer::Create(ID3D12Device* device)
{
	// Any direct queue of the device has the frequency of the one the game's list runs on
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	const D3D12_COMMAND_QUEUE_DESC queueDesc{ D3D12_COMMAND_LIST_TYPE_DIRECT };
	const D3D12_QUERY_HEAP_DESC heapDesc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Slots * 2 };
	const D3D12_HEAP_PROPERTIES heapProperties{ D3D12_HEAP_TYPE_READBACK };
	const D3D12_RESOURCE_DESC bufferDesc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, Slots * 2 * sizeof(uint64_t), 1, 1, 1,
		DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };

	if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
		FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency ||
		FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
		FAILED(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
	{
		Log::Warn("Timing: no timestamp queries on this device, GPU times aren't measured");
		heap.Reset();
		return false;
	}

	return true;
}

void GpuTimer::Begin(ID3D12Device* device, ID3D12GraphicsCommandList* list)
{
	if (failed || !Timing::Wanted())
		return;

	if (!heap && !Create(device))
	{
		failed = true;
		return;
	}

	// The slot's last use is Slots evaluations old
	if (auto& slot = slots[next]; slot.pending)
	{
		slot.pending = false;
		const D3D12_RANGE range{ next * 2 * sizeof(uint64_t), (next + 1) * 2 * sizeof(uint64_t) };
		uint64_t* ticks = nullptr;
		if (SUCCEEDED(readback->Map(0, &range, reinterpret_cast<void**>(&ticks))))
		{
			const uint64_t begin = ticks[next * 2], end = ticks[next * 2 + 1];
			const D3D12_RANGE nothing{};
			readback->Unmap(0, &nothing);

			// A list that was never executed leaves what was there before
			const float ms = float(double(end - begin) * 1000.0 / double(frequency));
			if (begin && end > begin && ms < 1000.0f)
				Timing::Add(slot.frame, ms);
		}
	}

	list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, next * 2);
	slots[next].frame = Timing::CurrentFrame();
	open = true;
}

void GpuTimer::End(ID3D12GraphicsCommandList* list)
{
	if (!open)
		return;

	open = false;
	list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, next * 2 + 1);
	list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, next * 2, 2, readback.Get(), next * 2 * sizeof(uint64_t));
	slots[next].pending = true;
	next = (next + 1) % Slots;
}

// One-use query ranges avoid reading stale timestamps if XeFG discards a list.
// The bounded capture is independent of the menu timer and never waits on the GPU.
namespace Timing
{
	constexpr unsigned MaxExecutions = 1024;
	constexpr unsigned QueriesPerExec = 64;
	constexpr unsigned StageCount = static_cast<unsigned>(Stage::Count);

	struct StageSample
	{
		ID3D12GraphicsCommandList* list = nullptr;
		ID3D12QueryHeap* heap = nullptr;
		uint64_t submit = 0, cycle = 0, fenceValue = 0;
		unsigned first = 0, base = 0, count = 0;
		Stage stages[QueriesPerExec / 2]{};
		bool invalid = false;

		void Stamp()
		{
			list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, base + count++);
		}
	};

	namespace
	{
		struct Capture
		{
			Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
			Microsoft::WRL::ComPtr<ID3D12Fence> fence;
			Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
			Microsoft::WRL::ComPtr<ID3D12Resource> readback;
			uint64_t frequency = 0, submit = 0, signal = 0;
			DWORD owner = 0;
			unsigned used = 0, sealed = 0, read = 0, rejected = 0, dropped = 0;
			StageSample samples[MaxExecutions]{};
		};

		std::mutex stageLock;
		std::shared_ptr<Capture> capture;
		thread_local std::shared_ptr<Capture> recordingCapture;

		void ReadCompleted(Capture& c)
		{
			const auto done = c.fence->GetCompletedValue();
			if (done == UINT64_MAX || c.read == c.sealed || c.samples[c.read].fenceValue > done)
				return;
			const D3D12_RANGE range{ c.read * QueriesPerExec * sizeof(uint64_t), c.sealed * QueriesPerExec * sizeof(uint64_t) };
			uint64_t* data = nullptr;
			if (FAILED(c.readback->Map(0, &range, reinterpret_cast<void**>(&data))))
				return;
			while (c.read < c.sealed && c.samples[c.read].fenceValue <= done)
			{
				const auto& s = c.samples[c.read++];
				const auto ticks = data + s.base;
				if (s.invalid || !ticks[0] || !std::is_sorted(ticks, ticks + s.count) ||
					ticks[s.count - 1] <= ticks[0] || ticks[s.count - 1] - ticks[0] >= c.frequency)
				{
					++c.rejected;
					continue;
				}
				double us[StageCount]{};
				unsigned calls[StageCount]{};
				const double scale = 1e6 / double(c.frequency);
				for (unsigned i = 1; i + 1 < s.count; i += 2)
				{
					const auto stage = static_cast<unsigned>(s.stages[i / 2]);
					us[stage] += double(ticks[i + 1] - ticks[i]) * scale;
					++calls[stage];
				}
				Log::Info("XeFG-GPU seq={} cycle={} first={} totalUs={:.3f} coarseUs={:.3f} refineUs={:.3f} "
					"upUs={:.3f} fusionUs={:.3f} splatUs={:.3f} calls={},{},{},{},{}",
					s.submit, s.cycle, s.first, double(ticks[s.count - 1] - ticks[0]) * scale,
					us[0], us[1], us[2], us[3], us[4], calls[0], calls[1], calls[2], calls[3], calls[4]);
			}
			const D3D12_RANGE nothing{};
			c.readback->Unmap(0, &nothing);
		}
	}

	void ConfigureStages(ID3D12Device* device, ID3D12CommandQueue* queue)
	{
		wchar_t setting[2]{};
		if (GetEnvironmentVariableW(L"NR_XEFG_GPU_PROBE", setting, 2) != 1 || setting[0] != L'1')
			return;
		auto c = std::make_shared<Capture>();
		const D3D12_QUERY_HEAP_DESC hd{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, MaxExecutions * QueriesPerExec };
		const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
		const D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, hd.Count * sizeof(uint64_t), 1, 1, 1,
			DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
		if (FAILED(queue->GetTimestampFrequency(&c->frequency)) || !c->frequency ||
			FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c->fence))) ||
			FAILED(device->CreateQueryHeap(&hd, IID_PPV_ARGS(&c->heap))) ||
			FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c->readback))))
		{
			Log::Warn("XeFG-GPU unavailable");
			return;
		}
		c->queue = queue;
		std::lock_guard guard(stageLock);
		capture = std::move(c);
	}

	void PrepareStages(uint64_t submit)
	{
		std::lock_guard guard(stageLock);
		if (!capture) return;
		capture->owner = GetCurrentThreadId();
		capture->submit = submit;
	}

	StageSample* BeginStages(ID3D12GraphicsCommandList* list, uint64_t submit, uint64_t cycle, uint32_t first)
	{
		std::lock_guard guard(stageLock);
		if (!capture) return nullptr;
		auto& c = *capture;
		if (recordingCapture || c.used == MaxExecutions || c.owner != GetCurrentThreadId() || c.submit != submit ||
			list->GetType() != c.queue->GetDesc().Type)
		{
			++c.dropped;
			return nullptr;
		}
		recordingCapture = capture;
		auto& s = c.samples[c.used];
		s.list = list;
		s.heap = c.heap.Get();
		s.base = c.used++ * QueriesPerExec;
		s.submit = submit;
		s.cycle = cycle;
		s.first = first;
		s.Stamp();
		return &s;
	}

	void MarkStage(StageSample* s, Stage stage, bool start)
	{
		if (!s || s->invalid) return;
		if (s->count >= QueriesPerExec - 1 || (s->count % 2 == 1) != start)
		{
			s->invalid = true;
			return;
		}
		if (start) s->stages[s->count / 2] = stage;
		s->Stamp();
	}

	void EndStages(StageSample* s, bool success)
	{
		if (!s) return;
		s->invalid |= !success || s->count % 2 == 0;
		s->Stamp();
		s->list->ResolveQueryData(s->heap, D3D12_QUERY_TYPE_TIMESTAMP, s->base, s->count,
			recordingCapture->readback.Get(), s->base * sizeof(uint64_t));
		std::lock_guard guard(stageLock);
		s->list = nullptr;
		recordingCapture.reset();
	}

	void PollStages()
	{
		std::lock_guard guard(stageLock);
		if (!capture) return;
		auto& c = *capture;
		c.owner = 0;
		ReadCompleted(c);
		if (c.sealed == c.used) return;
		for (unsigned i = c.sealed; i < c.used; ++i)
			if (c.samples[i].list) return;
		if (FAILED(c.queue->Signal(c.fence.Get(), ++c.signal))) return;
		while (c.sealed < c.used)
			c.samples[c.sealed++].fenceValue = c.signal;
	}

	void CloseStages()
	{
		std::lock_guard guard(stageLock);
		if (!capture) return;
		ReadCompleted(*capture);
		Log::Info("XeFG-GPU summary recorded={} read={} rejected={} pending={} dropped={}",
			capture->used, capture->read, capture->rejected, capture->used - capture->read, capture->dropped);
		capture.reset();
	}
}
