// CameraFilters - global user preset store (UTF-8, simple key=value format).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "preset_store.h"

namespace cfx {
namespace preset_store {
namespace {

std::vector<Entry> g_entries;
std::string g_pathUtf8;
bool g_loaded = false;

std::string ToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

std::filesystem::path StorePath()
{
    wchar_t local[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::filesystem::path dir;
    if (n > 0 && n < MAX_PATH) {
        dir = std::filesystem::path(local) / L"CameraFilters";
    } else {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = std::filesystem::path(exe).parent_path();
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir / L"presets.ini";
}

std::string Trim(std::string s)
{
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string Lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

float Clamp(float v, float lo, float hi)
{
    if (!(v == v))
        return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

Preset ClampPreset(Preset p)
{
    p.exposure = Clamp(p.exposure, -3.0f, 3.0f);
    p.temperature = Clamp(p.temperature, -1.0f, 1.0f);
    p.tint = Clamp(p.tint, -1.0f, 1.0f);
    p.brightness = Clamp(p.brightness, -1.0f, 1.0f);
    p.contrast = Clamp(p.contrast, 0.0f, 2.0f);
    p.saturation = Clamp(p.saturation, 0.0f, 2.0f);
    p.gamma = Clamp(p.gamma, 0.5f, 2.0f);
    p.sharpen = Clamp(p.sharpen, 0.0f, 5.0f);
    p.vignette = Clamp(p.vignette, 0.0f, 1.0f);
    p.grain = Clamp(p.grain, 0.0f, 0.5f);
    p.highlights = Clamp(p.highlights, -1.0f, 1.0f);
    p.shadows = Clamp(p.shadows, -1.0f, 1.0f);
    p.midtoneContrast = Clamp(p.midtoneContrast, 0.5f, 1.5f);
    p.hueShift = Clamp(p.hueShift, -1.0f, 1.0f);
    return p;
}

bool ParseFloat(const std::string& s, float& out)
{
    if (s.empty())
        return false;
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || !std::isfinite(v))
        return false;
    out = v;
    return true;
}

void ApplyKey(Entry& e, const std::string& key, const std::string& value)
{
    auto f = [&](float& dst) {
        float v = dst;
        if (ParseFloat(value, v))
            dst = v;
    };
    if (key == "Name") {
        e.name = Trim(value);
    } else if (key == "Exposure") {
        f(e.values.exposure);
    } else if (key == "Temperature") {
        f(e.values.temperature);
    } else if (key == "Tint") {
        f(e.values.tint);
    } else if (key == "Brightness") {
        f(e.values.brightness);
    } else if (key == "Contrast") {
        f(e.values.contrast);
    } else if (key == "Saturation") {
        f(e.values.saturation);
    } else if (key == "Gamma") {
        f(e.values.gamma);
    } else if (key == "Sharpen") {
        f(e.values.sharpen);
    } else if (key == "Vignette") {
        f(e.values.vignette);
    } else if (key == "Grain") {
        f(e.values.grain);
    } else if (key == "Highlights") {
        f(e.values.highlights);
    } else if (key == "Shadows") {
        f(e.values.shadows);
    } else if (key == "MidtoneContrast") {
        f(e.values.midtoneContrast);
    } else if (key == "HueShift") {
        f(e.values.hueShift);
    }
}

void WriteEntry(std::ofstream& out, const Entry& e)
{
    out << "[Preset]\n";
    out << "Name=" << e.name << "\n";
    out << "Exposure=" << e.values.exposure << "\n";
    out << "Temperature=" << e.values.temperature << "\n";
    out << "Tint=" << e.values.tint << "\n";
    out << "Brightness=" << e.values.brightness << "\n";
    out << "Contrast=" << e.values.contrast << "\n";
    out << "Saturation=" << e.values.saturation << "\n";
    out << "Gamma=" << e.values.gamma << "\n";
    out << "Sharpen=" << e.values.sharpen << "\n";
    out << "Vignette=" << e.values.vignette << "\n";
    out << "Grain=" << e.values.grain << "\n";
    out << "Highlights=" << e.values.highlights << "\n";
    out << "Shadows=" << e.values.shadows << "\n";
    out << "MidtoneContrast=" << e.values.midtoneContrast << "\n";
    out << "HueShift=" << e.values.hueShift << "\n";
}

bool WriteAll()
{
    const auto path = StorePath();
    auto tmp = path;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        out << "; CameraFilters user presets (UTF-8). Safe to edit while the game is closed.\n";
        for (const auto& e : g_entries)
            WriteEntry(out, e);
        if (!out.good()) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace

void LoadAll()
{
    if (g_loaded)
        return;
    g_loaded = true;
    g_entries.clear();

    const auto path = StorePath();
    g_pathUtf8 = ToUtf8(path.wstring());

    std::ifstream in(path, std::ios::binary);
    if (!in)
        return;

    Entry current;
    bool inPreset = false;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            if (inPreset && !current.name.empty()) {
                current.values = ClampPreset(current.values);
                g_entries.push_back(current);
            }
            current = Entry{};
            current.values.name = i18n::Key::PresetPick;
            inPreset = Lower(line) == "[preset]";
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        if (inPreset)
            ApplyKey(current, Trim(line.substr(0, eq)), Trim(line.substr(eq + 1)));
    }
    if (inPreset && !current.name.empty()) {
        current.values = ClampPreset(current.values);
        g_entries.push_back(current);
    }
}

int Count()
{
    LoadAll();
    return static_cast<int>(g_entries.size());
}

const Entry* Get(int index)
{
    LoadAll();
    if (index < 0 || index >= static_cast<int>(g_entries.size()))
        return nullptr;
    return &g_entries[static_cast<size_t>(index)];
}

int Find(const char* name)
{
    LoadAll();
    if (!name || !*name)
        return -1;
    const std::string key = Lower(Trim(name));
    for (int i = 0; i < static_cast<int>(g_entries.size()); ++i) {
        if (Lower(g_entries[static_cast<size_t>(i)].name) == key)
            return i;
    }
    return -1;
}

bool Save(const char* name, const Preset& values)
{
    LoadAll();
    const std::string clean = Trim(name ? name : "");
    if (clean.empty())
        return false;
    Entry e;
    e.name = clean.substr(0, 63);
    e.values = ClampPreset(values);
    e.values.name = i18n::Key::PresetPick;

    const int existing = Find(e.name.c_str());
    if (existing >= 0)
        g_entries[static_cast<size_t>(existing)] = e;
    else
        g_entries.push_back(e);
    return WriteAll();
}

bool Delete(int index)
{
    LoadAll();
    if (index < 0 || index >= static_cast<int>(g_entries.size()))
        return false;
    g_entries.erase(g_entries.begin() + index);
    return WriteAll();
}

const char* PathUtf8()
{
    LoadAll();
    return g_pathUtf8.c_str();
}

} // namespace preset_store
} // namespace cfx
