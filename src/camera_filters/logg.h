// CameraFilters - lightweight log bridge into 2RadeonNR.
#pragma once

namespace cfx {
namespace logg {

using SinkFn = void (*)(const char* utf8Line);

// Optional host log sink (installed by 2RadeonNR at startup).
void SetSink(SinkFn sink);

// Formats a UTF-8 log line and forwards it to the installed sink (or OutputDebugStringA).
void Write(const char* fmt, ...);

void Shutdown();

} // namespace logg
} // namespace cfx
