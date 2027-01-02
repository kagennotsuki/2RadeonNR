using Microsoft.Win32;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Management;
using System.Security.Cryptography.X509Certificates;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

namespace RadeonInstaller
{
    sealed class Game
    {
        public string Id;
        public string Name;
        public string Api;
        public string Executable;
        public string Proxy;
        public bool IsReframework;
        public string Root { get { return Path.GetDirectoryName(Executable); } }
        public bool Supported { get { return !string.IsNullOrWhiteSpace(Executable); } }
        public bool IsPreset { get { return Id == "2077" || Id == "endfield" || Id == "re9" || Id == "bg3_dx11"; } }
        public override string ToString() { return Name + "  ·  " + (IsReframework ? "RE 引擎 / " + Api : Api); }

        public static bool IsPe32(string file)
        {
            try
            {
                string lp = Paths.Long(file);
                if (!File.Exists(lp)) return false;
                using (var fs = File.OpenRead(lp))
                {
                    if (fs.Length < 0x40) return false;
                    var hdr = new byte[0x40];
                    if (fs.Read(hdr, 0, hdr.Length) != hdr.Length) return false;
                    if (hdr[0] != (byte)'M' || hdr[1] != (byte)'Z') return false;
                    int peOff = BitConverter.ToInt32(hdr, 0x3C);
                    if (peOff < 0 || peOff + 6 > fs.Length) return false;
                    fs.Seek(peOff, SeekOrigin.Begin);
                    var pe = new byte[6];
                    if (fs.Read(pe, 0, pe.Length) != pe.Length) return false;
                    if (pe[0] != (byte)'P' || pe[1] != (byte)'E' || pe[2] != 0 || pe[3] != 0) return false;
                    ushort machine = BitConverter.ToUInt16(pe, 4);
                    return machine == 0x014C;
                }
            }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException) { return false; }
        }

        public static Game FromExe(string file)
        {
            if (!File.Exists(Paths.Long(file)) || !Path.GetExtension(file).Equals(".exe", StringComparison.OrdinalIgnoreCase))
                throw new IOException("请选择存在的游戏主程序。");
            return FromRecordedExe(file);
        }

        public static Game FromRecordedExe(string file)
        {
            string exe = Path.GetFullPath(file);
            switch (Path.GetFileName(exe).ToLowerInvariant())
            {
                case "cyberpunk2077.exe":
                    return new Game { Id = "2077", Name = "赛博朋克 2077", Api = "DX12", Executable = exe, Proxy = "dxgi.dll" };
                case "endfield.exe":
                    return new Game { Id = "endfield", Name = "明日方舟：终末地", Api = "Vulkan", Executable = exe, Proxy = "d3d12.dll" };
                case "re9.exe":
                    return new Game { Id = "re9", Name = "生化危机 9：安魂曲", Api = "DX12", Executable = exe, Proxy = "dxgi.dll", IsReframework = true };
                case "bg3_dx11.exe":
                    return new Game { Id = "bg3_dx11", Name = "博德之门 3 (DX11)", Api = "DX11", Executable = exe, Proxy = "dxgi.dll" };
                default:
                    return new Game { Id = "custom", Name = Path.GetFileNameWithoutExtension(exe), Api = "DX12", Executable = exe, Proxy = "dxgi.dll" };
            }
        }
    }

    public sealed class CustomGameEntry
    {
        public string Executable;
        public string Api;
        public bool IsReframework;
        public string Proxy;
    }

    sealed class Hardware
    {
        public int Radeon;
        public int Nvidia;
        public int Adapters;
        public bool Detected;
        public bool HasBothAmdAndNvidia { get { return Detected && Radeon > 0 && Nvidia > 0; } }
        public string Description
        {
            get
            {
                if (!Detected) return "未能读取显卡信息。";
                return Nvidia > 0
                    ? string.Format("检测到 {0} 个显示适配器，其中 {1} 个 AMD、{2} 个 NVIDIA。", Adapters, Radeon, Nvidia)
                    : string.Format("检测到 {0} 个显示适配器，其中 {1} 个 AMD。", Adapters, Radeon);
            }
        }

        public static Hardware Read()
        {
            var result = new Hardware();
            try
            {
                using (var query = new ManagementObjectSearcher("SELECT PNPDeviceID FROM Win32_VideoController"))
                using (var rows = query.Get())
                {
                    var ids = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                    foreach (ManagementObject row in rows)
                    using (row)
                    {
                        string id = row["PNPDeviceID"] as string;
                        if (id != null && id.StartsWith(@"PCI\", StringComparison.OrdinalIgnoreCase) && ids.Add(id))
                        {
                            result.Adapters++;
                            if (id.IndexOf("VEN_1002", StringComparison.OrdinalIgnoreCase) >= 0) result.Radeon++;
                            if (id.IndexOf("VEN_10DE", StringComparison.OrdinalIgnoreCase) >= 0) result.Nvidia++;
                        }
                    }
                    result.Detected = result.Adapters > 0;
                }
            }
            catch (Exception ex) when (ex is ManagementException || ex is UnauthorizedAccessException ||
                                       ex is System.Runtime.InteropServices.COMException) { }
            return result;
        }
    }

    enum AnGpuRole
    {
        Unknown = 0,
        AmdRenderNvidiaOutput = 1,
        NvidiaRenderAmdOutput = 2
    }

    enum AnCompatLevel
    {
        None = 0,
        General = 1,
        Witcher3 = 2
    }

    sealed class AnCompatNotice
    {
        public AnCompatLevel Level;
        public string Title;
        public string Body;
        public string StateLine;
        public bool HasExistingOptiPatcher;
    }

    static class AnCompatAdvisor
    {
        public const string GeneralText =
            "部分游戏启动时可能闪退。遇到此问题可尝试关闭 FakeNVAPI（模拟 NVIDIA 驱动接口），必要时再停用 OptiPatcher（DLSS 伪装增强插件）。调整后部分游戏可能无法在 AMD 主卡上开启 DLSS 超分辨率。";

        public const string Witcher3Text =
            "《巫师三》DX12 在 AMD 渲染、NVIDIA 输出的设备上曾出现启动闪退。实测关闭 FakeNVAPI 并移除 OptiPatcher 后可启动。建议优先关闭 FakeNVAPI，停用插件为可选排查步骤。调整后部分游戏可能无法在 AMD 主卡上开启 DLSS 超分辨率。";

        public static bool IsWitcher3(Game game)
        {
            if (game == null) return false;
            string exe = game.Executable ?? "";
            string file = Path.GetFileName(exe) ?? "";
            string name = game.Name ?? "";
            return string.Equals(file, "witcher3.exe", StringComparison.OrdinalIgnoreCase) ||
                exe.IndexOf("Witcher 3", StringComparison.OrdinalIgnoreCase) >= 0 ||
                exe.IndexOf("Witcher3", StringComparison.OrdinalIgnoreCase) >= 0 ||
                name.IndexOf("巫师三", StringComparison.OrdinalIgnoreCase) >= 0 ||
                name.IndexOf("巫师 3", StringComparison.OrdinalIgnoreCase) >= 0 ||
                name.IndexOf("巫师3", StringComparison.OrdinalIgnoreCase) >= 0 ||
                name.IndexOf("Witcher 3", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        public static AnCompatNotice Evaluate(Hardware hardware, AnGpuRole role, Game game, bool optPatcherChecked)
        {
            var notice = new AnCompatNotice();
            if (hardware == null || !hardware.HasBothAmdAndNvidia || role != AnGpuRole.AmdRenderNvidiaOutput ||
                game == null || !game.Supported)
                return notice;

            bool isW3 = IsWitcher3(game);
            notice.Level = isW3 ? AnCompatLevel.Witcher3 : AnCompatLevel.General;
            notice.Title = isW3 ? "【A+N 重点提示 · 《巫师三》】" : "【A+N 兼容性通用提示】";
            notice.Body = isW3 ? Witcher3Text : GeneralText;

            string fakeState = "未写入（默认开启）";
            try
            {
                string iniPath = Paths.Under(game.Root, "OptiScaler.ini");
                if (File.Exists(iniPath))
                {
                    var ini = new Ini(File.ReadAllText(iniPath));
                    string val = ini.Get("fakenvapi", "UseFakenvapi");
                    if (string.Equals(val, "false", StringComparison.OrdinalIgnoreCase) || val == "0")
                        fakeState = "false（已关闭，升级保留）";
                    else if (string.Equals(val, "true", StringComparison.OrdinalIgnoreCase) || val == "1")
                        fakeState = "true（开启）";
                    else if (!string.IsNullOrWhiteSpace(val))
                        fakeState = val + "（升级保留）";
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }

            string patcherPath = Paths.Under(game.Root, Installer.OptiPatcherTarget);
            bool hasPatcher = File.Exists(patcherPath);
            notice.HasExistingOptiPatcher = hasPatcher;
            string patcherState = hasPatcher
                ? (optPatcherChecked ? "游戏目录已存在（本次继续保留/更新）" : "游戏目录已存在（仅取消勾选不会删除已有插件，如需停用请卸载或手动移除）")
                : (optPatcherChecked ? "游戏目录尚无（本次将安装）" : "游戏目录尚无（本次不安装）");

            notice.StateLine = "当前设置：FakeNVAPI=" + fakeState + " · OptiPatcher=" + patcherState + "。可保留当前设置直接继续安装。";
            return notice;
        }
    }

    static class Library
    {
        static readonly string[] ExeLayouts = {
            @"bin\x64\Cyberpunk2077.exe", "Cyberpunk2077.exe", "Endfield.exe",
            @"EndField Game\Endfield.exe", @"games\EndField Game\Endfield.exe",
            "re9.exe", @"Resident Evil Requiem\re9.exe"
        };

        public static List<Game> Scan(IEnumerable<string> managed)
        {
            var games = new Dictionary<string, Game>(StringComparer.OrdinalIgnoreCase);
            foreach (string exe in managed) Add(games, exe);
            foreach (string root in RegistryLocations()) AddRoot(games, root);
            foreach (string root in SteamLibraries())
            {
                string manifest = Path.Combine(root, "steamapps", "appmanifest_1091500.acf");
                string install = VdfValues(manifest, "installdir").FirstOrDefault() ?? "Cyberpunk 2077";
                AddRoot(games, Path.Combine(root, "steamapps", "common", install));
            }
            string epic = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
                                       @"Epic\EpicGamesLauncher\Data\Manifests");
            foreach (string item in Files(epic, "*.item"))
            {
                try
                {
                    var manifest = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(File.ReadAllText(item));
                    object location;
                    if (manifest != null && manifest.TryGetValue("InstallLocation", out location))
                        AddRoot(games, location as string);
                }
                catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException ||
                                           ex is ArgumentException || ex is InvalidOperationException) { }
            }
            foreach (var drive in DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.Fixed))
            foreach (string layout in new[] { @"Hypergryph Launcher\games", "EndField Game", @"Games\EndField Game",
                @"GOG Games\Cyberpunk 2077", @"Games\Cyberpunk 2077", @"SteamLibrary\steamapps\common\Cyberpunk 2077",
                @"Program Files\Epic Games\Cyberpunk2077", @"Program Files\Hypergryph Launcher\games",
                @"Program Files (x86)\Hypergryph Launcher\games",
                @"RE9 Study\Resident Evil Requiem", @"Games\Resident Evil Requiem",
                @"SteamLibrary\steamapps\common\Resident Evil Requiem" })
                AddRoot(games, Path.Combine(drive.Name, layout));
            return games.Values.OrderBy(g => g.Name, StringComparer.CurrentCulture).ToList();
        }

        static IEnumerable<string> Files(string folder, string pattern)
        {
            try { return Directory.GetFiles(folder, pattern); }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException) { return new string[0]; }
        }

        static IEnumerable<string> VdfValues(string file, string key)
        {
            string data;
            try { data = File.ReadAllText(file); }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException) { yield break; }
            string pattern = "\"" + Regex.Escape(key) + "\"\\s+\"((?:\\\\.|[^\"\\\\])*)\"";
            foreach (Match match in Regex.Matches(data, pattern))
                yield return match.Groups[1].Value.Replace(@"\\", @"\");
        }

        static IEnumerable<string> SteamLibraries()
        {
            var paths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (string keyName in new[] { @"HKEY_CURRENT_USER\Software\Valve\Steam",
                @"HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Valve\Steam" })
            foreach (string property in new[] { "SteamPath", "InstallPath" })
            {
                string path = Registry.GetValue(keyName, property, null) as string;
                if (string.IsNullOrWhiteSpace(path)) continue;
                paths.Add(path);
                foreach (string library in VdfValues(Path.Combine(path, "steamapps", "libraryfolders.vdf"), "path"))
                    paths.Add(library);
            }
            return paths;
        }

        static IEnumerable<string> RegistryLocations()
        {
            foreach (RegistryKey hive in new[] { Registry.CurrentUser, Registry.LocalMachine })
            foreach (string parent in new[] { @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall",
                @"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall" })
            using (var container = hive.OpenSubKey(parent))
            {
                if (container == null) continue;
                foreach (string entry in container.GetSubKeyNames())
                using (var key = container.OpenSubKey(entry))
                {
                    if (key == null) continue;
                    string name = key.GetValue("DisplayName") as string ?? "";
                    if (!Regex.IsMatch(name, "cyberpunk|hypergryph|endfield|终末地|鹰角|requiem|resident evil 9|生化危机", RegexOptions.IgnoreCase)) continue;
                    string location = key.GetValue("InstallLocation") as string;
                    if (!string.IsNullOrWhiteSpace(location)) yield return location.Trim('"');
                    string icon = key.GetValue("DisplayIcon") as string;
                    if (!string.IsNullOrWhiteSpace(icon))
                    {
                        string exe = Regex.Replace(icon.Trim(), @",\s*-?\d+$", "").Trim('"');
                        if (Path.IsPathRooted(exe)) yield return Path.GetDirectoryName(exe);
                    }
                }
            }
        }

        static void AddRoot(Dictionary<string, Game> games, string root)
        {
            if (string.IsNullOrWhiteSpace(root) || !Path.IsPathRooted(root)) return;
            foreach (string layout in ExeLayouts) Add(games, Path.Combine(root, layout));
        }

        static void Add(Dictionary<string, Game> games, string exe)
        {
            if (!File.Exists(Paths.Long(exe))) return;
            Game game = Game.FromExe(exe);
            if (game.Supported) games[game.Executable] = game;
        }
    }

    sealed class Settings
    {
        public const string Small = "CC_SMALL_FP8_OPTIMIZED";
        public const string Silver = "CC_SILVER_AARDWOLD_OPTIMIZED";
        public const string IniName = "dlssnr-amd.ini";
        public const string StartName = "xess_proxy.nrstart.txt";
        public static readonly string[] Models = { Small, Silver, "CC_SMALL_FP8", "CC_SILVER_AARDWOLD" };

        public bool Enabled;
        public string Model = Small;
        public int Level = 3;
        public bool Optimized { get { return Model == Small || Model == Silver; } }

        public static Settings Read(Game game)
        {
            var result = new Settings();
            string config = Paths.Long(Paths.Under(game.Root, IniName));
            string start = Paths.Long(Paths.Under(game.Root, StartName));
            if (File.Exists(start)) result.Enabled = File.ReadAllText(start).Trim() == "1";
            if (!File.Exists(config)) return result;
            var ini = new Ini(File.ReadAllText(config));
            string model = ini.Get("Network", "Model");
            if (string.Equals(model, "CC_SMALL_FP8_EXPERIMENTAL", StringComparison.OrdinalIgnoreCase)) model = Small;
            result.Model = Models.FirstOrDefault(m => string.Equals(m, model, StringComparison.OrdinalIgnoreCase)) ?? Small;
            string value = ini.Get(result.Model, "Layers");
            if (value == null && result.Model == Silver) value = ini.Get("Network", "OptimizedLayers");
            int level;
            if (!int.TryParse(value, out level))
            {
                level = Array.FindIndex(new[] { "quality", "balanced", "performance", "ultra performance", "experimental ultra performance" },
                    v => string.Equals(v, value, StringComparison.OrdinalIgnoreCase));
            }
            if (level >= 0 && level <= 4) result.Level = result.Model == Small && level == 1 ? 0 : level;
            return result;
        }

        public static bool IsSmallModel(string m) { return string.Equals(m, Small, StringComparison.OrdinalIgnoreCase) || string.Equals(m, "CC_SMALL_FP8", StringComparison.OrdinalIgnoreCase); }
        public static bool IsSilverModel(string m) { return string.Equals(m, Silver, StringComparison.OrdinalIgnoreCase) || string.Equals(m, "CC_SILVER_AARDWOLD", StringComparison.OrdinalIgnoreCase); }

        public string MissingWeights(Game game, string weightSource = null, params string[] extraDirs)
        {
            return string.Join("、", AnalyzeWeights(game, weightSource, extraDirs).MissingItems);
        }

        public WeightReport AnalyzeWeights(Game game, string weightSource, params string[] extraDirs)
        {
            var report = new WeightReport();
            report.SourceDll = ResolveSourceDll(weightSource, out report.SourceError);
            if (report.SourceDll != null)
            {
                var info = FileVersionInfo.GetVersionInfo(report.SourceDll);
                if (info.FileMajorPart == 310 && info.FileMinorPart == 8)
                {
                    report.DllVersion = string.Format("310.8.{0}", info.FileBuildPart);
                    report.DllSupportsSilver = true;
                    report.DllSupportsSmall = false;
                }
                else if (info.FileMajorPart == 310 && info.FileMinorPart >= 9)
                {
                    report.DllVersion = string.Format("310.{0}.{1}", info.FileMinorPart, info.FileBuildPart);
                    report.DllSupportsSilver = true;
                    report.DllSupportsSmall = true;
                }
                else
                {
                    report.SourceError = string.Format("不支持的 nvngx_dlssnr.dll 版本（检测到 {0}.{1}.{2}，仅支持 310.8.0 与 310.9.16）。",
                        info.FileMajorPart, info.FileMinorPart, info.FileBuildPart);
                }
            }

            bool smallBlockedByDll = report.SourceDll != null && string.IsNullOrEmpty(report.SourceError) && !report.DllSupportsSmall;
            report.SmallRestrictedBy3108 = smallBlockedByDll && IsSmallModel(Model) &&
                RequiredWeights().Any(r => ResolveWeightSource(game, weightSource, r) == null);

            var targetWeights = new List<string>(report.DllSupportsSmall ? AllWeightFiles() : RequiredWeights());
            var seen = new HashSet<string>(targetWeights, StringComparer.OrdinalIgnoreCase);

            foreach (string rel in targetWeights)
            {
                string existingBin = ResolveWeightSource(game, weightSource, rel, extraDirs);
                if (existingBin != null)
                {
                    if (!Paths.Same(existingBin, Paths.Under(Path.Combine(game.Root, "dlssnr-amd"), rel)))
                    {
                        report.DirectImports[rel] = existingBin;
                        if (extraDirs != null && extraDirs.Any(d => !string.IsNullOrEmpty(d) &&
                            existingBin.StartsWith(d.TrimEnd('\\', '/') + @"\", StringComparison.OrdinalIgnoreCase)))
                            report.UsedPackageCache = true;
                    }
                    continue;
                }
                if (CanGenerateFromSource(game, weightSource, rel, report, extraDirs))
                {
                    report.GeneratedItems.Add(rel);
                    continue;
                }
                report.MissingItems.Add(rel);
            }

            if (report.MissingItems.Count == 0 && !report.SmallRestrictedBy3108)
            {
                foreach (string bonusRel in AllWeightFiles())
                {
                    if (!seen.Add(bonusRel)) continue;
                    string bonusBin = ResolveWeightSource(game, weightSource, bonusRel, extraDirs);
                    if (bonusBin != null && !Paths.Same(bonusBin, Paths.Under(Path.Combine(game.Root, "dlssnr-amd"), bonusRel)))
                    {
                        report.DirectImports[bonusRel] = bonusBin;
                        if (extraDirs != null && extraDirs.Any(d => !string.IsNullOrEmpty(d) &&
                            bonusBin.StartsWith(d.TrimEnd('\\', '/') + @"\", StringComparison.OrdinalIgnoreCase)))
                            report.UsedPackageCache = true;
                    }
                }
            }
            return report;
        }

        public static IReadOnlyList<string> AllWeightFiles()
        {
            return new[]
            {
                "CC_SILVER_AARDWOLD.bin",
                Silver + ".bin",
                Silver + "_RDNA4.bin",
                Silver + "_INT4.bin",
                "CC_SMALL_FP8.bin",
                Small + ".bin",
                Small + "_RDNA4.bin",
                Small + "_INT4.bin",
                Small + "_INT4_SINK.bin"
            };
        }

        static bool CanGenerateFromSource(Game game, string weightSource, string rel, WeightReport report, string[] extraDirs)
        {
            bool isSilverRdna4 = rel.Equals("CC_SILVER_AARDWOLD_OPTIMIZED_RDNA4.bin", StringComparison.OrdinalIgnoreCase);
            bool isSmallRdna4 = rel.Equals("CC_SMALL_FP8_OPTIMIZED_RDNA4.bin", StringComparison.OrdinalIgnoreCase);
            bool isSilverWeight = rel.Equals("CC_SILVER_AARDWOLD.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SILVER_AARDWOLD_OPTIMIZED.bin", StringComparison.OrdinalIgnoreCase) ||
                isSilverRdna4 ||
                rel.Equals("CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin", StringComparison.OrdinalIgnoreCase);
            bool isSmallWeight = rel.Equals("CC_SMALL_FP8.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED.bin", StringComparison.OrdinalIgnoreCase) ||
                isSmallRdna4 ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED_INT4.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin", StringComparison.OrdinalIgnoreCase);

            if (isSilverWeight)
            {
                if (report.DllSupportsSilver) return true;
                if (ResolveWeightSource(game, weightSource, "CC_SILVER_AARDWOLD.bin", extraDirs) != null) return true;
                if (!rel.Equals("CC_SILVER_AARDWOLD.bin", StringComparison.OrdinalIgnoreCase) && !isSilverRdna4 &&
                    ResolveWeightSource(game, weightSource, "CC_SILVER_AARDWOLD_OPTIMIZED.bin", extraDirs) != null) return true;
            }
            if (isSmallWeight)
            {
                if (report.DllSupportsSmall) return true;
                if (ResolveWeightSource(game, weightSource, "CC_SMALL_FP8.bin", extraDirs) != null) return true;
                if (!rel.Equals("CC_SMALL_FP8.bin", StringComparison.OrdinalIgnoreCase) && !isSmallRdna4 &&
                    ResolveWeightSource(game, weightSource, "CC_SMALL_FP8_OPTIMIZED.bin", extraDirs) != null) return true;
            }
            return false;
        }

        public static string ResolveSourceDll(string weightSource, out string hintError)
        {
            hintError = null;
            if (string.IsNullOrWhiteSpace(weightSource)) return null;
            try
            {
                string trimmed = weightSource.Trim().Trim('"');
                if (File.Exists(trimmed))
                {
                    if (Path.GetExtension(trimmed).Equals(".dll", StringComparison.OrdinalIgnoreCase))
                        return Path.GetFullPath(trimmed);
                    hintError = "请选择 nvngx_dlssnr.dll 文件或包含权重的目录。";
                    return null;
                }
                if (Directory.Exists(trimmed))
                {
                    string directDll = Path.Combine(trimmed, "nvngx_dlssnr.dll");
                    if (File.Exists(directDll)) return Path.GetFullPath(directDll);
                    string v8 = Path.Combine(trimmed, "310.8.0", "nvngx_dlssnr.dll");
                    string v9 = Path.Combine(trimmed, "310.9.16", "nvngx_dlssnr.dll");
                    if (File.Exists(v8) || File.Exists(v9))
                        hintError = "该目录下同时存在版本子目录（310.8.0 / 310.9.16），请具体选择其中的某一个 nvngx_dlssnr.dll。";
                }
            }
            catch (Exception ex) when (ex is ArgumentException || ex is NotSupportedException || ex is PathTooLongException || ex is IOException)
            {
                hintError = "权重路径格式无效。";
            }
            return null;
        }

        public IReadOnlyList<string> RequiredWeights()
        {
            if (Model == Silver)
                return new[] { "CC_SILVER_AARDWOLD.bin", Silver + ".bin", Silver + "_RDNA4.bin", Silver + "_INT4.bin" };
            if (Model == Small)
                return new[] { Small + ".bin", Small + "_RDNA4.bin", Small + "_INT4.bin", Small + "_INT4_SINK.bin" };
            return new[] { Model + ".bin" };
        }

        public static string ResolveWeightSource(Game game, string weightSource, string relative, params string[] extraDirs)
        {
            string gameWeight = Paths.Under(Path.Combine(game.Root, "dlssnr-amd"), relative);
            if (File.Exists(gameWeight) && new FileInfo(gameWeight).Length > 0) return gameWeight;
            if (!string.IsNullOrWhiteSpace(weightSource))
            {
                string hit = FindInRoot(weightSource.Trim().Trim('"'), relative);
                if (hit != null) return hit;
            }
            if (extraDirs != null)
            {
                foreach (string dir in extraDirs)
                {
                    if (string.IsNullOrWhiteSpace(dir)) continue;
                    string hit = FindInRoot(dir, relative);
                    if (hit != null) return hit;
                }
            }
            return null;
        }

        static string FindInRoot(string rootDir, string relative)
        {
            try
            {
                if (!Directory.Exists(rootDir)) return null;
                string direct = Paths.Under(rootDir, relative);
                if (File.Exists(direct) && new FileInfo(direct).Length > 0) return direct;
                string nestedRoot = Path.Combine(rootDir, "dlssnr-amd");
                if (Directory.Exists(nestedRoot))
                {
                    string nested = Paths.Under(nestedRoot, relative);
                    if (File.Exists(nested) && new FileInfo(nested).Length > 0) return nested;
                }
            }
            catch (Exception ex) when (ex is ArgumentException || ex is NotSupportedException || ex is PathTooLongException || ex is IOException) { }
            return null;
        }
    }

    sealed class WeightReport
    {
        public string SourceDll;
        public string DllVersion;
        public bool DllSupportsSilver;
        public bool DllSupportsSmall;
        public bool SmallRestrictedBy3108;
        public bool UsedPackageCache;
        public string SourceError;
        public readonly Dictionary<string, string> DirectImports = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        public readonly List<string> GeneratedItems = new List<string>();
        public readonly List<string> MissingItems = new List<string>();
        public bool Ready { get { return string.IsNullOrEmpty(SourceError) && !SmallRestrictedBy3108 && MissingItems.Count == 0; } }
        public bool NeedsBuild { get { return GeneratedItems.Count > 0; } }
    }

    sealed class DlssdReport
    {
        public string SourcePath;
        public string Version;
        public bool FromGameDir;
        public string Error;
        public bool Ready { get { return SourcePath != null && string.IsNullOrEmpty(Error); } }

        public static string Requirement(bool rr020)
        {
            return rr020 ? "310.7.128、310.9.0 或 310.9.1" : "310.9.1 或 310.9.16";
        }

        public static DlssdReport Inspect(Game game, string dlssdSource, bool rr020)
        {
            const string name = "nvngx_dlssd.dll";
            var result = new DlssdReport();
            bool automatic = string.IsNullOrWhiteSpace(dlssdSource);
            var candidates = new List<string>();
            var rejected = new List<string>();
            try
            {
                string input = automatic ? (game != null && game.Supported ? game.Root : null)
                                         : Path.GetFullPath(dlssdSource.Trim().Trim('"'));
                if (input != null && Directory.Exists(input))
                {
                    candidates.Add(Paths.Under(input, name));
                    if (rr020) candidates.Add(Paths.Under(input, @"streamline\nvngx_dlssd.dll"));
                    else candidates.Add(Paths.Under(input, @"OtterRR\nvngx_dlssd.dll"));
                    candidates.Add(Paths.Under(input, @"openrr-amd\nvngx_dlssd.dll"));
                }
                else if (input != null && Paths.Same(Path.GetFileName(input), name))
                    candidates.Add(input);
                foreach (string path in candidates)
                {
                    if (!File.Exists(path)) continue;
                    var info = FileVersionInfo.GetVersionInfo(path);
                    string v = string.Format("{0}.{1}.{2}", info.FileMajorPart, info.FileMinorPart, info.FileBuildPart);
                    bool supported = rr020
                        ? info.FilePrivatePart == 0 && (v == "310.7.128" || v == "310.9.0" || v == "310.9.1")
                        : v == "310.9.1" || v == "310.9.16";
                    if (!supported) { rejected.Add(path + " (" + v + "." + info.FilePrivatePart + ")"); continue; }
                    result.SourcePath = path;
                    result.Version = v;
                    result.FromGameDir = automatic;
                    return result;
                }
                result.Error = "OpenRR 需要 nvngx_dlssd.dll（" + Requirement(rr020) + "）。" +
                    (rejected.Count == 0 ? "指定位置未找到此文件。" : "不支持的文件：" + string.Join("、", rejected));
            }
            catch (Exception ex) when (ex is ArgumentException || ex is NotSupportedException ||
                                       ex is IOException || ex is UnauthorizedAccessException)
            {
                result.Error = "无法读取 nvngx_dlssd.dll：" + ex.Message;
            }
            return result;
        }
    }

    sealed class NvidiaGpuInventory
    {
        public bool HasAnyNvidia;
        public bool HasBlackwellOrNewer;
        public string Summary = "";
        public bool RequiresCrossGenDll { get { return HasAnyNvidia && !HasBlackwellOrNewer; } }

        static readonly Regex BlackwellNameRegex = new Regex(@"\bRTX\s*[5-9]\d{3}\b|\bBlackwell\b|\bGB20\d\b", RegexOptions.IgnoreCase);
        static readonly Regex PciDevIdRegex = new Regex(@"DEV_([0-9A-Fa-f]{4})", RegexOptions.IgnoreCase);
        static readonly Lazy<NvidiaGpuInventory> Cached = new Lazy<NvidiaGpuInventory>(DetectLive);

        internal static Func<NvidiaGpuInventory> DetectOverride;

        public static NvidiaGpuInventory Current
        {
            get { return DetectOverride != null ? DetectOverride() : Cached.Value; }
        }

        internal static bool IsBlackwellOrNewer(string name, string pnpDeviceId)
        {
            if (!string.IsNullOrEmpty(name) && BlackwellNameRegex.IsMatch(name))
                return true;
            if (!string.IsNullOrEmpty(pnpDeviceId))
            {
                Match m = PciDevIdRegex.Match(pnpDeviceId);
                if (m.Success)
                {
                    int devId;
                    if (int.TryParse(m.Groups[1].Value, System.Globalization.NumberStyles.HexNumber,
                        System.Globalization.CultureInfo.InvariantCulture, out devId) && devId >= 0x2B00)
                        return true;
                }
            }
            return false;
        }

        static NvidiaGpuInventory DetectLive()
        {
            var inv = new NvidiaGpuInventory();
            var names = new List<string>();
            try
            {
                using (var searcher = new ManagementObjectSearcher("SELECT Name, PNPDeviceID FROM Win32_VideoController"))
                using (ManagementObjectCollection results = searcher.Get())
                {
                    foreach (ManagementBaseObject item in results)
                    {
                        string name = Convert.ToString(item["Name"] ?? "").Trim();
                        string pnp = Convert.ToString(item["PNPDeviceID"] ?? "").Trim();
                        bool isNvidia = pnp.IndexOf("VEN_10DE", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            name.IndexOf("NVIDIA", StringComparison.OrdinalIgnoreCase) >= 0;
                        if (!isNvidia) continue;
                        inv.HasAnyNvidia = true;
                        if (IsBlackwellOrNewer(name, pnp))
                            inv.HasBlackwellOrNewer = true;
                        if (!string.IsNullOrEmpty(name) && !names.Contains(name, StringComparer.OrdinalIgnoreCase))
                            names.Add(name);
                    }
                }
            }
            catch { }
            inv.Summary = string.Join(" / ", names);
            return inv;
        }
    }

    sealed class NvidiaDllReport
    {
        public bool Ready;
        public string SourcePath;
        public string Version;
        public bool FromGameDir;
        public bool ReusedWeightDll;
        public bool IsOfficialStock;
        public string Error;

        internal static Func<string, bool> OfficialSignedOverride;

        public static NvidiaDllReport Inspect(Game game, string nvDllSource, string weightSource)
        {
            NvidiaGpuInventory gpu = NvidiaGpuInventory.Current;
            if (!string.IsNullOrWhiteSpace(nvDllSource))
            {
                string found = FindNvDllPath(nvDllSource);
                if (found == null)
                    return new NvidiaDllReport { Error = "未在所选路径找到有效的 nvngx_dlssnr.dll（请重新选择 N 卡副卡 DLL）。" };
                NvidiaDllReport direct = MakeReady(found, false, false);
                if (direct.IsOfficialStock && gpu.RequiresCrossGenDll)
                    return BlockedStock(direct, gpu, false, false);
                return direct;
            }
            bool blockedReusedStock = false;
            NvidiaDllReport reusedReport = null;
            if (!string.IsNullOrWhiteSpace(weightSource))
            {
                string reused = FindNvDllPath(weightSource);
                if (reused != null)
                {
                    reusedReport = MakeReady(reused, false, true);
                    if (!reusedReport.IsOfficialStock || !gpu.RequiresCrossGenDll)
                        return reusedReport;
                    blockedReusedStock = true;
                }
            }
            if (game != null && game.Supported)
            {
                string existing = Paths.Under(game.Root, @"2radeonnr-nvidia\nvngx_dlssnr.dll");
                if (File.Exists(existing) && new FileInfo(existing).Length > 0)
                {
                    NvidiaDllReport gameDll = MakeReady(existing, true, false);
                    if (gameDll.IsOfficialStock && gpu.RequiresCrossGenDll)
                        return BlockedStock(gameDll, gpu, true, false);
                    return gameDll;
                }
            }
            if (blockedReusedStock && reusedReport != null)
                return BlockedStock(reusedReport, gpu, false, true);
            return new NvidiaDllReport
            {
                Error = "已勾选「同时安装 N 卡副卡后端（实验）」，但尚未提供 nvngx_dlssnr.dll（RTX 50 系可用原版，RTX 20/30/40 系需用 ShortFuse OpenNR 跨代重建版）。请点击「选 N卡 DLL…」，或取消勾选。"
            };
        }

        static NvidiaDllReport BlockedStock(NvidiaDllReport src, NvidiaGpuInventory gpu, bool fromGame, bool reusedWeight)
        {
            string gpuText = string.IsNullOrEmpty(gpu.Summary) ? "非 RTX 50 系 NVIDIA 显卡" : gpu.Summary;
            string verPart = string.IsNullOrEmpty(src.Version) ? "" : " (" + src.Version + ")";
            string sourceHint = fromGame
                ? "游戏目录现有的 2radeonnr-nvidia\\nvngx_dlssnr.dll" + verPart + " 为 NVIDIA 官方原版"
                : reusedWeight
                    ? "上方权重来源中的 nvngx_dlssnr.dll" + verPart + " 为 NVIDIA 官方原版，已禁止自动复用"
                    : "所选 nvngx_dlssnr.dll" + verPart + " 为 NVIDIA 官方原版";
            return new NvidiaDllReport
            {
                Ready = false,
                SourcePath = src.SourcePath,
                Version = src.Version,
                FromGameDir = fromGame,
                ReusedWeightDll = reusedWeight,
                IsOfficialStock = true,
                Error = "已禁止安装：" + sourceHint + "（仅支持 RTX 50 系 Blackwell 架构，在 RTX 20/30/40 系上会报 0xBAD00001）。当前检测到本机 N 卡为「" + gpuText + "」，请点击「选 N卡 DLL…」改选 ShortFuse OpenNR 跨代重建版 nvngx_dlssnr.dll，或取消勾选 N 卡副卡后端。"
            };
        }

        static bool HasPeSecurityDirectory(string path)
        {
            try
            {
                byte[] buf = new byte[4096];
                int read;
                using (FileStream fs = File.OpenRead(path))
                    read = fs.Read(buf, 0, buf.Length);
                if (read < 0x40 || buf[0] != 'M' || buf[1] != 'Z') return false;
                int peOffset = BitConverter.ToInt32(buf, 0x3C);
                if (peOffset < 0 || peOffset + 0xB8 > read) return false;
                if (buf[peOffset] != 'P' || buf[peOffset + 1] != 'E' || buf[peOffset + 2] != 0 || buf[peOffset + 3] != 0)
                    return false;
                int optOffset = peOffset + 24;
                ushort magic = BitConverter.ToUInt16(buf, optOffset);
                int dataDirOffset = magic == 0x20B ? optOffset + 112 : magic == 0x10B ? optOffset + 96 : -1;
                if (dataDirOffset < 0 || dataDirOffset + 40 > read) return false;
                uint secVa = BitConverter.ToUInt32(buf, dataDirOffset + 32);
                uint secSize = BitConverter.ToUInt32(buf, dataDirOffset + 36);
                return secVa != 0 && secSize != 0;
            }
            catch { return false; }
        }

        internal static bool IsSignedByNvidia(string path)
        {
            if (OfficialSignedOverride != null) return OfficialSignedOverride(path);
            if (!HasPeSecurityDirectory(path)) return false;
            try
            {
                using (var cert = X509Certificate.CreateFromSignedFile(path))
                {
                    string subject = cert.Subject ?? "";
                    return subject.IndexOf("NVIDIA", StringComparison.OrdinalIgnoreCase) >= 0;
                }
            }
            catch { return false; }
        }

        static NvidiaDllReport MakeReady(string path, bool fromGame, bool reusedWeight)
        {
            string ver = "";
            try
            {
                var info = FileVersionInfo.GetVersionInfo(path);
                if (info.FileMajorPart > 0)
                    ver = string.Format("{0}.{1}.{2}", info.FileMajorPart, info.FileMinorPart, info.FileBuildPart);
            }
            catch { }
            return new NvidiaDllReport
            {
                Ready = true,
                SourcePath = path,
                Version = ver,
                FromGameDir = fromGame,
                ReusedWeightDll = reusedWeight,
                IsOfficialStock = IsSignedByNvidia(path)
            };
        }

        static string FindNvDllPath(string input)
        {
            try
            {
                string trimmed = input.Trim().Trim('"');
                if (File.Exists(trimmed) &&
                    string.Equals(Path.GetFileName(trimmed), "nvngx_dlssnr.dll", StringComparison.OrdinalIgnoreCase) &&
                    new FileInfo(trimmed).Length > 0)
                    return Path.GetFullPath(trimmed);
                if (Directory.Exists(trimmed))
                {
                    string direct = Path.Combine(trimmed, "nvngx_dlssnr.dll");
                    if (File.Exists(direct) && new FileInfo(direct).Length > 0) return Path.GetFullPath(direct);
                    string nested = Path.Combine(trimmed, "2radeonnr-nvidia", "nvngx_dlssnr.dll");
                    if (File.Exists(nested) && new FileInfo(nested).Length > 0) return Path.GetFullPath(nested);
                }
            }
            catch (Exception ex) when (ex is ArgumentException || ex is NotSupportedException || ex is PathTooLongException || ex is IOException) { }
            return null;
        }
    }

    sealed class InstallOptions
    {
        public string OptiSource = "redotter";
        public bool OptiPatcher;
        public bool DisableFakeNvapi;
        public bool OpenRr;
        public bool CrossGpuNr;
        public bool NvidiaBackend;
        public string WeightSource;
        public string NvidiaDllSource;
        public string DlssdSource;
        public bool IsOpenNr { get { return string.Equals(OptiSource, "opennr", StringComparison.OrdinalIgnoreCase); } }
        public string ModeId
        {
            get
            {
                if (OpenRr && CrossGpuNr) return "full";
                if (CrossGpuNr) return "nr";
                if (OpenRr) return "openrr";
                return "opti";
            }
        }
    }

    sealed class Ini
    {
        readonly List<string> lines;
        static readonly Regex Header = new Regex(@"^\s*\[([^\]]+)\]", RegexOptions.Compiled);

        public Ini(string text) { lines = Regex.Split(text, "\r\n|\n|\r").ToList(); }

        static bool MatchKey(string line, string key)
        {
            int equal = line.IndexOf('=');
            return equal >= 0 && string.Equals(line.Substring(0, equal).Trim(), key, StringComparison.OrdinalIgnoreCase);
        }

        public string Get(string section, string key)
        {
            string active = "";
            string value = null;
            foreach (string line in lines)
            {
                Match header = Header.Match(line);
                if (header.Success) active = header.Groups[1].Value.Trim();
                else if (string.Equals(active, section, StringComparison.OrdinalIgnoreCase) && MatchKey(line, key))
                    value = line.Substring(line.IndexOf('=') + 1).Split(';')[0].Trim();
            }
            return value;
        }

        public void Set(string section, string key, string value)
        {
            string active = "";
            int insert = -1;
            bool found = false;
            for (int i = 0; i < lines.Count; i++)
            {
                string line = lines[i];
                Match header = Header.Match(line);
                if (header.Success) active = header.Groups[1].Value.Trim();
                if (!string.Equals(active, section, StringComparison.OrdinalIgnoreCase)) continue;
                insert = i + 1;
                if (!header.Success && MatchKey(line, key))
                {
                    int comment = line.IndexOf(';', line.IndexOf('=') + 1);
                    lines[i] = key + " = " + value + (comment < 0 ? "" : " " + line.Substring(comment));
                    found = true;
                }
            }
            if (found) return;
            if (insert < 0) { lines.Add(""); lines.Add("[" + section + "]"); insert = lines.Count; }
            lines.Insert(insert, key + " = " + value);
        }

        public override string ToString() { return string.Join("\r\n", lines).TrimEnd() + "\r\n"; }
    }
}
