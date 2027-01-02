#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "json_lite.h"
#include "profile.h"

namespace fs = std::filesystem;

namespace cfx {
namespace profile {
namespace {

std::string Lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring WidenUtf8(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

fs::path PathFromUtf8(const std::string& s)
{
    return fs::path(WidenUtf8(s));
}

bool ReadTextFile(const fs::path& p, std::string* out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

bool WriteTextFile(const fs::path& p, const std::string& text)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(f);
}

std::string BaseNameFs(const fs::path& p)
{
    return WideToUtf8(p.filename().wstring());
}

bool GlobMatchCI(const std::string& pattern, const std::string& text)
{
    const std::string p = Lower(pattern);
    const std::string t = Lower(text);
    // Simple '*' and '?' glob.
    size_t pi = 0, ti = 0, star = std::string::npos, mark = 0;
    while (ti < t.size()) {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti])) {
            ++pi;
            ++ti;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = ti;
        } else if (star != std::string::npos) {
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*')
        ++pi;
    return pi == p.size();
}

std::vector<std::string> StringArray(const json::Value& v)
{
    std::vector<std::string> out;
    if (!v.IsArray())
        return out;
    for (size_t i = 0; i < v.Size(); ++i)
        out.push_back(v.At(i).AsString());
    return out;
}

json::Value StringArrayJson(const std::vector<std::string>& v)
{
    json::Value a = json::Value::Array();
    for (const auto& s : v)
        a.Push(s);
    return a;
}

std::string NormalizeId(const std::string& raw)
{
    std::string out;
    for (char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '_' || c == '-')
            out.push_back(static_cast<char>(std::tolower(u)));
        else if (c == ' ')
            out.push_back('_');
    }
    return out;
}

} // namespace

std::string BaseName(const std::string& path)
{
    std::string p = path;
    const size_t slash = p.find_last_of("\\/");
    if (slash != std::string::npos)
        p = p.substr(slash + 1);
    return p;
}

bool LoadProfileDir(const std::string& dirUtf8, Profile* out, std::string* err)
{
    if (!out)
        return false;
    Profile p;
    const fs::path dir = PathFromUtf8(dirUtf8);
    std::string text;
    if (!ReadTextFile(dir / "profile.json", &text)) {
        if (err)
            *err = "cannot read " + (dir / "profile.json").u8string();
        return false;
    }
    if (!ProfileFromJsonText(text, &p, err))
        return false;
    p.dir = dirUtf8;
    // Validate referenced replacement shader files (relative to the package).
    for (auto& rule : p.shaders) {
        if (!rule.enabled || rule.status == "disabled")
            continue;
        if (rule.replacementFile.empty()) {
            rule.status = "needs-conversion";
            rule.enabled = false;
            continue;
        }
        const fs::path file = PathFromUtf8(rule.replacementFile);
        const fs::path full = file.is_absolute() ? file : (dir / file);
        std::error_code ec;
        if (!fs::exists(full, ec) || !fs::is_regular_file(full, ec)) {
            rule.enabled = false;
            if (rule.status == "converted")
                rule.status = "needs-conversion";
        }
    }
    p.shaderReplacements = p.shaderReplacements || HasUsableShader(p);
    *out = std::move(p);
    return true;
}

bool ProfileFromJsonText(const std::string& text, Profile* out, std::string* err)
{
    if (!out)
        return false;
    json::Value root;
    std::string perr;
    if (!json::Value::Parse(text, &root, &perr)) {
        if (err)
            *err = "profile.json parse error: " + perr;
        return false;
    }
    if (!root.IsObject()) {
        if (err)
            *err = "profile.json root must be an object";
        return false;
    }
    Profile p;
    p.id = NormalizeId(root.GetString("id"));
    p.title = root.GetString("title", p.id);
    p.version = root.GetString("version", "1.0.0");
    p.status = root.GetString("status", "experimental");
    p.verified = root.GetBool("verified", false);
    p.tier = root.GetString("tier", "B");
    p.api = Lower(root.GetString("api", "any"));
    p.exeNames = StringArray(root.Get("exe_names"));
    p.modules = StringArray(root.Get("modules"));
    p.pathHints = StringArray(root.Get("path_hints"));
    p.requireUePaks = root.GetBool("require_ue_paks",false);
    p.steamAppId = root.GetString("steam_appid");
    p.engine = root.GetString("engine");
    p.notes = root.GetString("notes");

    const json::Value& upstream = root.Get("upstream");
    if (upstream.IsObject()) {
        p.upstreamRepo = upstream.GetString("repo", p.upstreamRepo);
        p.upstreamCommit = upstream.GetString("commit");
        p.upstreamPath = upstream.GetString("path");
        const auto& authors = upstream.Get("authors");
        if (authors.IsArray() && authors.Size() > 0)
            p.upstreamAuthor = authors.At(0).AsString();
        p.license = upstream.GetString("license", "MIT");
    }

    const json::Value& cap = root.Get("capabilities");
    if (cap.IsObject()) {
        p.gameHdr = cap.GetBool("game_hdr", true);
        p.handlesToneMap = cap.GetBool("handles_tonemap", true);
        p.uiBrightness = cap.GetBool("ui_brightness", false);
        p.cutsceneBrightness = cap.GetBool("cutscene_brightness", false);
        p.nativeLut = cap.GetBool("native_lut", false);
        p.highlightRecovery = cap.GetBool("highlight_recovery", true);
        p.shaderReplacements = cap.GetBool("shader_replacements", false);
        p.textureUpgrades = cap.GetBool("texture_upgrades", false);
        if(cap.Has("dx12_guard_hashes")){
            p.dx12GuardHashes=StringArray(cap.Get("dx12_guard_hashes"));
            if(p.dx12GuardHashes.empty())p.dx12GuardHashes.emplace_back("");
        }
        p.dx11Variants=StringArray(cap.Get("dx11_variant_hashes"));
        p.dx11Instanced=cap.GetBool("dx11_instanced",false);
        p.hdrOutputPreset=cap.GetBool("hdr_output_preset",false);
        p.frameSamples=cap.GetInt("frame_samples",0);
        p.dx11VideoHash=cap.GetString("dx11_video_hash","");
        p.dx11TitleHash=cap.GetString("dx11_title_hash","");
        p.dx11CameraHash=cap.GetString("dx11_camera_hash","");
        p.dx11ComputeHash=cap.GetString("dx11_compute_hash","");
        p.dx11Events=cap.GetBool("dx11_events",false);
        p.dx11Encoding=cap.GetBool("dx11_encoding",false);
        p.dx11Auto = cap.GetBool("dx11_auto",false);
        p.sameFormatProxy = cap.GetBool("same_format_proxy",false);
        p.roundedPeak = cap.GetBool("rounded_peak",false);
        p.referenceWhite = cap.GetBool("reference_white_203",false);
        p.displayPeakDefault = cap.GetBool("display_peak_default",false);
        p.presentRandom = cap.GetBool("present_random",false);
        p.swapchainUpgrade = cap.GetBool("swapchain_upgrade", false);
        p.nativeLutClone = cap.GetBool("native_lut_clone",false);
        p.replayGrid = cap.GetBool("replay_grid",false);
        p.replayOptIn = cap.GetBool("replay_opt_in",false);
        p.replaySize = cap.GetInt("replay_size",32);
        p.probePipelineLibrary = cap.GetBool("probe_pipeline_library",false);
        p.replayHash = cap.GetString("replay_crc32");
        p.uiGraphicHash = cap.GetString("ui_graphic_crc32");
        p.uiTextHash = cap.GetString("ui_text_crc32");
        p.replayLut = cap.GetBool("gpu_lut_replay",false);
        p.ueExtended = cap.GetBool("ue_extended", false);
        p.ueVersion = cap.GetString("ue_version");
        p.requiresPqOutput = cap.GetBool("requires_pq_output", false);
        p.forcePipelineCloning = cap.GetBool("force_pipeline_cloning", false);
        p.useResourceCloning = cap.GetBool("use_resource_cloning", false);
        p.requiresReShadeCallbacks = cap.GetBool("requires_reshade_callbacks", false);
    }
    const json::Value& params = root.Get("params");
    if (params.IsObject()) {
        p.paramsRegister = params.GetInt("register", p.paramsRegister);
        p.paramsSpace = params.GetInt("space", p.paramsSpace);
    }

    const json::Value& settings = root.Get("settings");
    if (settings.IsArray()) {
        for (size_t i = 0; i < settings.Size(); ++i) {
            const json::Value& s = settings.At(i);
            if (!s.IsObject())
                continue;
            SettingDef d;
            d.key = s.GetString("key");
            if (d.key.empty())
                continue;
            d.label = s.GetString("label", d.key);
            d.section = s.GetString("section", "Game HDR");
            d.tooltip = s.GetString("tooltip");
            d.type = Lower(s.GetString("type", "float"));
            d.defaultValue = s.GetNumber("default", 0.0);
            d.minValue = s.GetNumber("min", 0.0);
            d.maxValue = s.GetNumber("max", 100.0);
            d.step = s.GetNumber("step", 1.0);
            d.parseScale = s.GetNumber("parse_scale", 1.0);
            d.paramSlot = s.GetInt("param_slot", -1);
            d.labels = StringArray(s.Get("labels"));
            d.upstreamKey = s.GetString("upstream_key", d.key);
            if (d.maxValue <= d.minValue)
                d.maxValue = d.minValue + 100.0;
            p.settings.push_back(std::move(d));
        }
    }
    const json::Value& defaults = root.Get("defaults");
    if (defaults.IsObject()) {
        for (const auto& kv : defaults.Members()) {
            if (kv.second.IsNumber())
                p.defaultOverrides[kv.first] = kv.second.AsNumber();
        }
    }

    const json::Value& shaders = root.Get("shaders");
    if (shaders.IsArray()) {
        for (size_t i = 0; i < shaders.Size(); ++i) {
            const json::Value& s = shaders.At(i);
            if (!s.IsObject())
                continue;
            ShaderRule r;
            r.id = s.GetString("id");
            r.ueVersion = s.GetString("ue_version");
            r.stage = Lower(s.GetString("stage", "ps"));
            r.hash = Lower(s.GetString("hash"));
            r.replacementFile = s.GetString("file");
            r.replacementEntry = s.GetString("entry", "main");
            r.upstreamFile = s.GetString("upstream_file");
            r.upstreamHash = s.GetString("upstream_hash");
            r.dx11Pair=s.GetBool("dx11_pair",false);
            r.chainStep=s.GetInt("dx11_chain_step",0);
            r.sourceSlot=s.GetInt("source_slot",-1);
            r.secondTargetFormat=s.GetString("second_target_format","");
            r.targetFormat=s.GetString("target_format","");
            r.paramsRegister = s.GetInt("params_register", p.paramsRegister);
            r.paramsSpace = s.GetInt("params_space", p.paramsSpace);
            r.enabled = s.GetBool("enabled", true) &&
                        (r.ueVersion.empty() || (p.UsesUeLut() && uehdr::MatchesVersion(p.ueVersion,r.ueVersion)));
            r.status = s.GetString("status", "converted");
            if (r.id.empty())
                r.id = r.upstreamFile.empty() ? ("shader_" + std::to_string(i)) : r.upstreamFile;
            if (r.stage != "ps" && r.stage != "vs" && r.stage != "cs")
                r.stage = "ps";
            p.shaders.push_back(std::move(r));
        }
    }

    const json::Value& rules = root.Get("resource_rules");
    if (rules.IsArray()) {
        for (size_t i = 0; i < rules.Size(); ++i) {
            const json::Value& r = rules.At(i);
            if (!r.IsObject())
                continue;
            ResourceUpgradeRule ur;
            ur.oldFormat = r.GetString("old_format");
            ur.newFormat = r.GetString("new_format");
            if (ur.oldFormat.empty() || ur.newFormat.empty())
                continue;
            ur.width = static_cast<unsigned>(std::max(0, r.GetInt("width", 0)));
            ur.depth = static_cast<unsigned>(std::max(0, r.GetInt("depth", 0)));
            ur.height = static_cast<unsigned>(std::max(0, r.GetInt("height", 0)));
            const std::string usage = Lower(r.GetString("usage", "any"));
            ur.anyUsage = r.GetBool("any_usage", usage == "any" || usage.empty());
            ur.matchRenderTarget = r.GetBool("render_target", false) || usage == "render_target";
            ur.matchShaderResource = r.GetBool("shader_resource", false) || usage == "shader_resource";
            ur.matchUnorderedAccess = r.GetBool("unordered_access", false) || usage == "unordered_access";
            ur.sizeMode=r.GetString("size_mode","fixed");
            ur.scalePercent=r.GetInt("scale_percent",100);
            ur.creationIndex=r.GetInt("creation_index",-1);
            ur.exclude=r.GetBool("exclude",false);
            ur.unresolved=r.GetBool("unresolved",false);
            ur.clone2d = r.GetBool("clone_2d",false);
            ur.ignoreSize = r.GetBool("ignore_size", false);
            if (ur.width == 0 && ur.height == 0)
                ur.ignoreSize = true;
            {
                const std::string dim = Lower(r.GetString("dimension", ""));
                if (dim == "3d")
                    ur.dimension = 3;
                else if (dim == "2d")
                    ur.dimension = 2;
                else if (r.Get("dimension").IsNumber()) {
                    const int d = r.GetInt("dimension", 0);
                    ur.dimension = d == 3 ? 3 : (d == 2 ? 2 : 0);
                }
            }
            p.resourceRules.push_back(std::move(ur));
        }
    }

    if (p.id.empty()) {
        if (err)
            *err = "profile.json has no id";
        return false;
    }
    if (p.exeNames.empty() && p.modules.empty()) {
        if (err)
            *err = "profile " + p.id + " has no exe_names or modules (cannot detect the game)";
        return false;
    }
    *out = std::move(p);
    return true;
}

std::string ProfileToJson(const Profile& p)
{
    json::Value root = json::Value::Object();
    root.Set("schema", 1);
    root.Set("id", p.id);
    root.Set("title", p.title);
    root.Set("version", p.version);
    root.Set("status", p.status);
    root.Set("verified", p.verified);
    root.Set("tier", p.tier);
    root.Set("api", p.api);
    root.Set("engine", p.engine);
    root.Set("exe_names", StringArrayJson(p.exeNames));
    root.Set("modules", StringArrayJson(p.modules));
    if (!p.pathHints.empty()) root.Set("path_hints",StringArrayJson(p.pathHints));
    if (p.requireUePaks) root.Set("require_ue_paks",true);
    if (!p.steamAppId.empty())
        root.Set("steam_appid", p.steamAppId);
    {
        json::Value up = json::Value::Object();
        up.Set("repo", p.upstreamRepo);
        up.Set("commit", p.upstreamCommit);
        up.Set("path", p.upstreamPath);
        json::Value authors = json::Value::Array();
        if (!p.upstreamAuthor.empty())
            authors.Push(p.upstreamAuthor);
        up.Set("authors", authors);
        up.Set("license", p.license);
        root.Set("upstream", up);
    }
    {
        json::Value cap = json::Value::Object();
        cap.Set("game_hdr", p.gameHdr);
        cap.Set("handles_tonemap", p.handlesToneMap);
        cap.Set("ui_brightness", p.uiBrightness);
        cap.Set("cutscene_brightness", p.cutsceneBrightness);
        cap.Set("native_lut", p.nativeLut);
        cap.Set("highlight_recovery", p.highlightRecovery);
        cap.Set("shader_replacements", p.shaderReplacements || HasUsableShader(p));
        cap.Set("texture_upgrades", p.textureUpgrades || !p.resourceRules.empty());
        if(!p.dx12GuardHashes.empty()) cap.Set("dx12_guard_hashes",StringArrayJson(p.dx12GuardHashes));
        if(!p.dx11Variants.empty()) cap.Set("dx11_variant_hashes",StringArrayJson(p.dx11Variants));
        if(p.dx11Instanced) cap.Set("dx11_instanced",true);
        if(p.hdrOutputPreset) cap.Set("hdr_output_preset",true);
        if(p.frameSamples) cap.Set("frame_samples",p.frameSamples);
        if(!p.dx11VideoHash.empty()) cap.Set("dx11_video_hash",p.dx11VideoHash);
        cap.Set("dx11_title_hash",p.dx11TitleHash);
        cap.Set("dx11_camera_hash",p.dx11CameraHash);
        cap.Set("dx11_compute_hash",p.dx11ComputeHash);
        cap.Set("dx11_events",p.dx11Events);
        cap.Set("dx11_encoding",p.dx11Encoding);
        cap.Set("dx11_auto",p.dx11Auto);
        cap.Set("same_format_proxy",p.sameFormatProxy);
        cap.Set("rounded_peak",p.roundedPeak);
        cap.Set("reference_white_203",p.referenceWhite);
        cap.Set("display_peak_default",p.displayPeakDefault);
        cap.Set("present_random",p.presentRandom);
        cap.Set("swapchain_upgrade", p.swapchainUpgrade);
        if(p.replaySize!=32) cap.Set("replay_size",p.replaySize);
        if(!p.replayHash.empty()) cap.Set("replay_crc32",p.replayHash);
        if(!p.uiGraphicHash.empty()) cap.Set("ui_graphic_crc32",p.uiGraphicHash);
        if(!p.uiTextHash.empty()) cap.Set("ui_text_crc32",p.uiTextHash);
        cap.Set("native_lut_clone",p.nativeLutClone);
        cap.Set("replay_grid",p.replayGrid);
        cap.Set("replay_opt_in",p.replayOptIn);
        cap.Set("probe_pipeline_library",p.probePipelineLibrary);
        cap.Set("gpu_lut_replay", p.replayLut);
        cap.Set("ue_extended", p.ueExtended);
        cap.Set("ue_version", p.ueVersion);
        cap.Set("requires_pq_output", p.requiresPqOutput);
        cap.Set("force_pipeline_cloning", p.forcePipelineCloning);
        cap.Set("use_resource_cloning", p.useResourceCloning);
        cap.Set("requires_reshade_callbacks", p.requiresReShadeCallbacks);
        root.Set("capabilities", cap);
    }
    {
        json::Value params = json::Value::Object();
        params.Set("register", p.paramsRegister);
        params.Set("space", p.paramsSpace);
        root.Set("params", params);
    }
    {
        json::Value settings = json::Value::Array();
        for (const auto& d : p.settings) {
            json::Value s = json::Value::Object();
            s.Set("key", d.key);
            s.Set("label", d.label);
            s.Set("section", d.section);
            if (!d.tooltip.empty())
                s.Set("tooltip", d.tooltip);
            s.Set("type", d.type);
            s.Set("default", d.defaultValue);
            s.Set("min", d.minValue);
            s.Set("max", d.maxValue);
            s.Set("step", d.step);
            if (d.paramSlot >= 0) s.Set("param_slot",d.paramSlot);
            if (d.parseScale != 1.0)
                s.Set("parse_scale", d.parseScale);
            if (!d.labels.empty()) {
                json::Value labels = json::Value::Array();
                for (const auto& l : d.labels)
                    labels.Push(l);
                s.Set("labels", labels);
            }
            s.Set("upstream_key", d.upstreamKey.empty() ? d.key : d.upstreamKey);
            settings.Push(std::move(s));
        }
        root.Set("settings", settings);
    }
    {
        json::Value defaults = json::Value::Object();
        for (const auto& kv : p.defaultOverrides)
            defaults.Set(kv.first, kv.second);
        root.Set("defaults", defaults);
    }
    {
        json::Value shaders = json::Value::Array();
        for (const auto& r : p.shaders) {
            json::Value s = json::Value::Object();
            s.Set("id", r.id);
            s.Set("stage", r.stage);
            if (!r.ueVersion.empty()) s.Set("ue_version",r.ueVersion);
            s.Set("hash", r.hash);
            s.Set("file", r.replacementFile);
            s.Set("entry", r.replacementEntry);
            s.Set("upstream_file", r.upstreamFile);
            s.Set("upstream_hash", r.upstreamHash);
            s.Set("dx11_pair",r.dx11Pair);
            if(r.chainStep) s.Set("dx11_chain_step",r.chainStep);
            s.Set("source_slot",r.sourceSlot);
            s.Set("second_target_format",r.secondTargetFormat);
            s.Set("target_format",r.targetFormat);
            s.Set("params_register", r.paramsRegister);
            s.Set("params_space", r.paramsSpace);
            s.Set("enabled", r.enabled);
            s.Set("status", r.status);
            shaders.Push(std::move(s));
        }
        root.Set("shaders", shaders);
    }
    {
        json::Value rules = json::Value::Array();
        for (const auto& r : p.resourceRules) {
            json::Value o = json::Value::Object();
            o.Set("old_format", r.oldFormat);
            o.Set("new_format", r.newFormat);
            o.Set("width", r.width);
            o.Set("height", r.height);
            if (r.depth) o.Set("depth", r.depth);
            if (r.dimension == 3)
                o.Set("dimension", "3d");
            else if (r.dimension == 2)
                o.Set("dimension", "2d");
            if (r.anyUsage) {
                o.Set("usage", "any");
                o.Set("any_usage", true);
            } else if (r.matchRenderTarget) {
                o.Set("usage", "render_target");
            } else if (r.matchShaderResource) {
                o.Set("usage", "shader_resource");
            } else if (r.matchUnorderedAccess) {
                o.Set("usage", "unordered_access");
            }
            o.Set("render_target", r.matchRenderTarget);
            o.Set("shader_resource", r.matchShaderResource);
            o.Set("unordered_access", r.matchUnorderedAccess);
            o.Set("size_mode",r.sizeMode);
            o.Set("scale_percent",r.scalePercent);
            o.Set("creation_index",r.creationIndex);
            o.Set("exclude",r.exclude);
            o.Set("unresolved",r.unresolved);
            o.Set("clone_2d",r.clone2d);
            o.Set("ignore_size", r.ignoreSize);
            rules.Push(std::move(o));
        }
        root.Set("resource_rules", rules);
    }
    if (!p.notes.empty())
        root.Set("notes", p.notes);
    return root.Dump() + "\n";
}

const SettingDef* FindSetting(const Profile& p, const std::string& key)
{
    for (const auto& d : p.settings) {
        if (d.key == key || d.upstreamKey == key)
            return &d;
    }
    return nullptr;
}

std::map<std::string, double> DefaultProfileValues(const Profile& p)
{
    std::map<std::string, double> values;
    for (const auto& d : p.settings)
        values[d.key] = d.defaultValue;
    for (const auto& kv : p.defaultOverrides)
        values[kv.first] = kv.second;
    return values;
}

bool LoadProfileValues(const Profile& p, std::map<std::string, double>& values, std::string* err, bool* savedPeak, bool* savedWhite)
{
    if (savedWhite) *savedWhite = false;
    if (savedPeak) *savedPeak = false;
    values = DefaultProfileValues(p);
    if (p.dir.empty())
        return true;
    std::string text;
    if (!ReadTextFile(PathFromUtf8(p.dir) / "settings.json", &text))
        return true; // no user file yet: defaults
    json::Value root;
    std::string perr;
    if (!json::Value::Parse(text, &root, &perr)) {
        if (err)
            *err = "settings.json parse error: " + perr;
        return false;
    }
    const json::Value& src = root.IsObject() && root.Get("values").IsObject() ? root.Get("values") : root;
    if (src.IsObject()) {
        for (const auto& kv : src.Members()) {
            if (!kv.second.IsNumber())
                continue;
            if (const SettingDef* d = FindSetting(p, kv.first)) {
                if (savedWhite && d->key=="toneMapGameNits") *savedWhite = true;
                if (savedPeak && d->key=="toneMapPeakNits") *savedPeak = true;
                double raw = kv.second.AsNumber();
                // v5.0.0-beta.6: the Silver Palace color-grade sliders moved
                // from the upstream 0..100 (50 = neutral) scale to a direct
                // 0..2 multiplier (1 = neutral). settings.json files written by
                // older builds are converted here, before clamping would
                // otherwise saturate them to the new maximum.
                if (p.UsesUeLut() && d->maxValue <= 2.0 + 1e-6 && raw > 2.0 &&
                    (d->key == "colorGradeContrast" || d->key == "colorGradeSaturation" ||
                     d->key == "colorGradeHighlights" || d->key == "colorGradeShadows"))
                    raw *= 0.02;
                const double v = std::max(d->minValue, std::min(d->maxValue, raw));
                values[d->key] = v;
            } else {
                values[kv.first] = kv.second.AsNumber();
            }
        }
    }
    // Legacy auto only applied at exactly 1000. Preserve custom targets.
    if (p.UsesUeLut() && !root.Get("explicitPeakMode").IsNumber() &&
        src.Get("toneMapPeakNits").IsNumber() && src.Get("toneMapPeakNits").AsNumber()!=1000 &&
        FindSetting(p,"ueAutoPeak"))
        values["ueAutoPeak"]=0;
    return true;
}

bool SaveProfileValues(const Profile& p, const std::map<std::string, double>& values, std::string* err)
{
    if (p.dir.empty()) {
        if (err)
            *err = "profile has no directory";
        return false;
    }
    json::Value root = json::Value::Object();
    root.Set("schema", 1);
    root.Set("profile", p.id);
    if (p.UsesUeLut()) root.Set("explicitPeakMode", 1);
    json::Value vals = json::Value::Object();
    for (const auto& kv : values)
        vals.Set(kv.first, kv.second);
    root.Set("values", vals);
    const fs::path file = PathFromUtf8(p.dir) / "settings.json";
    if (p.packed) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        if (ec) { if (err) *err = ec.message(); return false; }
    }
    if (!WriteTextFile(file, root.Dump() + "\n")) {
        if (err)
            *err = "cannot write settings.json";
        return false;
    }
    return true;
}

double ShaderValue(const Profile& p, const std::map<std::string, double>& values, const std::string& key)
{
    const SettingDef* d = FindSetting(p, key);
    if (!d)
        return 0.0;
    double v = d->defaultValue;
    auto it = values.find(d->key);
    if (it != values.end())
        v = it->second;
    v = std::max(d->minValue, std::min(d->maxValue, v));
    return v * d->parseScale;
}

std::vector<std::string> DefaultSearchRoots()
{
    std::vector<std::string> roots;
    wchar_t buf[MAX_PATH * 4] = {};
    // 1) next to the game executable: <exe dir>\CameraFilters\Profiles
    if (GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)))) {
        fs::path exeDir = fs::path(buf).parent_path();
        roots.push_back((exeDir / L"CameraFilters" / L"Profiles").u8string());
        roots.push_back((exeDir / L"profiles" / L"Profiles").u8string());
        roots.push_back((exeDir / L"Profiles").u8string());
    }
    // 2) next to CameraFilters.asi: <asi dir>\CameraFilters\Profiles
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&DefaultSearchRoots), &self) &&
        self) {
        wchar_t mod[MAX_PATH * 4] = {};
        if (GetModuleFileNameW(self, mod, static_cast<DWORD>(std::size(mod)))) {
            const fs::path asiDir = fs::path(mod).parent_path();
            roots.push_back((asiDir / L"CameraFilters" / L"Profiles").u8string());
        }
    }
    // 3) environment override for portable/QA installs.
    wchar_t env[MAX_PATH * 4] = {};
    if (GetEnvironmentVariableW(L"CFX_PROFILE_ROOT", env, static_cast<DWORD>(std::size(env))) && env[0])
        roots.insert(roots.begin(), fs::path(env).u8string());
    // De-duplicate while keeping order.
    std::vector<std::string> unique;
    for (const auto& r : roots) {
        bool seen = false;
        for (const auto& u : unique) {
            if (Lower(u) == Lower(r)) {
                seen = true;
                break;
            }
        }
        if (!seen)
            unique.push_back(r);
    }
    return unique;
}

#include "game_database.inl"

void DiscoverProfiles(const std::vector<std::string>& roots, std::vector<Profile>& out)
{
    out.clear();
    for (const auto& rootUtf8 : roots) {
        std::error_code ec;
        const fs::path root = PathFromUtf8(rootUtf8);
        if (!fs::is_directory(root, ec))
            continue;
        std::vector<fs::path> dirs;
        for (const auto& entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
            if (ec)
                break;
            if (entry.is_directory(ec))
                dirs.push_back(entry.path());
        }
        std::sort(dirs.begin(), dirs.end());
        for (const auto& d : dirs) {
            std::error_code ec2;
            if (!fs::exists(d / "profile.json", ec2))
                continue;
            Profile p;
            std::string err;
            const std::string dirUtf8 = d.u8string();
            if (!LoadProfileDir(dirUtf8, &p, &err)) {
                p.id = NormalizeId(BaseNameFs(d));
                p.title = p.id;
                p.dir = dirUtf8;
                p.error = err;
                p.status = "error";
                out.push_back(std::move(p));
                continue;
            }
            bool duplicate = false;
            for (const auto& existing : out) {
                if (existing.id == p.id) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                out.push_back(std::move(p));
        }
    }
    for (const auto& dir : roots) {
        auto base = PathFromUtf8(dir).parent_path();
        if (!ReadDatabase(base / "GameHDR.cfpak", out))
            ReadDatabase(base / "GameHDR.previous.cfpak", out);
    }
}

bool MatchesGameName(const Profile& p, const std::string& exeName, const std::vector<std::string>& loadedModules)
{
    // Client-Win64-Shipping.exe is shared by many unrelated UE titles.
    if (p.id == "wutheringwaves") return false; // retired direct-output package
    const std::string exe = BaseName(exeName);
    bool exeOk = p.exeNames.empty();
    for (const auto& pattern : p.exeNames) {
        if (pattern == "*" || GlobMatchCI(pattern, exe)) {
            exeOk = true;
            break;
        }
    }
    if (!exeOk)
        return false;
    // Generic Client binaries need an additional game-specific fingerprint.
    if (p.UsesUeLut() && Lower(exe)=="client-win64-shipping.exe" && p.pathHints.empty() && p.modules.empty()) return false;
    if (!p.pathHints.empty() || p.requireUePaks) {
        wchar_t path[4096]{};
        DWORD len=GetModuleFileNameW(nullptr,path,4096);
        if (!len || len>=4096) return false;
        const auto dir=fs::path(path).parent_path();
        std::error_code ec;
        if (p.requireUePaks && !fs::is_directory(dir.parent_path().parent_path()/"Content"/"Paks",ec)) return false;
        if (!p.pathHints.empty()) {
            const auto full=Lower(dir.u8string());
            bool matched=false;
            for (const auto& hint:p.pathHints)
                if (!hint.empty() && full.find(Lower(hint))!=std::string::npos) { matched=true; break; }
            if (!matched) return false;
        }
    }
    if (p.modules.empty())
        return true;
    for (const auto& need : p.modules) {
        const std::string want = Lower(need);
        for (const auto& mod : loadedModules) {
            if (Lower(mod).find(want) != std::string::npos)
                return true;
        }
    }
    return false;
}

const Profile* DetectGame(const std::vector<Profile>& profiles, const std::string& exeName,
                          const std::vector<std::string>& loadedModules)
{
    const Profile* best = nullptr;
    for (const auto& p : profiles) {
        if (p.error.size() && p.status == "error")
            continue;
        if (!MatchesGameName(p, exeName, loadedModules))
            continue;
        // Prefer verified profiles, then stable, then higher tier.
        if (!best) {
            best = &p;
            continue;
        }
        const int scoreNew = (p.verified ? 8 : 0) + (p.status == "stable" ? 4 : 0);
        const int scoreOld = (best->verified ? 8 : 0) + (best->status == "stable" ? 4 : 0);
        if (scoreNew > scoreOld)
            best = &p;
    }
    return best;
}

bool HasUsableShader(const Profile& p)
{
    for (const auto& r : p.shaders) {
        if (r.enabled && r.status == "converted" && !r.replacementFile.empty())
            return true;
    }
    return false;
}

std::vector<std::string> CurrentProcessModules()
{
    std::vector<std::string> mods;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return mods;
    MODULEENTRY32W me = {};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            mods.push_back(Lower(WideToUtf8(me.szModule)));
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return mods;
}

std::string CurrentExeName()
{
    wchar_t buf[MAX_PATH * 4] = {};
    if (!GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf))))
        return {};
    return BaseNameFs(fs::path(buf));
}

} // namespace profile
} // namespace cfx
