// Bridge between upstream FakeMichau/dlssg-to-xefg (GPL-3.0) Log/Plugin interfaces and 2RadeonNR.
#include "Log.h"
#include "Plugin.h"

#include <Windows.h>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace TwoRadeonXeFgBridge
{
	using LogCallback = void (*)(const char* msg);
	static std::atomic<LogCallback> g_logCb{ nullptr };

	void SetLogCallback(LogCallback cb) { g_logCb.store(cb, std::memory_order_release); }

	static std::mutex g_statusMtx;
	static Plugin::Status g_status{};
	static ULONGLONG g_reportedAt = 0;

	bool GetStatus(Plugin::Status& outStatus)
	{
		std::scoped_lock lk(g_statusMtx);
		outStatus = g_status;
		return g_reportedAt != 0 && (GetTickCount64() - g_reportedAt) < 1500;
	}

	void ClearStatus()
	{
		std::scoped_lock lk(g_statusMtx);
		g_status = {};
		g_reportedAt = 0;
	}
} // namespace TwoRadeonXeFgBridge

void Log::Write(std::string_view level, std::string_view message)
{
	if (level == "debug")
		return;
	auto cb = TwoRadeonXeFgBridge::g_logCb.load(std::memory_order_acquire);
	if (!cb)
		return;
	std::string line;
	line.reserve(16 + level.size() + message.size());
	line.append("XeFG[");
	line.append(level);
	line.append("]: ");
	line.append(message);
	cb(line.c_str());
}

void Plugin::Report(const Status& reported)
{
	std::scoped_lock lk(TwoRadeonXeFgBridge::g_statusMtx);
	TwoRadeonXeFgBridge::g_status = reported;
	TwoRadeonXeFgBridge::g_reportedAt = GetTickCount64();
}
