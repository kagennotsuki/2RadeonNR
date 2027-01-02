using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Web.Script.Serialization;

namespace RadeonInstaller
{
    public sealed class Payload
    {
        public string Source;
        public string Target;
        public string Hash;
        public string Group;
    }

    public sealed class Package
    {
        public string Version;
        public Payload[] Files;
        public Dictionary<string, string[]> Legacy;

        public static Package Read(string root)
        {
            var pkg = Json.Read<Package>(Paths.Under(root, "payload.json"));
            if (pkg == null || pkg.Files == null || pkg.Legacy == null ||
                !pkg.Files.Any(f => f.Group == "host") || !pkg.Files.Any(f => f.Group == "vkhost") ||
                !pkg.Files.Any(f => f.Group == "dxopenrr") || !pkg.Files.Any(f => f.Group == "reframework_fw") ||
                !pkg.Files.Any(f => f.Group == "optipatcher") || !pkg.Files.Any(f => f.Group == "dx12") ||
                !pkg.Files.Any(f => f.Group == "dx11") || !pkg.Files.Any(f => f.Group == "reframework") ||
                !pkg.Files.Any(f => f.Group == "vulkan") || !pkg.Files.Any(f => f.Group == "vkworker") ||
                !pkg.Files.Any(f => f.Group == "reotterrr"))
                throw new IOException("离线包清单不完整。请重新解压完整安装包。");
            // The complete manifest travels in Part 0, even for a partial installation.
            // Validate its inventory before planning. Install checks selected files on disk.
            using (var stream = typeof(Package).Assembly.GetManifestResourceStream("PayloadLock"))
            {
                if (stream != null)
                using (var reader = new StreamReader(stream))
                {
                    var locked = (Dictionary<string, object>)new JavaScriptSerializer().DeserializeObject(reader.ReadToEnd());
                    var groups = (Dictionary<string, object>)locked["dual"];
                    if (!pkg.Files.Any(f => f.Group == "nvbackend"))
                    {
                        groups.Remove("nvbackend");
                        foreach (var pair in (Dictionary<string, object>)locked["base_overrides"])
                            groups[pair.Key] = pair.Value;
                    }
                    foreach (var group in pkg.Files.GroupBy(f => f.Group))
                    {
                        object expected;
                        var rows = group.Select(f => f.Source + "\t" + f.Target + "\t" + f.Hash.ToUpperInvariant());
                        var hash = Paths.Hash(Encoding.UTF8.GetBytes(string.Join("\n", rows.OrderBy(x => x, StringComparer.Ordinal))));
                        if (!groups.TryGetValue(group.Key, out expected) || !Paths.Same(hash, (string)expected))
                            throw new IOException("安装清单混版或条目不匹配：" + group.Key);
                        groups.Remove(group.Key);
                    }
                    if (groups.Count != 0) throw new IOException("安装清单缺少组件组：" + string.Join(", ", groups.Keys));
                }
            }
            return pkg;
        }
    }

    public sealed class Record
    {
        public string Executable;
        public string Mode;
        public string OptiSource;
        public bool? OptiPatcher;
        public string Api;
        public bool? IsReframework;
        public string Proxy;
        public Dictionary<string, string> Files = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        public string PendingPath;
        public string PendingHash;
        public string PreviousHash;
    }

    static class Json
    {
        static JavaScriptSerializer Serializer() { return new JavaScriptSerializer { MaxJsonLength = 8 * 1024 * 1024 }; }
        public static T Read<T>(string path) { return Serializer().Deserialize<T>(File.ReadAllText(Paths.Long(path))); }
        public static string Write(object value) { return Serializer().Serialize(value); }
    }

    static class Paths
    {
        public static string Long(string path)
        {
            if (string.IsNullOrEmpty(path)) return path;
            if (path.StartsWith(@"\\?\", StringComparison.Ordinal)) return path;
            string full = Path.GetFullPath(path);
            if (full.Length < 240) return full;
            if (full.StartsWith(@"\\", StringComparison.Ordinal))
                return @"\\?\UNC\" + full.Substring(2);
            return @"\\?\" + full;
        }

        public static string Under(string root, string relative)
        {
            if (string.IsNullOrWhiteSpace(relative) || Path.IsPathRooted(relative) || relative.Contains(":"))
                throw new IOException("路径无效：" + relative);
            var parts = relative.Split(new[] { '\\', '/' }, StringSplitOptions.None);
            if (parts.Any(p => p == "" || p == "." || p == ".." || p.EndsWith(".") || p.EndsWith(" ")))
                throw new IOException("路径无效：" + relative);
            string current = Path.GetFullPath(root);
            CheckLink(current);
            foreach (string part in parts)
            {
                current = Path.Combine(current, part);
                CheckLink(current);
            }
            return current;
        }

        static void CheckLink(string path)
        {
            try
            {
                if ((File.GetAttributes(Long(path)) & FileAttributes.ReparsePoint) != 0)
                    throw new IOException("路径包含链接或挂载点：" + path);
            }
            catch (FileNotFoundException) { }
            catch (DirectoryNotFoundException) { }
        }

        public static string Hash(string path)
        {
            using (var input = File.OpenRead(Long(path)))
            using (var sha = SHA256.Create()) return Hex(sha.ComputeHash(input));
        }

        public static string Hash(byte[] bytes)
        {
            using (var sha = SHA256.Create()) return Hex(sha.ComputeHash(bytes));
        }

        static string Hex(byte[] bytes) { return BitConverter.ToString(bytes).Replace("-", ""); }

        public static bool Same(string left, string right)
        {
            return string.Equals(left, right, StringComparison.OrdinalIgnoreCase);
        }

        public static void AtomicWrite(string path, Action<string> write)
        {
            string lp = Long(path);
            string dir = Path.GetDirectoryName(lp);
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
            string tmp = Path.Combine(dir, ".2r-" + Guid.NewGuid().ToString("N").Substring(0, 10) + ".tmp");
            try
            {
                write(tmp);
                if (!File.Exists(lp)) File.Move(tmp, lp);
                else
                {
                    // A short-lived reader may hold the record without FILE_SHARE_DELETE.
                    for (int attempt = 0; ; attempt++)
                    {
                        try { File.Replace(tmp, lp, null); break; }
                        catch (IOException ex) when (attempt < 5 && (ex.HResult & 0xffff) == 32)
                        { System.Threading.Thread.Sleep(20 << attempt); }
                    }
                }
            }
            finally
            {
                if (File.Exists(tmp)) File.Delete(tmp);
            }
        }
    }

    sealed class Change
    {
        public string Target;
        public string Source;
        public string ExternalSource;
        public string Hash;
        public string Existing;
        public byte[] Content;
        public bool Remove;
    }

    sealed class Preview
    {
        public string DlssdPath, DlssdHash, DlssdVersion;
        public readonly List<Change> Changes = new List<Change>();
        public readonly Dictionary<string, string> Legacy = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        public readonly List<string> Conflicts = new List<string>();
        public readonly List<string> MissingManaged = new List<string>();
        public readonly List<string> GeneratedWeights = new List<string>();
        public string SourceDll;
        public string DllVersion;
        public string WeightSource;
        public Settings RequiredModel;
        public string Summary
        {
            get
            {
                return string.Format("新增 {0} 项，替换 {1} 项，移除 {2} 项，接管 {3} 项{4}。",
                    Changes.Count(c => !c.Remove && c.Existing == null), Changes.Count(c => !c.Remove && c.Existing != null && c.Hash != c.Existing),
                    Changes.Count(c => c.Remove), Legacy.Count,
                    GeneratedWeights.Count > 0 ? string.Format("，生成权重 {0} 项", GeneratedWeights.Count) : "");
            }
        }
    }

    sealed class Installer
    {
        public const string OptiIni = "OptiScaler.ini";
        public const string OptiPatcherTarget = @"OptiScaler\plugins\OptiPatcher.asi";
        const string SingleCard = @"OptiScaler\plugins\dlssnr-amd.asi";
        const string SingleCardRuntime = "MochizukiNrRuntime.dll";
        static readonly string[] OldCogpuBins = {
            @"OptiScaler\plugins\cogpu_nr.asi",
            @"reframework\plugins\cogpu_nr.dll",
            @"OptiScaler\plugins\cogpu_nr_vk.asi",
            "cogpu_vulkan_worker.dll",
            @"OptiScaler\amd_fidelityfx_upscaler_vk_cogpu.dll",
            @"OptiScaler\amd_fidelityfx_upscaler_vk_2radeonnr.dll"
        };
        static readonly string[] OldCogpuTexts = {
            "cogpu_nr_adapter.log", "2radeonnr_adapter.log",
            "cogpu_vkb_stage.txt", "2radeonnr_vkb_stage.txt"
        };
        static readonly Encoding Utf8 = new UTF8Encoding(false);
        static readonly string[] Proxies = { "dxgi.dll", "d3d12.dll", "OptiScaler.dll", "version.dll", "winmm.dll", "dbghelp.dll",
            "wininet.dll", "winhttp.dll", "dinput8.dll", "xinput1_3.dll", "xinput1_4.dll", "nvngx.dll" };

        readonly string appRoot;
        readonly string state;
        readonly Package package;
        readonly Dictionary<string, string[]> oldFiles;
        readonly HashSet<string> known;
        readonly HashSet<string> nrFiles;
        readonly bool skipProcessCheck;

        public Installer(string appRoot, string state, bool skipProcessCheck = false)
        {
            this.appRoot = appRoot;
            this.state = state;
            this.skipProcessCheck = skipProcessCheck;
            package = Package.Read(appRoot);
            oldFiles = new Dictionary<string, string[]>(package.Legacy, StringComparer.OrdinalIgnoreCase);
            known = new HashSet<string>(oldFiles.Keys.Concat(Proxies).Concat(package.Files.Select(f => f.Target)), StringComparer.OrdinalIgnoreCase);
            known.UnionWith(new[] { OptiIni, Settings.IniName, Settings.StartName, SingleCardRuntime, SingleCard,
                @"plugins\dlssnr-amd.asi", "dlssnr-amd.asi", "xess_proxy.gpu.txt", "xess_proxy.saved.ini",
                "xess_proxy.log.txt", "xess_proxy.backend.txt", "nvngx_dlssd.dll", @"openrr-amd\nvngx_dlssd.dll",
                "2radeonnr.backend.ini", @"2radeonnr-nvidia\nvngx_dlssnr.dll", @"2radeonnr-nvidia\nvngx.dll_dlssnr.dll" });
            known.UnionWith(new[] { "openrr-amd.ini", @"OtterRR\nvngx_dlssd.dll" });
            known.UnionWith(OldCogpuBins);
            known.UnionWith(OldCogpuTexts);
            known.UnionWith(Settings.AllWeightFiles().Select(w => @"dlssnr-amd\" + w));
            nrFiles = new HashSet<string>(package.Files.Where(f =>
                f.Group == "nr" || f.Group == "nvbackend" || f.Group == "dx12" || f.Group == "dx11" ||
                f.Group == "dxopenrr" || f.Group == "reotterrr" || f.Group == "reframework" ||
                f.Group == "reopenrr" || f.Group == "reframework_fw" || f.Group == "vulkan" || f.Group == "vkworker")
                .Select(f => f.Target), StringComparer.OrdinalIgnoreCase);
            nrFiles.UnionWith(new[] { SingleCard, @"plugins\dlssnr-amd.asi", "dlssnr-amd.asi", SingleCardRuntime,
                Settings.IniName, Settings.StartName, "xess_proxy.gpu.txt", "xess_proxy.saved.ini",
                "xess_proxy.log.txt", "xess_proxy.backend.txt", "amd_fidelityfx_upscaler_dx12.dll",
                "openrr-amd.ini", @"OptiScaler\plugins\openrr-amd.asi", "OpenNrRrRuntime.dll",
                "nvngx_dlssd.dll", @"openrr-amd\nvngx_dlssd.dll",
                "2radeonnr.backend.ini", @"2radeonnr-nvidia\nvngx_dlssnr.dll", @"2radeonnr-nvidia\nvngx.dll_dlssnr.dll" });
            nrFiles.UnionWith(OldCogpuBins);
            nrFiles.UnionWith(OldCogpuTexts);
            nrFiles.UnionWith(Settings.AllWeightFiles().Select(w => @"dlssnr-amd\" + w));
        }

        public string Version { get { return package.Version; } }
        public bool HasAutoBackend { get { return package.Files.Any(f => f.Group == "nr" && Paths.Same(f.Target, "2radeonnr.backend.ini")); } }
        public bool HasNvidiaBackendPayload { get { return package.Files.Any(f => f.Group == "nvbackend"); } }
        public string PackageWeightDir { get { return Path.Combine(appRoot, "dlssnr-amd"); } }
        public string FallbackWeightDir { get { return Path.Combine(Path.GetDirectoryName(state), "model-cache"); } }

        string RecordPath(Game game)
        {
            return Paths.Under(state, Paths.Hash(Utf8.GetBytes(game.Executable.ToUpperInvariant())) + ".json");
        }

        Record Open(Game game)
        {
            string path = RecordPath(game);
            if (!File.Exists(path)) return new Record { Executable = game.Executable };
            var record = Json.Read<Record>(path);
            if (record == null || !Paths.Same(record.Executable, game.Executable) || record.Files == null ||
                record.Files.Keys.Any(f => !known.Contains(f)))
                throw new IOException("管理记录与安装包不匹配：" + path);
            record.Files = new Dictionary<string, string>(record.Files, StringComparer.OrdinalIgnoreCase);
            if (record.PendingPath != null)
            {
                if (!known.Contains(record.PendingPath)) throw new IOException("管理记录包含未知文件。");
                string actual = Existing(Paths.Under(game.Root, record.PendingPath));
                if (Paths.Same(actual, record.PendingHash))
                {
                    if (actual == null) record.Files.Remove(record.PendingPath);
                    else record.Files[record.PendingPath] = actual;
                }
                else if (!Paths.Same(actual, record.PreviousHash))
                    throw new IOException("未完成操作的目标文件已变化：" + record.PendingPath);
                ClearPending(record);
                Save(game, record);
            }
            return record;
        }

        void Save(Game game, Record record)
        {
            string path = RecordPath(game);
            string json = Json.Write(record);
            Paths.AtomicWrite(path, temp => File.WriteAllText(temp, json, Utf8));
        }

        public IReadOnlyList<string> Managed()
        {
            if (!Directory.Exists(state)) return new string[0];
            return Directory.EnumerateFiles(state, "*.json").Select(path => Json.Read<Record>(path))
                .Where(record => record != null && (record.Files.Count > 0 || record.PendingPath != null))
                .Select(record => record.Executable).ToArray();
        }

        public string InstalledModeId(Game game)
        {
            if (!game.Supported) return null;
            Record record = Open(game);
            return record.Files.Count == 0 ? null : record.Mode;
        }

        public string InstalledOptiSource(Game game)
        {
            if (game == null || !game.Supported) return null;
            Record record = Open(game);
            return record.Files.Count == 0 ? null : record.OptiSource;
        }

        public bool? InstalledOptiPatcher(Game game)
        {
            if (game == null || !game.Supported) return null;
            Record record = Open(game);
            if (record.Files.Count == 0) return null;
            return record.OptiPatcher ?? record.Files.ContainsKey(OptiPatcherTarget);
        }

        public bool? InstalledNvidiaBackend(Game game)
        {
            if (game == null || !game.Supported) return null;
            Record record = Open(game);
            if (record.Files.Count == 0) return null;
            return record.Files.ContainsKey("2radeonnr.backend.ini") ||
                record.Files.ContainsKey(@"2radeonnr-nvidia\nvngx_dlssnr.dll");
        }

        string DetectRecordedProxy(Record record)
        {
            if (record == null || record.Files == null || record.Files.Count == 0) return null;
            if (!string.IsNullOrWhiteSpace(record.Proxy) && record.Files.ContainsKey(record.Proxy))
                return record.Proxy;
            string detected = Proxies.FirstOrDefault(p =>
                !Paths.Same(p, "dinput8.dll") && record.Files.ContainsKey(p));
            return !string.IsNullOrWhiteSpace(detected) ? detected : record.Proxy;
        }

        public void ApplySavedProfile(Game game)
        {
            if (game == null || !game.Supported) return;
            Record record = Open(game);
            if (record.Files.Count == 0) return;
            if (!string.IsNullOrWhiteSpace(record.Api)) game.Api = record.Api;
            if (record.IsReframework.HasValue) game.IsReframework = record.IsReframework.Value;
            string proxy = DetectRecordedProxy(record);
            if (!string.IsNullOrWhiteSpace(proxy)) game.Proxy = proxy;
        }

        public string InstalledMode(Game game)
        {
            if (!game.Supported) return "";
            Record record = Open(game);
            if (record.Files.Count == 0) return "";
            string srcTag = string.IsNullOrEmpty(record.OptiSource) ? ""
                : string.Equals(record.OptiSource, "opennr", StringComparison.OrdinalIgnoreCase) ? " [OpenNR]" : " [RedOtter]";
            bool hasPatcher = record.OptiPatcher ?? record.Files.ContainsKey(OptiPatcherTarget);
            string label = record.Mode == "full" ? "已管理 · OptiScaler + OpenRR + 跨卡 NR" :
                   record.Mode == "nr" ? "已管理 · OptiScaler + 跨卡 NR" :
                   record.Mode == "openrr" ? "已管理 · OptiScaler + OpenRR" :
                   record.Mode == "opti" ? "已管理 · 仅 OptiScaler" :
                   record.Mode == "partial" ? "安装未完成 · 可重试" : "已接管";
            if (hasPatcher && record.Mode != "partial") label += " + OptiPatcher";
            return label + srcTag;
        }

        static string Existing(string absolute)
        {
            string lp = Paths.Long(absolute);
            if (Directory.Exists(lp)) throw new IOException("目标是文件夹：" + absolute);
            return File.Exists(lp) ? Paths.Hash(lp) : null;
        }

        static bool OptiConfig(string path)
        {
            var ini = new Ini(File.ReadAllText(Paths.Long(path)));
            return ini.Get("Upscalers", "Dx12Upscaler") != null &&
                   ini.Get("Plugins", "LoadAsiPlugins") != null;
        }

        static bool NrConfig(string path)
        {
            string model = new Ini(File.ReadAllText(Paths.Long(path))).Get("Network", "Model") ?? "";
            return model.StartsWith("CC_SMALL_FP8", StringComparison.OrdinalIgnoreCase) ||
                   model.StartsWith("CC_SILVER_AARDWOLD", StringComparison.OrdinalIgnoreCase);
        }

        string BackupFile(Game game, string relative)
        {
            return Paths.Under(state, Path.Combine("backups", Paths.Hash(Utf8.GetBytes(game.Executable.ToUpperInvariant())), relative));
        }

        static bool Mutable(string relative)
        {
            return Paths.Same(relative, OptiIni) || Paths.Same(relative, Settings.IniName) ||
                Paths.Same(relative, Settings.StartName) ||
                Paths.Same(relative, "xess_proxy.saved.ini") || Paths.Same(relative, "xess_proxy.gpu.txt") || Paths.Same(relative, "2radeonnr.backend.ini") ||
                Paths.Same(relative, "xess_proxy.log.txt") || Paths.Same(relative, "xess_proxy.backend.txt") ||
                (relative.StartsWith(@"dlssnr-amd\", StringComparison.OrdinalIgnoreCase) &&
                 relative.EndsWith("pipeline.cache", StringComparison.OrdinalIgnoreCase)) ||
                OldCogpuTexts.Any(t => Paths.Same(relative, t));
        }

        static bool IsExternalOpenNrProxy(string path)
        {
            string lp = Paths.Long(path);
            if (!File.Exists(lp)) return false;
            var info = FileVersionInfo.GetVersionInfo(lp);
            return (info.ProductVersion ?? "").IndexOf("opennr", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        static bool VerifiedOptiProxy(string path)
        {
            var info = FileVersionInfo.GetVersionInfo(Paths.Long(path));
            return !IsExternalOpenNrProxy(path) &&
                (Paths.Same(info.OriginalFilename, "OptiScaler.dll") ||
                (info.ProductName ?? "").StartsWith("OptiScaler", StringComparison.OrdinalIgnoreCase));
        }

        bool KnownHash(string name, string hash)
        {
            string[] list;
            return oldFiles.TryGetValue(name, out list) && list.Contains(hash, StringComparer.OrdinalIgnoreCase);
        }

        bool KnownName(string target) { return known.Contains(target); }

        bool AllowedTarget(Change change)
        {
            return KnownName(change.Target) ||
                (change.ExternalSource != null && change.Target.StartsWith(@"dlssnr-amd\", StringComparison.OrdinalIgnoreCase));
        }

        void FindLegacy(Game game, Record record, Preview plan)
        {
            bool opti = record.Files.Keys.Any(f => Proxies.Contains(f, StringComparer.OrdinalIgnoreCase) || Paths.Same(f, OptiPatcherTarget));
            bool nr = record.Files.Keys.Any(f => Paths.Same(f, "dlssnr_core.dll") ||
                f.EndsWith(".asi", StringComparison.OrdinalIgnoreCase) && nrFiles.Contains(f));
            foreach (string name in known.OrderBy(f => f, StringComparer.OrdinalIgnoreCase))
            {
                if (Mutable(name) || record.Files.ContainsKey(name)) continue;
                // Old loose assets alone do not establish ownership of an entire legacy tree.
                if (name.StartsWith(@"openrr-amd\", StringComparison.OrdinalIgnoreCase) &&
                    !record.Files.ContainsKey(@"OptiScaler\plugins\openrr-amd.asi")) continue;
                string target = Paths.Under(game.Root, name);
                if (!File.Exists(Paths.Long(target))) continue;
                if (!oldFiles.ContainsKey(name) && !Proxies.Contains(name, StringComparer.OrdinalIgnoreCase)) continue;
                string hash = Paths.Hash(target);
                bool proxy = Proxies.Contains(name, StringComparer.OrdinalIgnoreCase);
                if (!(KnownHash(name, hash) || proxy && VerifiedOptiProxy(target))) continue;
                plan.Legacy[name] = hash;
                opti |= proxy || Paths.Same(name, OptiPatcherTarget);
                nr |= nrFiles.Contains(name) && (name.EndsWith(".asi", StringComparison.OrdinalIgnoreCase) ||
                    Paths.Same(name, "dlssnr_core.dll") || Paths.Same(name, SingleCardRuntime));
            }
            if (HasAutoBackend || HasNvidiaBackendPayload)
                LegacyText(game, record, plan, "2radeonnr.backend.ini", nr, path => true);
            LegacyText(game, record, plan, OptiIni, opti, OptiConfig);
            LegacyText(game, record, plan, Settings.IniName, nr, NrConfig);
            LegacyText(game, record, plan, @"dlssnr-amd\lang\English.txt", nr, path =>
            {
                using (var reader = File.OpenText(Paths.Long(path)))
                    return (reader.ReadLine() ?? "").StartsWith("# DLSSNR-AMD: the menus' texts in English", StringComparison.Ordinal);
            });
            LegacyText(game, record, plan, Settings.StartName, nr, path =>
            {
                string content = File.ReadAllText(Paths.Long(path)).Trim();
                return content == "0" || content == "1";
            });
            foreach (string file in new[] { "xess_proxy.gpu.txt", "xess_proxy.log.txt", "xess_proxy.backend.txt" }.Concat(OldCogpuTexts))
                LegacyText(game, record, plan, file, nr, path => true);
        }

        static void LegacyText(Game game, Record record, Preview plan, string name, bool component, Func<string, bool> validate)
        {
            if (!component || record.Files.ContainsKey(name)) return;
            string path = Paths.Under(game.Root, name);
            if (File.Exists(Paths.Long(path)) && validate(path)) plan.Legacy[name] = Paths.Hash(path);
        }

        public Preview AdoptPreview(Game game)
        {
            if (game == null || !game.Supported) throw new IOException("请先选择有效的游戏程序。");
            var plan = new Preview();
            FindLegacy(game, Open(game), plan);
            return plan;
        }

        public void Adopt(Game game, Preview plan)
        {
            EnsureClosed(game);
            Record record = Open(game);
            foreach (var item in plan.Legacy)
            {
                if (!KnownName(item.Key) || !Paths.Same(Existing(Paths.Under(game.Root, item.Key)), item.Value))
                    throw new IOException("文件已变化，请重新扫描：" + item.Key);
                record.Files[item.Key] = item.Value;
            }
            if (record.Files.Count > 0)
            {
                if (record.Mode == null) record.Mode = "adopted";
                string adoptedProxy = DetectRecordedProxy(record);
                if (!string.IsNullOrWhiteSpace(adoptedProxy)) record.Proxy = adoptedProxy;
                Save(game, record);
            }
        }

        public Preview Plan(Game game, InstallOptions options, Settings settings)
        {
            if (game == null || !game.Supported) throw new IOException("请先选择有效的游戏程序。");
            Record record = Open(game);
            var plan = new Preview();
            FindLegacy(game, record, plan);
            var targets = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            bool vulkan = string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
            bool dx11 = string.Equals(game.Api, "DX11", StringComparison.OrdinalIgnoreCase);
            if (dx11 && Game.IsPe32(game.Executable))
                throw new IOException("检测到 32 位游戏主程序，OptiScaler 与 2RadeonNR DX11 路线仅支持 64 位（x64）游戏。");
            if (options.IsOpenNr)
                throw new IOException("OpenNR 底座已弃用，请统一使用 RedOtter（RE 引擎将自动搭配 REFramework 与非 ASI 独立版 OtterRR）。");
            if ((vulkan || dx11) && options.OpenRr)
                throw new IOException(game.Api + " 游戏暂不支持 OpenRR。");
            bool reEngine = !vulkan && !dx11 && game.IsReframework;
            bool installOptiPatcher = options.OptiPatcher;
            bool installOpenRr = !vulkan && !dx11 && options.OpenRr;
            bool installNr = options.CrossGpuNr;
            bool useRedOtterDxOpenRr = installOpenRr;
            bool useReStandaloneOtterRr = reEngine && useRedOtterDxOpenRr;
            bool needReframeworkFw = reEngine && installNr;
            bool installNvBackend = installNr && options.NvidiaBackend && HasNvidiaBackendPayload;

            var weightImports = new List<Tuple<string, string>>();
            if (installOpenRr)
            {
                DlssdReport dlssd = DlssdReport.Inspect(game, options.DlssdSource, false);
                if (!dlssd.Ready)
                    throw new IOException(dlssd.Error);
                plan.DlssdPath = dlssd.SourcePath;
                plan.DlssdVersion = dlssd.Version;
                plan.DlssdHash = Paths.Hash(dlssd.SourcePath);
                string dlssdTarget = @"OtterRR\nvngx_dlssd.dll";
                bool reuseUnmanagedModel = !record.Files.ContainsKey(dlssdTarget) &&
                    Paths.Same(plan.DlssdHash, Existing(Paths.Under(game.Root, dlssdTarget)));
                if (!reuseUnmanagedModel)
                {
                    if (!targets.Add(dlssdTarget)) throw new IOException("离线包有重复目标：" + dlssdTarget);
                    AddChange(game, record, plan, new Change {
                        Target = dlssdTarget,
                        ExternalSource = dlssd.SourcePath,
                        Hash = plan.DlssdHash
                    }, false);
                }
            }

            if (installNr)
            {
                WeightReport wr = settings.AnalyzeWeights(game, options.WeightSource, PackageWeightDir, FallbackWeightDir);
                if (wr.SmallRestrictedBy3108)
                    throw new IOException("nvngx_dlssnr.dll (" + wr.DllVersion + ") 仅包含并仅允许使用 Silver 模型（CC_SILVER_AARDWOLD*），禁止使用 Small 模型。");
                if (!string.IsNullOrEmpty(wr.SourceError))
                    throw new IOException(wr.SourceError);
                if (wr.MissingItems.Count > 0)
                    throw new IOException("安装跨卡 NR 必须先提供所选档位所需的权重文件。缺少：" + string.Join("、", wr.MissingItems));
                foreach (var kv in wr.DirectImports)
                    weightImports.Add(Tuple.Create(@"dlssnr-amd\" + kv.Key, kv.Value));
                foreach (string wRel in Settings.AllWeightFiles())
                {
                    string relTarget = @"dlssnr-amd\" + wRel;
                    if (!wr.DirectImports.ContainsKey(wRel) && File.Exists(Paths.Long(Paths.Under(game.Root, relTarget))))
                        targets.Add(relTarget);
                }
                plan.GeneratedWeights.AddRange(wr.GeneratedItems);
                plan.SourceDll = wr.SourceDll;
                plan.DllVersion = wr.DllVersion;
                plan.WeightSource = options.WeightSource;
                plan.RequiredModel = settings;

                if (installNvBackend)
                {
                    NvidiaDllReport nv = NvidiaDllReport.Inspect(game, options.NvidiaDllSource, options.WeightSource);
                    if (!nv.Ready)
                        throw new IOException(nv.Error);
                    string nvTarget = @"2radeonnr-nvidia\nvngx_dlssnr.dll";
                    if (!targets.Add(nvTarget)) throw new IOException("离线包有重复目标：" + nvTarget);
                    AddChange(game, record, plan, new Change {
                        Target = nvTarget,
                        ExternalSource = nv.SourcePath,
                        Hash = Paths.Hash(nv.SourcePath)
                    });
                }
            }

            bool preserveDinput = needReframeworkFw && File.Exists(Paths.Long(Paths.Under(game.Root, "dinput8.dll"))) &&
                !record.Files.ContainsKey("dinput8.dll") && !plan.Legacy.ContainsKey("dinput8.dll");

            foreach (Payload file in package.Files)
            {
                bool include;
                if (file.Group == "optipatcher")
                {
                    include = installOptiPatcher;
                }
                else if (file.Group == "nvbackend")
                {
                    include = installNvBackend;
                }
                else if (dx11 && installNr)
                {
                    include = file.Group == "host" || file.Group == "base" ||
                        file.Group == "dx11" || file.Group == "vkworker" || file.Group == "nr";
                }
                else if (vulkan && installNr)
                {
                    include = file.Group == "vkhost" || file.Group == "base" || file.Group == "vkbase" ||
                        file.Group == "vulkan" || file.Group == "vkworker" || file.Group == "nr";
                }
                else
                {
                    include = file.Group == "host" || file.Group == "base" || (file.Group == "vkbase" && vulkan) ||
                        (useRedOtterDxOpenRr && file.Group == "dxopenrr" && !Paths.Same(file.Target, "OtterRR.ini") &&
                         (!useReStandaloneOtterRr || !Paths.Same(file.Target, @"OptiScaler\plugins\OtterRR.asi"))) ||
                        (useReStandaloneOtterRr && file.Group == "reotterrr") ||
                        (needReframeworkFw && file.Group == "reframework_fw" && (!Paths.Same(file.Target, "dinput8.dll") || !preserveDinput)) ||
                        (installNr && (file.Group == "nr" ||
                                       (reEngine && file.Group == "reframework") ||
                                       (!reEngine && file.Group == "dx12")));
                }
                if (!include) continue;
                string proxyTarget = string.IsNullOrWhiteSpace(game.Proxy) ? (vulkan ? "d3d12.dll" : "dxgi.dll") : game.Proxy;
                string target = file.Group == "host" || file.Group == "vkhost" ? proxyTarget : file.Target;
                if (Paths.Same(target, @"OptiScaler\dlssg_to_fsr3_amd_is_better.dll"))
                {
                    string existing = Existing(Paths.Under(game.Root, target));
                    if (existing != null && !Paths.Same(existing, file.Hash) && !CanChange(record, plan, target, existing))
                        continue;
                }
                if (!targets.Add(target)) throw new IOException("离线包有重复目标：" + target);
                var change = new Change { Target = target, Source = file.Source, Hash = file.Hash };
                if (Paths.Same(target, "xess_proxy.gpu.txt") || Paths.Same(target, "2radeonnr.backend.ini"))
                {
                    string gpuFile = Paths.Under(game.Root, target);
                    string gpuHash = Existing(gpuFile);
                    if (gpuHash != null && CanChange(record, plan, target, gpuHash))
                    {
                        change.Source = null;
                        change.Hash = gpuHash;
                    }
                }
                AddChange(game, record, plan, change, false);
            }
            foreach (var import in weightImports)
            {
                if (!targets.Add(import.Item1)) throw new IOException("离线包有重复目标：" + import.Item1);
                AddChange(game, record, plan, new Change {
                    Target = import.Item1,
                    ExternalSource = import.Item2,
                    Hash = Paths.Hash(import.Item2)
                });
            }
            if (useRedOtterDxOpenRr)
            {
                const string oldIni = "openrr-amd.ini", newIni = "OtterRR.ini";
                Payload template = package.Files.Single(f => f.Group == "dxopenrr" && Paths.Same(f.Target, newIni));
                var rrIni = ReadIni(game, newIni, template, record, plan);
                string oldPath = Paths.Under(game.Root, oldIni);
                if (!record.Files.ContainsKey(newIni) && File.Exists(oldPath) && record.Files.ContainsKey(oldIni))
                {
                    if (!Paths.Same(record.Files[oldIni], Paths.Hash(oldPath))) plan.Conflicts.Add(oldIni);
                    else
                    {
                        var previous = new Ini(File.ReadAllText(oldPath));
                        // Mode=new has no one-to-one equivalent. Keep the new template's preset.
                        foreach (string key in new[] { "Enabled", "Language", "Backend", "CoexistSplit" })
                        {
                            string value = previous.Get("OpenRR", key);
                            if (!string.IsNullOrWhiteSpace(value) &&
                                (key != "CoexistSplit" || Paths.Same(value, "auto") || Paths.Same(value, "off")))
                                rrIni.Set("OtterRR", key, value);
                        }
                    }
                }
                if (string.IsNullOrWhiteSpace(rrIni.Get("OtterRR", "Language")))
                    rrIni.Set("OtterRR", "Language", "zh-CN");
                if (string.IsNullOrWhiteSpace(rrIni.Get("OtterRR", "CoexistSplit")))
                    rrIni.Set("OtterRR", "CoexistSplit", "auto");
                AddText(game, record, plan, targets, newIni, rrIni.ToString());
            }
            Payload optiTemplate = package.Files.Single(f => f.Group == "optiini");
            var opti = ReadIni(game, OptiIni, optiTemplate, record, plan);
            // Apply shortcut defaults only on initial setup. Keep existing user bindings on upgrades.
            if (!File.Exists(Paths.Under(game.Root, OptiIni)))
            {
                opti.Set("Menu", "ShortcutKey", "auto");
                opti.Set("Menu", "FpsShortcutKey", "-1");
                opti.Set("Menu", "FpsCycleShortcutKey", "-1");
                opti.Set("Menu", "FGShortcutKey", "-1");
            }
            if (opti.Get("OpenNR-RR", "Enabled") != null) opti.Set("OpenNR-RR", "Enabled", "false");
            if (dx11)
            {
                if (installNr)
                {
                    opti.Set("Plugins", "LoadAsiPlugins", "true");
                    opti.Set("FrameGen", "Enabled", "false");
                    opti.Set("FrameGen", "FGInput", "nofg");
                    opti.Set("FrameGen", "FGOutput", "nofg");
                }
                else
                {
                    if (!installOptiPatcher && !File.Exists(Paths.Under(game.Root, OptiIni))) opti.Set("Plugins", "LoadAsiPlugins", "false");
                }
            }
            else if (vulkan)
            {
                string vkUp = opti.Get("Upscalers", "VulkanUpscaler");
                if (Paths.Same(vkUp, "2RadeonNR Vulkan") || Paths.Same(vkUp, "CoGPU Vulkan"))
                    opti.Set("Upscalers", "VulkanUpscaler", "auto");
                if (installNr)
                {
                    opti.Set("Plugins", "LoadAsiPlugins", "true");
                    opti.Set("FrameGen", "Enabled", "false");
                    opti.Set("FrameGen", "FGInput", "nofg");
                    opti.Set("FrameGen", "FGOutput", "nofg");
                }
                else
                {
                    if (!installOptiPatcher && !File.Exists(Paths.Under(game.Root, OptiIni))) opti.Set("Plugins", "LoadAsiPlugins", "false");
                }
            }
            else if (installOpenRr || installNr)
            {
                if (!reEngine) opti.Set("Plugins", "LoadAsiPlugins", "true");
                else if (!installOptiPatcher && !File.Exists(Paths.Under(game.Root, OptiIni))) opti.Set("Plugins", "LoadAsiPlugins", "false");
                if (installNr) opti.Set("Upscalers", "Dx12Upscaler", "ffx");
                else if (Paths.Same(opti.Get("Upscalers", "Dx12Upscaler"), "opennr-rr"))
                    opti.Set("Upscalers", "Dx12Upscaler", "auto");
                opti.Set("Upscalers", "RRUpscaler", "auto");
                opti.Set("Spoofing", "Dxgi", "auto");
                if (installNr)
                {
                    opti.Set("FrameGen", "Enabled", "false");
                    opti.Set("FrameGen", "FGInput", "nofg");
                    opti.Set("FrameGen", "FGOutput", "nofg");
                }
                else
                {
                    opti.Set("FrameGen", "Enabled", "false");
                }
            }
            else
            {
                if (Paths.Same(opti.Get("Upscalers", "Dx12Upscaler"), "opennr-rr"))
                    opti.Set("Upscalers", "Dx12Upscaler", "auto");
                if (!installOptiPatcher && !File.Exists(Paths.Under(game.Root, OptiIni))) opti.Set("Plugins", "LoadAsiPlugins", "false");
            }
            if (installOptiPatcher) opti.Set("Plugins", "LoadAsiPlugins", "true");
            if (options.DisableFakeNvapi) opti.Set("fakenvapi", "UseFakenvapi", "false");
            AddText(game, record, plan, targets, OptiIni, opti.ToString());
            if (installNr)
            {
                var nr = ReadIni(game, Settings.IniName, package.Files.Single(f => f.Group == "nrini"), record, plan);
                if (nr.Get("2RadeonNR.WorkerDirect", "Enabled") == null) nr.Set("2RadeonNR.WorkerDirect", "Enabled", "1");
                nr.Set("Network", "Model", settings.Model);
                if (settings.Optimized) nr.Set(settings.Model, "Layers", settings.Level.ToString());
                AddText(game, record, plan, targets, Settings.IniName, nr.ToString());
                AddText(game, record, plan, targets, Settings.StartName, settings.Enabled ? "1\r\n" : "0\r\n");
            }
            foreach (string file in record.Files.Keys.Concat(plan.Legacy.Keys).Distinct(StringComparer.OrdinalIgnoreCase))
            {
                // Saved menu preferences are user data, not a disposable plugin artifact.
                if (Paths.Same(file, "xess_proxy.saved.ini")) continue;
                bool cleanable = record.Files.ContainsKey(file) || nrFiles.Contains(file) ||
                    Paths.Same(file, OptiPatcherTarget) ||
                    file.StartsWith(@"dlssnr-amd\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"openrr-amd\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"OtterRR\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"OptiScaler\custom\OtterRR\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"opennr-rr\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"experimental_lighting\", StringComparison.OrdinalIgnoreCase) ||
                    file.StartsWith(@"model-tools\", StringComparison.OrdinalIgnoreCase) ||
                    Proxies.Contains(file, StringComparer.OrdinalIgnoreCase);
                if (!targets.Contains(file) && cleanable)
                {
                    string current = Existing(Paths.Under(game.Root, file));
                    if (current != null && CanChange(record, plan, file, current))
                        plan.Changes.Add(new Change { Target = file, Existing = current, Remove = true });
                    else if (current != null) plan.Conflicts.Add(file);
                    else if (record.Files.ContainsKey(file)) plan.MissingManaged.Add(file);
                }
            }
            if (useRedOtterDxOpenRr && !record.Files.ContainsKey("OtterRR.ini") &&
                File.Exists(Paths.Under(game.Root, "OtterRR.ini"))) plan.Conflicts.Add("OtterRR.ini");
            foreach (string plugin in new[] { @"OptiScaler\plugins\openrr-amd.asi", @"OptiScaler\plugins\OtterRR.asi",
                @"plugins\openrr-amd.asi", @"plugins\OtterRR.asi", "openrr-amd.asi", "OtterRR.asi" })
            {
                if (File.Exists(Paths.Under(game.Root, plugin)) &&
                    !record.Files.ContainsKey(plugin) && !plan.Legacy.ContainsKey(plugin))
                    plan.Conflicts.Add(plugin);
            }
            foreach (string single in new[] { SingleCard, @"plugins\dlssnr-amd.asi", "dlssnr-amd.asi", SingleCardRuntime }.Concat(OldCogpuBins))
            {
                if (!targets.Contains(single) && File.Exists(Paths.Under(game.Root, single)) &&
                    !record.Files.ContainsKey(single) && !plan.Legacy.ContainsKey(single))
                    plan.Conflicts.Add(single);
            }
            return plan;
        }

        Ini ReadIni(Game game, string target, Payload template, Record record, Preview plan)
        {
            string path = Paths.Under(game.Root, target);
            string current = Existing(path);
            if (current != null && CanChange(record, plan, target, current)) return new Ini(File.ReadAllText(path));
            string source = Paths.Under(appRoot, template.Source);
            if (!Paths.Same(Paths.Hash(source), template.Hash)) throw new IOException("包内配置损坏：" + template.Source);
            return new Ini(File.ReadAllText(source));
        }

        void AddText(Game game, Record record, Preview plan, HashSet<string> targets, string target, string content)
        {
            byte[] bytes = Utf8.GetBytes(content);
            targets.Add(target);
            AddChange(game, record, plan, new Change { Target = target, Content = bytes, Hash = Paths.Hash(bytes) });
        }

        static bool CanChange(Record record, Preview plan, string file, string existing)
        {
            string hash;
            return (record.Files.TryGetValue(file, out hash) && (Mutable(file) || Paths.Same(hash, existing))) ||
                plan.Legacy.TryGetValue(file, out hash) && Paths.Same(hash, existing);
        }

        static void AddChange(Game game, Record record, Preview plan, Change change, bool allowReplaceVanilla = false)
        {
            change.Existing = Existing(Paths.Under(game.Root, change.Target));
            if (change.Existing != null && !Paths.Same(change.Existing, change.Hash) &&
                !CanChange(record, plan, change.Target, change.Existing) && !allowReplaceVanilla)
                plan.Conflicts.Add(change.Target);
            plan.Changes.Add(change);
        }

        public void Install(Game game, InstallOptions options, Preview plan, Action<string> report)
        {
            EnsureClosed(game);
            if (plan.DlssdPath != null)
            {
                if (!Paths.Same(Paths.Hash(plan.DlssdPath), plan.DlssdHash))
                    throw new IOException("光线重建模型已变化，请重新预览。");
                report("OpenRR " + plan.DlssdVersion + " " + plan.DlssdPath + " SHA256 " + plan.DlssdHash);
            }
            if (plan.Conflicts.Count != 0) throw new IOException("有归属未确认的文件：" + string.Join("、", plan.Conflicts));
            foreach (Change change in plan.Changes)
            {
                if (!AllowedTarget(change)) throw new IOException("未知目标：" + change.Target);
                string target = Paths.Under(game.Root, change.Target);
                if (!Paths.Same(Existing(target), change.Existing)) throw new IOException("文件已变化，请重新预览：" + change.Target);
                if (change.Source != null && !Paths.Same(Paths.Hash(Paths.Under(appRoot, change.Source)), change.Hash))
                    throw new IOException("离线包文件校验失败：" + change.Source);
                if (change.ExternalSource != null && (!File.Exists(change.ExternalSource) || !Paths.Same(Paths.Hash(change.ExternalSource), change.Hash)))
                    throw new IOException("所选权重文件校验失败：" + change.ExternalSource);
            }
            bool migration = plan.Changes.Any(c => c.Remove &&
                (Paths.Same(c.Target, @"OptiScaler\plugins\openrr-amd.asi") ||
                 Paths.Same(c.Target, "openrr-amd.ini") ||
                 c.Target.StartsWith(@"openrr-amd\", StringComparison.OrdinalIgnoreCase)));
            if (!migration) { Apply(game, options, plan, report); return; }

            // Keep the pre-upgrade state outside the game, including old files without a new equivalent.
            string snapshot = Paths.Under(state, "otter-migration-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(snapshot);
            var restore = new Stack<Action>();
            var written = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            Action<string, string> capture = (path, relative) =>
            {
                string copy = Paths.Under(snapshot, relative);
                string before = Existing(path);
                if (before != null)
                {
                    Paths.AtomicWrite(copy, temp => File.Copy(Paths.Long(path), temp, true));
                    if (!Paths.Same(Paths.Hash(copy), before)) throw new IOException("备份校验失败：" + path);
                }
                restore.Push(() =>
                {
                    if (relative.StartsWith(@"game\", StringComparison.OrdinalIgnoreCase) &&
                        !written.Contains(relative.Substring(5))) return;
                    if (Paths.Same(Existing(path), before)) return;
                    if (before == null) File.Delete(Paths.Long(path));
                    else Paths.AtomicWrite(path, temp => File.Copy(Paths.Long(copy), temp, true));
                });
            };
            capture(RecordPath(game), "record.json");
            var touched = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (var change in plan.Changes)
            {
                if (!change.Remove && Paths.Same(change.Hash, change.Existing)) continue;
                string path = Paths.Under(game.Root, change.Target);
                capture(path, @"game\" + change.Target);
                touched.Add(change.Target);
                if (Paths.Same(change.Target, "nvngx_dlssd.dll") || File.Exists(BackupFile(game, change.Target)))
                    capture(BackupFile(game, change.Target), @"backups\" + change.Target);
            }
            foreach (string name in plan.GeneratedWeights)
            {
                string target = @"dlssnr-amd\" + name;
                if (touched.Add(target)) capture(Paths.Under(game.Root, target), @"game\" + target);
            }
            report("旧版迁移备份：" + snapshot);
            foreach (string weight in plan.GeneratedWeights) written.Add(@"dlssnr-amd\" + weight);
            try { Apply(game, options, plan, report, written); }
            catch (Exception failure)
            {
                var errors = new List<Exception> { failure };
                foreach (var undo in restore)
                {
                    try { undo(); }
                    catch (Exception e) { errors.Add(e); }
                }
                if (errors.Count > 1) throw new IOException("回滚未完整完成，保留备份：" + snapshot, new AggregateException(errors));
                throw new IOException("迁移失败，已恢复旧文件和记录：" + failure.Message, failure);
            }
        }

        void Apply(Game game, InstallOptions options, Preview plan, Action<string> report, HashSet<string> written = null)
        {
            var generatedHashes = plan.GeneratedWeights.Count > 0
                ? BuildAndInstallWeights(game, plan, report)
                : null;
            Adopt(game, plan);
            Record record = Open(game);
            if (generatedHashes != null)
            {
                foreach (var kv in generatedHashes) record.Files[kv.Key] = kv.Value;
            }
            record.Mode = "partial";
            Save(game, record);
            int completed = 0;
            foreach (Change change in plan.Changes.OrderBy(c => c.ExternalSource != null ? 0 : c.Remove ? 1 : 2))
            {
                // Recheck after preflight because the directory may be open in another tool.
                string target = Paths.Under(game.Root, change.Target);
                if (!Paths.Same(Existing(target), change.Existing)) throw new IOException("文件已变化：" + change.Target);
                if (written != null) written.Add(change.Target);
                record.PendingPath = change.Target;
                record.PendingHash = change.Hash;
                record.PreviousHash = change.Existing;
                Save(game, record);
                if (change.Remove)
                {
                    string bakPath = BackupFile(game, change.Target);
                    string bakLp = Paths.Long(bakPath);
                    string targetLp = Paths.Long(target);
                    if (File.Exists(bakLp))
                    {
                        Paths.AtomicWrite(target, temp => File.Copy(bakLp, temp, true));
                        File.Delete(bakLp);
                    }
                    else if (File.Exists(targetLp)) File.Delete(targetLp);
                    record.Files.Remove(change.Target);
                }
                else
                {
                    if (!Paths.Same(change.Existing, change.Hash))
                    {
                        if (change.Existing != null && Paths.Same(change.Target, "nvngx_dlssd.dll") && !record.Files.ContainsKey(change.Target))
                        {
                            string bakPath = BackupFile(game, change.Target);
                            if (!File.Exists(Paths.Long(bakPath)))
                                Paths.AtomicWrite(bakPath, temp => File.Copy(Paths.Long(target), temp, true));
                        }
                        Paths.AtomicWrite(target, temp =>
                        {
                            if (change.ExternalSource != null) File.Copy(Paths.Long(change.ExternalSource), temp, true);
                            else if (change.Source == null) File.WriteAllBytes(temp, change.Content);
                            else File.Copy(Paths.Long(Paths.Under(appRoot, change.Source)), temp, true);
                            if (!Paths.Same(Paths.Hash(temp), change.Hash))
                                throw new IOException("暂存校验失败：" + change.Target);
                        });
                    }
                    record.Files[change.Target] = change.Hash;
                    if (change.ExternalSource != null && change.Target.StartsWith(@"dlssnr-amd\", StringComparison.OrdinalIgnoreCase))
                        report("已导入权重：" + change.Target);
                }
                ClearPending(record);
                Save(game, record);
                if (++completed % 200 == 0)
                    report("已处理 " + completed + " / " + plan.Changes.Count + " 项。");
            }
            if (!options.CrossGpuNr) CleanupGameWeightArtifacts(game, false);
            foreach (string missing in plan.MissingManaged)
                if (!File.Exists(Paths.Long(Paths.Under(game.Root, missing))) &&
                    !File.Exists(Paths.Long(BackupFile(game, missing)))) record.Files.Remove(missing);
            record.Files.Remove("xess_proxy.saved.ini");
            record.Mode = options.ModeId;
            record.OptiSource = "redotter";
            record.OptiPatcher = options.OptiPatcher;
            record.Api = game.Api;
            record.IsReframework = game.IsReframework;
            record.Proxy = string.IsNullOrWhiteSpace(game.Proxy)
                ? (string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase) ? "d3d12.dll" : "dxgi.dll")
                : game.Proxy;
            Save(game, record);
            report("安装完成。");
        }

        Payload RequireModelTool(string target)
        {
            Payload tool = package.Files.FirstOrDefault(f => f.Group == "modeltools" && Paths.Same(f.Target, target));
            if (tool == null) throw new IOException("离线包缺少模型转换工具：" + target);
            string path = Paths.Under(appRoot, tool.Source);
            if (!File.Exists(Paths.Long(path)) || !Paths.Same(Paths.Hash(path), tool.Hash))
                throw new IOException("模型转换工具损坏：" + tool.Source);
            return tool;
        }

        string ReadExpectedSha256(string toolTarget)
        {
            Payload shaFile = RequireModelTool(toolTarget);
            string[] tokens = File.ReadAllText(Paths.Long(Paths.Under(appRoot, shaFile.Source))).Trim().Split(new[] { ' ', '\t', '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries);
            if (tokens.Length == 0 || tokens[0].Length != 64)
                throw new IOException("无效校验文件：" + toolTarget);
            return tokens[0];
        }

        string ResolveWritableWeightCacheDir()
        {
            string pkgCache = PackageWeightDir;
            try
            {
                Directory.CreateDirectory(pkgCache);
                string probe = Path.Combine(pkgCache, ".nr-write-probe-" + Guid.NewGuid().ToString("N"));
                File.WriteAllText(probe, "ok");
                File.Delete(probe);
                return pkgCache;
            }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException)
            {
                Directory.CreateDirectory(FallbackWeightDir);
                return FallbackWeightDir;
            }
        }

        Dictionary<string, string> BuildAndInstallWeights(Game game, Preview plan, Action<string> report)
        {
            var deployed = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            string cacheDir = ResolveWritableWeightCacheDir();
            string workDir = Path.Combine(Path.GetTempPath(), "2radeonnr-mt-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(workDir);
            try
            {
                bool needSilverBase = plan.GeneratedWeights.Any(w => w.StartsWith("CC_SILVER_AARDWOLD", StringComparison.OrdinalIgnoreCase));
                bool needSmallBase = plan.GeneratedWeights.Any(w => w.StartsWith("CC_SMALL_FP8", StringComparison.OrdinalIgnoreCase));
                if (needSmallBase && plan.SourceDll != null && plan.DllVersion != null && plan.DllVersion.StartsWith("310.8.", StringComparison.Ordinal))
                    throw new IOException("nvngx_dlssnr.dll (" + plan.DllVersion + ") 仅支持 Silver 模型，禁止生成 Small 权重。");

                var resolved = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                Func<string, string> findBin = name =>
                {
                    string val;
                    if (resolved.TryGetValue(name, out val) && File.Exists(val)) return val;
                    string src = Settings.ResolveWeightSource(game, plan.WeightSource, name, PackageWeightDir, FallbackWeightDir);
                    if (src != null) { resolved[name] = src; return src; }
                    string cached = Path.Combine(cacheDir, name);
                    if (File.Exists(cached) && new FileInfo(cached).Length > 0) { resolved[name] = cached; return cached; }
                    return null;
                };

                bool extractSilver = needSilverBase && findBin("CC_SILVER_AARDWOLD.bin") == null;
                bool extractSmall = needSmallBase && findBin("CC_SMALL_FP8.bin") == null;
                if (extractSilver || extractSmall)
                {
                    if (plan.SourceDll == null)
                        throw new IOException("缺少基础权重且未提供 nvngx_dlssnr.dll。");
                    report("正在从 nvngx_dlssnr.dll (" + (plan.DllVersion ?? "") + ") 提取模型权重…");
                    Payload extractor = RequireModelTool("dlssnr_extract_model.exe");
                    string extractDir = Path.Combine(workDir, "ex");
                    string outDir = Path.Combine(extractDir, "out");
                    Directory.CreateDirectory(outDir);
                    File.Copy(Paths.Under(appRoot, extractor.Source), Path.Combine(extractDir, "extract.exe"), true);
                    File.Copy(plan.SourceDll, Path.Combine(extractDir, "nvngx_dlssnr.dll"), true);
                    RunTool(Path.Combine(extractDir, "extract.exe"), extractDir, "nvngx_dlssnr.dll out", "提取模型权重");
                    foreach (string baseName in new[] { "CC_SILVER_AARDWOLD.bin", "CC_SMALL_FP8.bin" })
                    {
                        string extracted = Path.Combine(outDir, baseName);
                        if (File.Exists(extracted) && new FileInfo(extracted).Length > 0)
                        {
                            string cacheTarget = Path.Combine(cacheDir, baseName);
                            Paths.AtomicWrite(cacheTarget, tmp => File.Copy(extracted, tmp, true));
                            resolved[baseName] = cacheTarget;
                        }
                    }
                    if (needSilverBase && findBin("CC_SILVER_AARDWOLD.bin") == null)
                        throw new IOException("未能从 nvngx_dlssnr.dll 提取出 CC_SILVER_AARDWOLD.bin。");
                    if (needSmallBase && findBin("CC_SMALL_FP8.bin") == null)
                        throw new IOException("所选 nvngx_dlssnr.dll 不包含 Small 模型（需 310.9.16 版本）。");
                }

                foreach (string modelName in new[] { Settings.Silver, Settings.Small })
                {
                    string optBinName = modelName + ".bin";
                    bool needOpt = plan.GeneratedWeights.Any(w => w.StartsWith(modelName, StringComparison.OrdinalIgnoreCase));
                    if (!needOpt) continue;
                    string optBin = findBin(optBinName);
                    string expectedOptSha = ReadExpectedSha256(modelName + @"\" + optBinName + ".sha256");
                    if (optBin == null || !Paths.Same(Paths.Hash(optBin), expectedOptSha))
                    {
                        string baseBinName = modelName == Settings.Silver ? "CC_SILVER_AARDWOLD.bin" : "CC_SMALL_FP8.bin";
                        string baseBin = findBin(baseBinName);
                        if (baseBin == null) throw new IOException("缺少基础权重 " + baseBinName + "。");
                        Payload deltaPayload = RequireModelTool(modelName + @"\" + modelName + ".delta");
                        report("正在生成 " + optBinName + "…");
                        string cacheOpt = Path.Combine(cacheDir, optBinName);
                        Paths.AtomicWrite(cacheOpt, tmp => ApplyDeltaPatch(baseBin, Paths.Under(appRoot, deltaPayload.Source), tmp));
                        if (!Paths.Same(Paths.Hash(cacheOpt), expectedOptSha))
                            throw new IOException(optBinName + " 校验失败（基础权重或差分不匹配）。");
                        resolved[optBinName] = cacheOpt;
                        optBin = cacheOpt;
                    }

                    string rdna4BinName = modelName + "_RDNA4.bin";
                    if (plan.GeneratedWeights.Contains(rdna4BinName, StringComparer.OrdinalIgnoreCase))
                    {
                        string rdna4Bin = findBin(rdna4BinName);
                        string expectedRdna4Sha = ReadExpectedSha256(modelName + @"\" + rdna4BinName + ".sha256");
                        if (rdna4Bin == null || !Paths.Same(Paths.Hash(rdna4Bin), expectedRdna4Sha))
                        {
                            string baseBinName = modelName == Settings.Silver ? "CC_SILVER_AARDWOLD.bin" : "CC_SMALL_FP8.bin";
                            string baseBin = findBin(baseBinName);
                            if (baseBin == null) throw new IOException("缺少基础权重 " + baseBinName + "。");
                            Payload rdna4Delta = RequireModelTool(modelName + @"\" + modelName + "_RDNA4.delta");
                            report("正在生成 " + rdna4BinName + "…");
                            string cacheRdna4 = Path.Combine(cacheDir, rdna4BinName);
                            Paths.AtomicWrite(cacheRdna4, tmp => ApplyDeltaPatch(baseBin, Paths.Under(appRoot, rdna4Delta.Source), tmp));
                            if (!Paths.Same(Paths.Hash(cacheRdna4), expectedRdna4Sha))
                                throw new IOException(rdna4BinName + " 校验失败（基础权重或 RDNA4 差分不匹配）。");
                            resolved[rdna4BinName] = cacheRdna4;
                        }
                    }

                    bool needInt4 = plan.GeneratedWeights.Contains(modelName + "_INT4.bin", StringComparer.OrdinalIgnoreCase);
                    bool needSink = modelName == Settings.Small && plan.GeneratedWeights.Contains(modelName + "_INT4_SINK.bin", StringComparer.OrdinalIgnoreCase);
                    if (!needInt4 && !needSink) continue;

                    string int4Name = modelName + "_INT4.bin";
                    string sinkName = modelName + "_INT4_SINK.bin";
                    bool buildInt4 = needInt4 && (findBin(int4Name) == null || !Paths.Same(Paths.Hash(findBin(int4Name)), ReadExpectedSha256(int4Name + ".sha256")));
                    bool buildSink = needSink && (findBin(sinkName) == null || !Paths.Same(Paths.Hash(findBin(sinkName)), ReadExpectedSha256(sinkName + ".sha256")));
                    if (!buildInt4 && !buildSink) continue;

                    Payload int4Exe = RequireModelTool("dlssnr-int4-weights.exe");
                    string qDir = Path.Combine(workDir, "q_" + modelName);
                    string tablesDir = Path.Combine(qDir, "tables");
                    Directory.CreateDirectory(tablesDir);
                    File.Copy(Paths.Under(appRoot, int4Exe.Source), Path.Combine(qDir, "int4.exe"), true);
                    File.Copy(optBin, Path.Combine(qDir, "opt.bin"), true);
                    string prefix = modelName + @"-ultra\";
                    foreach (Payload tp in package.Files.Where(f => f.Group == "modeltools" && f.Target.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)))
                    {
                        string src = Paths.Under(appRoot, tp.Source);
                        if (!Paths.Same(Paths.Hash(src), tp.Hash)) throw new IOException("量化配置文件损坏：" + tp.Target);
                        string dst = Path.Combine(tablesDir, tp.Target.Substring(prefix.Length));
                        Directory.CreateDirectory(Path.GetDirectoryName(dst));
                        File.Copy(src, dst, true);
                    }
                    if (buildInt4)
                    {
                        report("正在量化生成 " + int4Name + "…");
                        RunTool(Path.Combine(qDir, "int4.exe"), qDir, "--network " + modelName + " opt.bin tables int4.bin", "生成 " + int4Name);
                        string expected = ReadExpectedSha256(int4Name + ".sha256");
                        string outTmp = Path.Combine(qDir, "int4.bin");
                        if (!File.Exists(outTmp) || !Paths.Same(Paths.Hash(outTmp), expected))
                            throw new IOException(int4Name + " 校验失败。");
                        string cacheInt4 = Path.Combine(cacheDir, int4Name);
                        Paths.AtomicWrite(cacheInt4, tmp => File.Copy(outTmp, tmp, true));
                        resolved[int4Name] = cacheInt4;
                    }
                    if (buildSink)
                    {
                        report("正在量化生成 " + sinkName + "…");
                        RunTool(Path.Combine(qDir, "int4.exe"), qDir, "--network " + modelName + " --sink opt.bin tables sink.bin", "生成 " + sinkName);
                        string expected = ReadExpectedSha256(sinkName + ".sha256");
                        string outTmp = Path.Combine(qDir, "sink.bin");
                        if (!File.Exists(outTmp) || !Paths.Same(Paths.Hash(outTmp), expected))
                            throw new IOException(sinkName + " 校验失败。");
                        string cacheSink = Path.Combine(cacheDir, sinkName);
                        Paths.AtomicWrite(cacheSink, tmp => File.Copy(outTmp, tmp, true));
                        resolved[sinkName] = cacheSink;
                    }
                }

                foreach (string rel in plan.GeneratedWeights)
                {
                    string src = findBin(rel);
                    if (src == null) throw new IOException("权重生成缺失：" + rel);
                    string relTarget = @"dlssnr-amd\" + rel;
                    string dest = Paths.Under(game.Root, relTarget);
                    string srcHash = Paths.Hash(src);
                    if (!Paths.Same(src, dest))
                    {
                        if (!Paths.Same(Existing(dest), srcHash))
                            Paths.AtomicWrite(dest, tmp => File.Copy(Paths.Long(src), tmp, true));
                        report("已生成并部署权重：" + relTarget);
                    }
                    deployed[relTarget] = srcHash;
                }
                return deployed;
            }
            finally
            {
                try { if (Directory.Exists(workDir)) Directory.Delete(workDir, true); } catch (IOException) { }
            }
        }

        static void RunTool(string exe, string workingDir, string arguments, string action)
        {
            var psi = new ProcessStartInfo(exe, arguments)
            {
                WorkingDirectory = workingDir,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            using (var proc = Process.Start(psi))
            {
                string stdout = proc.StandardOutput.ReadToEnd();
                string stderr = proc.StandardError.ReadToEnd();
                proc.WaitForExit();
                if (proc.ExitCode != 0)
                    throw new IOException(action + " 失败（退出码 " + proc.ExitCode + "）：" + (stderr.Length > 0 ? stderr : stdout));
            }
        }

        public static void ApplyDeltaPatch(string baseBin, string deltaPath, string output)
        {
            byte[] pack = File.ReadAllBytes(Paths.Long(baseBin));
            if (pack.Length < 16 || Encoding.ASCII.GetString(pack, 0, 8) != "NRMODEL1")
                throw new IOException("不是有效的 NRMODEL1 基础权重文件：" + baseBin);
            uint countPack = BitConverter.ToUInt32(pack, 8);
            var index = new Dictionary<string, Tuple<ulong, ulong>>(StringComparer.Ordinal);
            int at = 16;
            for (uint k = 0; k < countPack; k++)
            {
                if (at + 4 > pack.Length) throw new IOException("基础权重索引损坏：" + baseBin);
                int n = (int)BitConverter.ToUInt32(pack, at);
                if (at + 4 + n + 16 > pack.Length) throw new IOException("基础权重条目损坏：" + baseBin);
                string name = Encoding.UTF8.GetString(pack, at + 4, n);
                index[name] = Tuple.Create(BitConverter.ToUInt64(pack, at + 4 + n), BitConverter.ToUInt64(pack, at + 12 + n));
                at += 4 + n + 16;
            }
            int indexEnd = at;

            byte[] d = File.ReadAllBytes(Paths.Long(deltaPath));
            if (d.Length < 12 || Encoding.ASCII.GetString(d, 0, 8) != "NRXDIFF1")
                throw new IOException("不是有效的 NRXDIFF1 差分文件：" + deltaPath);
            uint count = BitConverter.ToUInt32(d, 8);
            byte[] orig = null;
            int scan = 12;
            for (uint k = 0; k < count; k++)
            {
                if (scan + 4 > d.Length) throw new IOException("差分文件索引损坏：" + deltaPath);
                int n = (int)BitConverter.ToUInt32(d, scan);
                if (scan + 4 + n + 8 > d.Length) throw new IOException("差分文件条目损坏：" + deltaPath);
                string nm = Encoding.UTF8.GetString(d, scan + 4, n);
                if (!index.ContainsKey(nm)) { orig = (byte[])pack.Clone(); break; }
                scan += 4 + n + 8 + (int)BitConverter.ToUInt64(d, scan + 4 + n);
            }

            var added = new List<Tuple<string, byte[]>>();
            at = 12;
            for (uint k = 0; k < count; k++)
            {
                int n = (int)BitConverter.ToUInt32(d, at);
                string name = Encoding.UTF8.GetString(d, at + 4, n);
                ulong size = BitConverter.ToUInt64(d, at + 4 + n);
                at += 4 + n + 8;
                Tuple<ulong, ulong> entry;
                if (!index.TryGetValue(name, out entry))
                {
                    int slash = name.IndexOf('/');
                    string baseName = slash >= 0 ? name.Substring(slash + 1) : "";
                    Tuple<ulong, ulong> baseEntry;
                    if (!index.TryGetValue(baseName, out baseEntry) || baseEntry.Item2 != size)
                        throw new IOException("差分新增项找不到对应基础层：" + name);
                    if (at + (long)size > d.Length) throw new IOException("差分数据截断：" + name);
                    long boff = (long)baseEntry.Item1;
                    if (boff + (long)size > orig.Length) throw new IOException("基础权重越界：" + baseName);
                    byte[] addedBytes = new byte[size];
                    for (long i = 0; i < (long)size; i++) addedBytes[i] = (byte)(orig[boff + i] ^ d[at + i]);
                    added.Add(Tuple.Create(name, addedBytes));
                }
                else
                {
                    if (entry.Item2 != size) throw new IOException("权重尺寸不匹配：" + name);
                    if (at + (long)size > d.Length) throw new IOException("差分数据截断：" + name);
                    long off = (long)entry.Item1;
                    if (off + (long)size > pack.Length) throw new IOException("基础权重越界：" + name);
                    for (long i = 0; i < (long)size; i++) pack[off + i] ^= d[at + i];
                }
                at += (int)size;
            }
            if (at != d.Length) throw new IOException("差分文件存在多余字节：" + deltaPath);

            if (added.Count > 0)
            {
                int grow = added.Sum(e => 4 + Encoding.UTF8.GetByteCount(e.Item1) + 16);
                using (var ms = new MemoryStream(pack.Length + grow + added.Sum(e => e.Item2.Length)))
                using (var bw = new BinaryWriter(ms))
                {
                    bw.Write(pack, 0, 8);
                    bw.Write((uint)(countPack + added.Count));
                    bw.Write(pack, 12, 4);
                    int p = 16;
                    for (uint k = 0; k < countPack; k++)
                    {
                        int n = (int)BitConverter.ToUInt32(pack, p);
                        bw.Write(pack, p, 4 + n);
                        bw.Write(BitConverter.ToUInt64(pack, p + 4 + n) + (ulong)grow);
                        bw.Write(BitConverter.ToUInt64(pack, p + 12 + n));
                        p += 4 + n + 16;
                    }
                    ulong end = (ulong)(pack.Length + grow);
                    foreach (var e in added)
                    {
                        byte[] nb = Encoding.UTF8.GetBytes(e.Item1);
                        bw.Write((uint)nb.Length);
                        bw.Write(nb);
                        bw.Write(end);
                        bw.Write((ulong)e.Item2.Length);
                        end += (ulong)e.Item2.Length;
                    }
                    bw.Write(pack, indexEnd, pack.Length - indexEnd);
                    foreach (var e in added) bw.Write(e.Item2);
                    bw.Flush();
                    File.WriteAllBytes(output, ms.ToArray());
                    return;
                }
            }
            File.WriteAllBytes(output, pack);
        }

        static void ClearPending(Record record)
        {
            record.PendingPath = null;
            record.PendingHash = null;
            record.PreviousHash = null;
        }

        public int Uninstall(Game game, Action<string> report)
        {
            if (!game.Supported) throw new IOException("该路径不对应受支持的游戏。");
            EnsureClosed(game);
            Record record = Open(game);
            int remaining = 0;
            foreach (string file in record.Files.Keys.ToArray())
            {
                try
                {
                    string path = Paths.Under(game.Root, file);
                    string hash = Existing(path);
                    if (hash != null && !Paths.Same(hash, record.Files[file]) && !Mutable(file))
                        throw new IOException("内容已变化，归属需重新确认。");
                    string bakPath = BackupFile(game, file);
                    string bakLp = Paths.Long(bakPath);
                    string pathLp = Paths.Long(path);
                    if (File.Exists(bakLp))
                    {
                        Paths.AtomicWrite(path, temp => File.Copy(bakLp, temp, true));
                        File.Delete(bakLp);
                    }
                    else if (hash != null) File.Delete(pathLp);
                    record.Files.Remove(file);
                    Save(game, record);
                }
                catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException)
                {
                    remaining++;
                    report("待处理 " + file + " · " + ex.Message);
                }
            }
            if (remaining == 0)
            {
                if (record.Files.Count == 0)
                {
                    record.Mode = null;
                    record.OptiSource = null;
                    record.OptiPatcher = null;
                    record.Api = null;
                    record.IsReframework = null;
                    record.Proxy = null;
                    Save(game, record);
                }
                CleanupGameWeightArtifacts(game, true);
            }
            report(remaining == 0 ? "卸载完成。" : "仍有 " + remaining + " 项待处理。");
            return remaining;
        }

        static void CleanupGameWeightArtifacts(Game game, bool fullUninstall)
        {
            string nrDir = Paths.Under(game.Root, "dlssnr-amd");
            string nrDirLp = Paths.Long(nrDir);
            if (Directory.Exists(nrDirLp))
            {
                // Managed files were removed individually. Never purge unknown weights or cache trees.
                PruneEmptyDirectories(nrDir);
            }
            if (fullUninstall)
            {
                foreach (string rootDir in new[] { "OptiScaler", "openrr-amd", "OtterRR", "opennr-rr", "experimental_lighting", "reframework" })
                    PruneEmptyDirectories(Paths.Under(game.Root, rootDir));
            }
        }

        static void PruneEmptyDirectories(string dir)
        {
            string lp = Paths.Long(dir);
            if (!Directory.Exists(lp) || (File.GetAttributes(lp) & FileAttributes.ReparsePoint) != 0) return;
            foreach (string child in Directory.GetDirectories(lp)) PruneEmptyDirectories(child);
            try
            {
                if (!Directory.EnumerateFileSystemEntries(lp).Any()) Directory.Delete(lp, false);
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }

        void EnsureClosed(Game game)
        {
            if (skipProcessCheck) return;
            foreach (Process process in Process.GetProcessesByName(Path.GetFileNameWithoutExtension(game.Executable)))
            using (process)
            {
                if (process.HasExited) continue;
                try
                {
                    string runningExe = process.MainModule != null ? process.MainModule.FileName : null;
                    if (!string.IsNullOrEmpty(runningExe) && !Paths.Same(runningExe, game.Executable))
                        continue;
                }
                catch (System.ComponentModel.Win32Exception) { }
                catch (InvalidOperationException) { continue; }
                throw new IOException("请先退出 " + game.Name + "，再重试。");
            }
        }
    }
}
