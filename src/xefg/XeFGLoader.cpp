// SPDX-License-Identifier: GPL-3.0-only
// Portions copyright (C) 2026 FakeMichau and dlssg-to-xefg contributors
// 2RadeonNR modifications copyright (C) 2026-2027 kagennotsuki
// Based on GPL-3.0 dlssg-to-xefg code; distributed under GNU GPL version 3 (GPL-3.0-only)
// with NO warranty. Full license text: repository root LICENSE (Licenses/GPL-3.0.txt).
// Modified for 2RadeonNR cross-GPU NR and secondary-GPU XeFG integration (2026-2027).

// Adapted from FakeMichau/dlssg-to-xefg (GPL-3.0) XeFGLoader.cpp for 2RadeonNR.
// Adds OptiScaler\ / mgpu\ priority search and unique-basename shadow-copy isolation
// when the host game has already preloaded an older libxess_fg.dll (e.g. Cyberpunk 2077 1.1.0.19).
#include "XeFG.h"
#include "../pbz_fg_diag.h"
#include "Log.h"
#include "Util.h"

#include <Psapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace
{
	constexpr wchar_t XeFGDllName[] = L"libxess_fg.dll";

	std::wstring Utf8ToWide(const std::string& s)
	{
		if (s.empty()) return {};
		int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
		if (n <= 0) return {};
		std::wstring w((size_t)n, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
		return w;
	}

	std::filesystem::path ExeDirPath()
	{
		wchar_t p[MAX_PATH]{};
		DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
		if (n == 0 || n >= MAX_PATH) return {};
		return std::filesystem::path(p).parent_path();
	}

	std::vector<HMODULE> LoadedXeFGModules()
	{
		std::vector<HMODULE> modules(1024);
		DWORD needed = 0;

		if (!EnumProcessModules(GetCurrentProcess(), modules.data(), (DWORD)(modules.size() * sizeof(HMODULE)), &needed))
			return {};

		modules.resize(std::min<size_t>(modules.size(), needed / sizeof(HMODULE)));
		std::erase_if(modules,
			[](HMODULE m) { return _wcsicmp(ModulePath(m).filename().c_str(), XeFGDllName) != 0; });

		return modules;
	}

	bool TryModule(HMODULE module)
	{
		Log::Info("Trying {}", XeFG::PathText(ModulePath(module)));

		if (XeFG::Resolve(module))
			return true;

		Log::Warn("Incompatible libxess_fg.dll");
		return false;
	}

	bool TryPathIsolated(const std::filesystem::path& path)
	{
		if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
			return false;

		// Always isolate via a unique-basename shadow copy in %TEMP%\2radeonnr_xefg_cache\ so we get
		// a clean, unhooked instance even when the game or OptiScaler already loaded & hooked libxess_fg.dll.
		wchar_t wantFull[MAX_PATH]{};
		GetFullPathNameW(path.c_str(), MAX_PATH, wantFull, nullptr);
		HMODULE module = nullptr;
		bool isShadow = false;
		WIN32_FILE_ATTRIBUTE_DATA fad{};
		if (wantFull[0] && GetFileAttributesExW(wantFull, GetFileExInfoStandard, &fad))
		{
			wchar_t tmpDir[MAX_PATH]{};
			if (GetTempPathW(MAX_PATH, tmpDir))
			{
				std::wstring cacheDir = std::wstring(tmpDir) + L"2radeonnr_xefg_cache\\";
				CreateDirectoryW(cacheDir.c_str(), nullptr);
				wchar_t shadowName[128]{};
				swprintf_s(shadowName, L"2r_xefg_%lu_%lu.dll",
					(unsigned long)fad.nFileSizeLow,
					(unsigned long)fad.ftLastWriteTime.dwLowDateTime);
				std::wstring shadowPath = cacheDir + shadowName;
				PBZ_MARK("FG.shadow.copy.check");
				if (GetFileAttributesW(shadowPath.c_str()) == INVALID_FILE_ATTRIBUTES)
					CopyFileW(wantFull, shadowPath.c_str(), FALSE);
				PBZ_MARK("FG.shadow.load.begin");
				if (HMODULE sm = LoadLibraryExW(shadowPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
				{
					PBZ_MARK("FG.shadow.load.end");
					Log::Info("Isolated clean libxess_fg.dll via shadow copy ({})", XeFG::PathText(path));
					module = sm;
					isShadow = true;
				}
			}
		}
		if (!module)
		{
			PBZ_MARK("FG.original.load.begin");
			module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		}
		if (!module)
		{
			Log::Warn("Can't load {}", XeFG::PathText(path));
			return false;
		}

		PBZ_MARK("FG.resolve.begin");
		if (TryModule(module))
		{
			XeFG::SetSourceDirectory(path.parent_path());
			return true;
		}

		if (!isShadow)
			FreeLibrary(module);
		return false;
	}

	bool Search()
	{
		std::vector<std::filesystem::path> cands;
		const auto modDir = ThisModulePath().parent_path();
		const auto exeDir = ExeDirPath();

		// 1. Optional explicit override file xess_proxy.xefg_dll.txt
		for (const auto& base : { modDir, exeDir })
		{
			if (base.empty()) continue;
			const auto cfg = base / L"xess_proxy.xefg_dll.txt";
			FILE* f = nullptr;
			if (_wfopen_s(&f, cfg.c_str(), L"r") == 0 && f)
			{
				char line[512]{};
				if (fgets(line, sizeof(line), f))
				{
					size_t len = strlen(line);
					while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' '))
						line[--len] = '\0';
					if (len > 0) cands.emplace_back(Utf8ToWide(line));
				}
				fclose(f);
			}
		}

		// 2. Prefer OptiScaler\ and mgpu\ (1.3.1/1.3.4) over game root bin\x64\libxess_fg.dll (often 1.1.x)
		if (!exeDir.empty())
		{
			cands.push_back(exeDir / L"OptiScaler" / XeFGDllName);
			cands.push_back(exeDir / L"mgpu" / XeFGDllName);
		}
		if (!modDir.empty())
		{
			cands.push_back(modDir / L"OptiScaler" / XeFGDllName);
			cands.push_back(modDir.parent_path() / XeFGDllName);
			cands.push_back(modDir / XeFGDllName);
		}
		if (!exeDir.empty())
		{
			cands.push_back(exeDir / XeFGDllName);
		}

		for (const auto& p : cands)
		{
			if (TryPathIsolated(p))
				return true;
		}

		for (HMODULE module : LoadedXeFGModules())
		{
			if (!TryModule(module))
				continue;

			XeFG::SetSourceDirectory(ModulePath(module).parent_path());
			HMODULE pinned = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(module), &pinned);
			return true;
		}

		Log::Error("No compatible libxess_fg.dll found");
		return false;
	}
} // namespace

static std::atomic<XeFG::LoadState> state = XeFG::LoadState::NotTried;

bool XeFG::Load()
{
	static const bool loaded = []
		{
			const bool found = Search();
			state = found ? LoadState::Loaded : LoadState::Failed;
			return found;
		}();

	return loaded;
}

XeFG::LoadState XeFG::State() { return state; }
