using Microsoft.Win32;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Management;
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
        public bool IsPreset { get { return Id == "2077" || Id == "endfield" || Id == "re9"; } }
        public override string ToString() { return Name + "  ·  " + (IsReframework ? "RE 引擎 / " + Api : Api); }

        public static Game FromExe(string file)
        {
            if (!File.Exists(file) || !Path.GetExtension(file).Equals(".exe", StringComparison.OrdinalIgnoreCase))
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
        public int Adapters;
        public bool Detected;
        public string Description
        {
            get
            {
                return Detected
                    ? string.Format("检测到 {0} 个显示适配器，其中 {1} 个 AMD。", Adapters, Radeon)
                    : "未能读取显卡信息。";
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
            if (!File.Exists(exe)) return;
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
            string config = Paths.Under(game.Root, IniName);
            string start = Paths.Under(game.Root, StartName);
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
                Silver + "_INT4.bin",
                "CC_SMALL_FP8.bin",
                Small + ".bin",
                Small + "_INT4.bin",
                Small + "_INT4_SINK.bin"
            };
        }

        static bool CanGenerateFromSource(Game game, string weightSource, string rel, WeightReport report, string[] extraDirs)
        {
            bool isSilverWeight = rel.Equals("CC_SILVER_AARDWOLD.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SILVER_AARDWOLD_OPTIMIZED.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin", StringComparison.OrdinalIgnoreCase);
            bool isSmallWeight = rel.Equals("CC_SMALL_FP8.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED_INT4.bin", StringComparison.OrdinalIgnoreCase) ||
                rel.Equals("CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin", StringComparison.OrdinalIgnoreCase);

            if (isSilverWeight)
            {
                if (report.DllSupportsSilver) return true;
                if (ResolveWeightSource(game, weightSource, "CC_SILVER_AARDWOLD.bin", extraDirs) != null) return true;
                if (!rel.Equals("CC_SILVER_AARDWOLD.bin", StringComparison.OrdinalIgnoreCase) &&
                    ResolveWeightSource(game, weightSource, "CC_SILVER_AARDWOLD_OPTIMIZED.bin", extraDirs) != null) return true;
            }
            if (isSmallWeight)
            {
                if (report.DllSupportsSmall) return true;
                if (ResolveWeightSource(game, weightSource, "CC_SMALL_FP8.bin", extraDirs) != null) return true;
                if (!rel.Equals("CC_SMALL_FP8.bin", StringComparison.OrdinalIgnoreCase) &&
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
                return new[] { "CC_SILVER_AARDWOLD.bin", Silver + ".bin", Silver + "_INT4.bin" };
            if (Model == Small)
                return new[] { Small + ".bin", Small + "_INT4.bin", Small + "_INT4_SINK.bin" };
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

        public static DlssdReport Inspect(Game game, string dlssdSource)
        {
            var r = new DlssdReport();
            if (!string.IsNullOrWhiteSpace(dlssdSource))
            {
                string found = FindDlssdPath(dlssdSource);
                if (found == null)
                {
                    r.Error = "所选路径中未找到 nvngx_dlssd.dll，请重新选择或留空以检查游戏目录。";
                    return r;
                }
                string ver;
                if (!IsSupportedDlssd(found, out ver))
                {
                    r.Error = string.Format("所选 nvngx_dlssd.dll 版本为 {0}，OpenRR 需要 310.9.1 或更高版本。", ver);
                    return r;
                }
                r.SourcePath = found;
                r.Version = ver;
                return r;
            }
            if (game != null && game.Supported)
            {
                string rootCand = Paths.Under(game.Root, "nvngx_dlssd.dll");
                string subCand = Paths.Under(game.Root, @"openrr-amd\nvngx_dlssd.dll");
                string foundVer = null;
                if (File.Exists(rootCand))
                {
                    if (IsSupportedDlssd(rootCand, out foundVer))
                    {
                        r.SourcePath = rootCand; r.Version = foundVer; r.FromGameDir = true;
                        return r;
                    }
                }
                if (File.Exists(subCand))
                {
                    string subVer;
                    if (IsSupportedDlssd(subCand, out subVer))
                    {
                        r.SourcePath = subCand; r.Version = subVer; r.FromGameDir = true;
                        return r;
                    }
                }
                r.Error = "安装 OpenRR 需要 nvngx_dlssd.dll（310.9.1+，" +
                    (foundVer != null ? "游戏现有版本仅 " + foundVer : "游戏目录未找到") +
                    "）。请点击「选 DLSSD…」提供 nvngx_dlssd.dll；不需要 OpenRR 可取消勾选「安装 OpenRR」。";
            }
            return r;
        }

        static string FindDlssdPath(string input)
        {
            try
            {
                string trimmed = input.Trim().Trim('"');
                if (File.Exists(trimmed) && Path.GetExtension(trimmed).Equals(".dll", StringComparison.OrdinalIgnoreCase))
                    return Path.GetFullPath(trimmed);
                if (Directory.Exists(trimmed))
                {
                    string direct = Path.Combine(trimmed, "nvngx_dlssd.dll");
                    if (File.Exists(direct)) return Path.GetFullPath(direct);
                    string nested = Path.Combine(trimmed, "openrr-amd", "nvngx_dlssd.dll");
                    if (File.Exists(nested)) return Path.GetFullPath(nested);
                }
            }
            catch (Exception ex) when (ex is ArgumentException || ex is NotSupportedException || ex is PathTooLongException || ex is IOException) { }
            return null;
        }

        static bool IsSupportedDlssd(string path, out string versionText)
        {
            var info = FileVersionInfo.GetVersionInfo(path);
            versionText = string.Format("{0}.{1}.{2}", info.FileMajorPart, info.FileMinorPart, info.FileBuildPart);
            return info.FileMajorPart > 310 ||
                (info.FileMajorPart == 310 && (info.FileMinorPart > 9 || (info.FileMinorPart == 9 && info.FileBuildPart >= 1)));
        }
    }

    sealed class NvidiaDllReport
    {
        public bool Ready;
        public string SourcePath;
        public string Version;
        public bool FromGameDir;
        public bool ReusedWeightDll;
        public string Error;

        public static NvidiaDllReport Inspect(Game game, string nvDllSource, string weightSource)
        {
            if (!string.IsNullOrWhiteSpace(nvDllSource))
            {
                string found = FindNvDllPath(nvDllSource);
                if (found == null)
                    return new NvidiaDllReport { Error = "未在所选路径找到有效的 nvngx_dlssnr.dll（请重新选择 N 卡副卡 DLL）。" };
                return MakeReady(found, false, false);
            }
            if (!string.IsNullOrWhiteSpace(weightSource))
            {
                string reused = FindNvDllPath(weightSource);
                if (reused != null)
                    return MakeReady(reused, false, true);
            }
            if (game != null && game.Supported)
            {
                string existing = Paths.Under(game.Root, @"2radeonnr-nvidia\nvngx_dlssnr.dll");
                if (File.Exists(existing) && new FileInfo(existing).Length > 0)
                    return MakeReady(existing, true, false);
            }
            return new NvidiaDllReport
            {
                Error = "已勾选「同时安装 N 卡副卡后端（实验）」，但尚未提供 nvngx_dlssnr.dll（RTX 50 系可用原版，RTX 20/30/40 系需用 ShortFuse OpenNR 跨代重建版）。请点击「选 N卡 DLL…」，或取消勾选。"
            };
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
                ReusedWeightDll = reusedWeight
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
