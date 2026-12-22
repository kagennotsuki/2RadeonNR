// CameraFilters - standalone INI settings (CameraFilters.ini next to the game exe).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "settings.h"

namespace cfx {
namespace settings {

namespace {

constexpr DWORD kMaxPath = 32768;
wchar_t g_iniPathW[kMaxPath] = {};
char g_iniPathUtf8[kMaxPath * 4] = {};
char g_gameName[128] = {};
const wchar_t* kSection = L"CameraFilters";
const wchar_t* kGamesSection = L"Games";

std::wstring ToWide(const char* utf8)
{
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), len);
    w.resize(static_cast<size_t>(len - 1));
    return w;
}

std::string ToUtf8(const wchar_t* wide)
{
    int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0)
        return {};
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, s.data(), len, nullptr, nullptr);
    s.resize(static_cast<size_t>(len - 1));
    return s;
}

bool ParseFloatC(const wchar_t* text, float& out)
{
    if (!text || !*text)
        return false;
    char ascii[64] = {};
    size_t n = 0;
    const wchar_t* p = text;
    while (*p == L' ' || *p == L'\t')
        ++p;
    if (*p == L'+')
        ++p;
    while (*p && n + 1 < sizeof(ascii)) {
        if (*p > 0x7F)
            break;
        ascii[n++] = static_cast<char>(*p++);
    }
    if (n == 0)
        return false;
    double v = 0.0;
    const auto res = std::from_chars(ascii, ascii + n, v);
    if (res.ec != std::errc{} || !std::isfinite(v))
        return false;
    out = static_cast<float>(v);
    return true;
}

std::wstring FormatFloatC(float value)
{
    if (!std::isfinite(value))
        value = 0.0f;
    char buf[64] = {};
    const auto res = std::to_chars(buf, buf + sizeof(buf) - 1, value);
    if (res.ec != std::errc{})
        return L"0";
    *res.ptr = '\0';
    return ToWide(buf);
}

} // namespace

void Load()
{
    wchar_t exePath[kMaxPath] = {};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, kMaxPath);
    if (exeLen == 0 || exeLen >= kMaxPath)
        exePath[kMaxPath - 1] = L'\0';
    wcscpy_s(g_iniPathW, exePath);
    wchar_t* slash = wcsrchr(g_iniPathW, L'\\');
    if (slash)
        slash[1] = L'\0';
    wcscat_s(g_iniPathW, L"CameraFilters.ini");

    // Some editors save the INI as UTF-8 with a BOM. Windows profile APIs do
    // not recognise the first section then, which looks like "all settings
    // reset". Convert it to UTF-16LE with a BOM (the format the profile APIs
    // write) so non-ASCII paths survive later saves too.
    {
        HANDLE in = CreateFileW(g_iniPathW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (in != INVALID_HANDLE_VALUE) {
            BYTE bom[3] = {};
            DWORD got = 0;
            const BOOL ok = ReadFile(in, bom, 3, &got, nullptr);
            if (ok && got == 3 && bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF) {
                LARGE_INTEGER zero = {};
                SetFilePointerEx(in, zero, nullptr, FILE_BEGIN);
                std::vector<char> data;
                char chunk[4096];
                DWORD n = 0;
                while (ReadFile(in, chunk, sizeof(chunk), &n, nullptr) && n > 0)
                    data.insert(data.end(), chunk, chunk + n);
                CloseHandle(in);
                if (data.size() >= 3) {
                    const char* utf8 = data.data() + 3;
                    const int utf8Len = static_cast<int>(data.size() - 3);
                    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, utf8Len, nullptr, 0);
                    std::wstring wide;
                    if (wlen > 0) {
                        wide.resize(static_cast<size_t>(wlen));
                        MultiByteToWideChar(CP_UTF8, 0, utf8, utf8Len, wide.data(), wlen);
                    }
                    HANDLE out = CreateFileW(g_iniPathW, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                             FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (out != INVALID_HANDLE_VALUE) {
                        if (!wide.empty()) {
                            const unsigned char utf16Bom[2] = { 0xFF, 0xFE };
                            WriteFile(out, utf16Bom, sizeof(utf16Bom), &n, nullptr);
                            WriteFile(out, wide.data(), static_cast<DWORD>(wide.size() * sizeof(wchar_t)), &n,
                                      nullptr);
                        } else {
                            WriteFile(out, utf8, static_cast<DWORD>(utf8Len), &n, nullptr);
                        }
                        CloseHandle(out);
                    }
                }
            } else {
                CloseHandle(in);
            }
        }
    }

    // Game executable name for the [Games] per-game overrides.
    const wchar_t* exeName = wcsrchr(exePath, L'\\');
    exeName = exeName ? exeName + 1 : exePath;
    std::string game = ToUtf8(exeName);
    for (char& c : game) {
        if (c == '[' || c == ']' || c == '=' || c == '\r' || c == '\n')
            c = '_';
    }
    strncpy_s(g_gameName, game.c_str(), sizeof(g_gameName) - 1);

    // Keep a copy of the config as it was at startup. WritePrivateProfileString
    // is not atomic, so a crash during a save can otherwise leave a truncated
    // INI with no way back.
    wchar_t backup[kMaxPath + 8] = {};
    wcscpy_s(backup, g_iniPathW);
    wcscat_s(backup, L".bak");
    CopyFileW(g_iniPathW, backup, FALSE);

    // If the INI does not exist yet, create it with a UTF-16LE BOM so
    // WritePrivateProfileStringW preserves non-ASCII paths (e.g. CJK LUT paths)
    // instead of falling back to the legacy ANSI code page.
    HANDLE hNew = CreateFileW(g_iniPathW, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hNew != INVALID_HANDLE_VALUE) {
        const unsigned char bom[2] = { 0xFF, 0xFE };
        DWORD written = 0;
        WriteFile(hNew, bom, sizeof(bom), &written, nullptr);
        CloseHandle(hNew);
    }

    std::string utf8 = ToUtf8(g_iniPathW);
    strncpy_s(g_iniPathUtf8, utf8.c_str(), sizeof(g_iniPathUtf8) - 1);
}

void Save()
{
    if (g_iniPathW[0])
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_iniPathW); // flush
}

void Shutdown()
{
    Save();
}

const char* IniPath()
{
    return g_iniPathUtf8;
}

float GetFloat(const char* key, float defaultValue)
{
    std::wstring k = ToWide(key);
    wchar_t buf[64] = {};
    if (!GetPrivateProfileStringW(kSection, k.c_str(), L"", buf, 64, g_iniPathW) || !buf[0])
        return defaultValue;
    float parsed = defaultValue;
    return ParseFloatC(buf, parsed) ? parsed : defaultValue;
}

int GetInt(const char* key, int defaultValue)
{
    std::wstring k = ToWide(key);
    wchar_t buf[64] = {};
    if (!GetPrivateProfileStringW(kSection, k.c_str(), L"", buf, 64, g_iniPathW) || !buf[0])
        return defaultValue;
    wchar_t* end = nullptr;
    long v = wcstol(buf, &end, 10);
    return end != buf ? static_cast<int>(v) : defaultValue;
}

bool GetBool(const char* key, bool defaultValue)
{
    return GetInt(key, defaultValue ? 1 : 0) != 0;
}

void GetString(const char* key, char* out, size_t outSize, const char* defaultValue)
{
    std::wstring k = ToWide(key);
    std::wstring def = ToWide(defaultValue);
    std::vector<wchar_t> buf(1024);
    GetPrivateProfileStringW(kSection, k.c_str(), def.c_str(), buf.data(), static_cast<DWORD>(buf.size()),
                             g_iniPathW);
    std::string utf8 = ToUtf8(buf.data());
    strncpy_s(out, outSize, utf8.c_str(), _TRUNCATE);
}

void SetFloat(const char* key, float value)
{
    std::wstring k = ToWide(key);
    std::wstring v = FormatFloatC(value);
    WritePrivateProfileStringW(kSection, k.c_str(), v.c_str(), g_iniPathW);

    // HDR white/peak follow the game, so the same ASI can be shared between
    // titles without one game's HDR tuning leaking into another.
    if (std::strcmp(key, "HdrPaperWhite") == 0 || std::strcmp(key, "HdrPeakNits") == 0)
        SetGameFloat(key, value);
}

void SetInt(const char* key, int value)
{
    std::wstring k = ToWide(key);
    wchar_t v[64] = {};
    swprintf_s(v, L"%d", value);
    WritePrivateProfileStringW(kSection, k.c_str(), v, g_iniPathW);
}

void SetBool(const char* key, bool value)
{
    SetInt(key, value ? 1 : 0);
}

void SetString(const char* key, const char* value)
{
    std::wstring k = ToWide(key);
    std::wstring v = ToWide(value);
    WritePrivateProfileStringW(kSection, k.c_str(), v.c_str(), g_iniPathW);
}

float GetGameFloat(const char* key, float defaultValue)
{
    if (!g_gameName[0] || !g_iniPathW[0])
        return defaultValue;
    std::wstring k = ToWide(g_gameName);
    k += L'.';
    k += ToWide(key);

    wchar_t buf[64] = {};
    if (!GetPrivateProfileStringW(kGamesSection, k.c_str(), L"", buf, 64, g_iniPathW) || !buf[0])
        return defaultValue;
    float parsed = defaultValue;
    return ParseFloatC(buf, parsed) ? parsed : defaultValue;
}

void SetGameFloat(const char* key, float value)
{
    if (!g_gameName[0] || !g_iniPathW[0])
        return;
    std::wstring k = ToWide(g_gameName);
    k += L'.';
    k += ToWide(key);
    std::wstring v = FormatFloatC(value);
    WritePrivateProfileStringW(kGamesSection, k.c_str(), v.c_str(), g_iniPathW);
}

void GetGameString(const char* key, char* out, size_t outSize, const char* defaultValue)
{
    if (!out || outSize == 0)
        return;
    out[0] = '\0';
    if (!g_gameName[0] || !g_iniPathW[0]) {
        if (defaultValue)
            strncpy_s(out, outSize, defaultValue, _TRUNCATE);
        return;
    }
    std::wstring k = ToWide(g_gameName);
    k += L'.';
    k += ToWide(key);
    std::wstring def = ToWide(defaultValue ? defaultValue : "");
    std::vector<wchar_t> buf(1024);
    GetPrivateProfileStringW(kGamesSection, k.c_str(), def.c_str(), buf.data(),
                             static_cast<DWORD>(buf.size()), g_iniPathW);
    std::string utf8 = ToUtf8(buf.data());
    strncpy_s(out, outSize, utf8.c_str(), _TRUNCATE);
}

void SetGameString(const char* key, const char* value)
{
    if (!g_gameName[0] || !g_iniPathW[0])
        return;
    std::wstring k = ToWide(g_gameName);
    k += L'.';
    k += ToWide(key);
    std::wstring v = ToWide(value ? value : "");
    WritePrivateProfileStringW(kGamesSection, k.c_str(), v.c_str(), g_iniPathW);
}

const char* GameName()
{
    return g_gameName;
}

} // namespace settings
} // namespace cfx
