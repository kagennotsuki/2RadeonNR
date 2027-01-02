using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Windows.Forms;

namespace RadeonInstaller
{
    // Runs against new scratch folders and never starts or changes an installed game.
    static class Verification
    {
        public static int RunFast(string packageRoot, string output)
        {
            if (Directory.Exists(output)) return 2;
            Directory.CreateDirectory(output);
            var log = new List<string>();
            try
            {
                string state = Path.Combine(output, "records");
                var installer = new Installer(packageRoot, state, true);
                string exeRoot = Path.Combine(output, "中文目录");
                Game vk = FakeGame(Path.Combine(exeRoot, "终末地"), "Endfield.exe");
                Game unknown = FakeGame(Path.Combine(exeRoot, "CustomGame"), "MyGame.exe");

                VerifyOtaMinVersionGate(output, log);
                VerifyAnCompatHints(output, installer, log);
                CaptureLayout(installer, packageRoot, output, unknown, 960, 660, 1F, "layout-normal");
                CaptureLayout(installer, packageRoot, output, vk, 738, 488, 1F, "layout-compact");
                CaptureLayout(installer, packageRoot, output, vk, 1120, 810, 1.5F, "layout-150");
                log.Add("快速自检（OTA 门槛 + A+N 分级提示 + 三 DPI 布局）全部通过。");
                log.Add("PASS");
                File.WriteAllLines(Path.Combine(output, "result.txt"), log);
                return 0;
            }
            catch (Exception ex)
            {
                log.Add(ex.ToString());
                File.WriteAllLines(Path.Combine(output, "result.txt"), log);
                return 1;
            }
        }

        public static int Run(string packageRoot, string output)
        {
            if (Directory.Exists(output)) return 2;
            Directory.CreateDirectory(output);
            var log = new List<string>();
            try
            {
                string state = Path.Combine(output, "records");
                var installer = new Installer(packageRoot, state, true);
                var package = Package.Read(packageRoot);
                string exeRoot = Path.Combine(output, "中文目录");
                Game dx = FakeGame(Path.Combine(exeRoot, "2077", "bin", "x64"), "Cyberpunk2077.exe");
                Game vk = FakeGame(Path.Combine(exeRoot, "终末地"), "Endfield.exe");
                Game re9 = FakeGame(Path.Combine(exeRoot, "RE9"), "re9.exe");
                Action<string> report = message => log.Add(message);
                string fixDir = Path.Combine(output, "fixtures");
                string dlssdGood = Path.Combine(fixDir, "nvngx_dlssd.dll");
                string dlssdOld = Path.Combine(fixDir, "old", "nvngx_dlssd.dll");
                string dlssnr3108 = Path.Combine(fixDir, "310.8.0", "nvngx_dlssnr.dll");
                string dlssnr3109 = Path.Combine(fixDir, "310.9.16", "nvngx_dlssnr.dll");
                MakeVersionDll(dlssdGood, "310.9.1.0");
                MakeVersionDll(dlssdOld, "310.3.0.0");
                MakeVersionDll(dlssnr3108, "310.8.0.0");
                MakeVersionDll(dlssnr3109, "310.9.16.0");

                var optOptiOnly = new InstallOptions { OpenRr = false, CrossGpuNr = false };
                var optOpenRrOnly = new InstallOptions { OpenRr = true, CrossGpuNr = false, DlssdSource = dlssdGood };
                string weightSeed = Path.Combine(output, "seed-weights", "dlssnr-amd");
                Directory.CreateDirectory(weightSeed);
                foreach (string wName in new Settings().RequiredWeights())
                {
                    string wp = Path.Combine(weightSeed, wName);
                    Directory.CreateDirectory(Path.GetDirectoryName(wp));
                    File.WriteAllText(wp, "seed weight " + wName);
                }
                File.WriteAllText(Path.Combine(weightSeed, "CC_SILVER_AARDWOLD.bin"), "seed silver orig");
                string silverSeed = Path.Combine(weightSeed, Settings.Silver + ".bin");
                File.WriteAllText(silverSeed, "seed silver");
                File.WriteAllText(Path.Combine(weightSeed, Settings.Silver + "_RDNA4.bin"), "seed silver rdna4");
                File.WriteAllText(Path.Combine(weightSeed, Settings.Silver + "_INT4.bin"), "seed silver int4");

                Game unknown = FakeGame(Path.Combine(exeRoot, "UnknownGame"), "Unknown.exe");
                Assert(unknown.Supported && unknown.Id == "custom" && unknown.Api == "DX12" && unknown.Proxy == "dxgi.dll" && !unknown.IsReframework, "未知游戏默认按 DX12 放行支持");
                Assert(dx.Supported && vk.Supported && re9.Supported && re9.IsReframework && dx.Api == "DX12" && vk.Api == "Vulkan", "图形 API 与 REFramework 识别");

                installer.Install(unknown, new InstallOptions { OpenRr = true, CrossGpuNr = true, WeightSource = Path.GetDirectoryName(weightSeed), DlssdSource = dlssdGood },
                    installer.Plan(unknown, new InstallOptions { OpenRr = true, CrossGpuNr = true, WeightSource = Path.GetDirectoryName(weightSeed), DlssdSource = dlssdGood }, new Settings()), report);
                Assert(File.Exists(Path.Combine(unknown.Root, "dxgi.dll")) && File.Exists(Path.Combine(unknown.Root, "OptiScaler", "plugins", "2radeonnr.asi")), "任意未知 exe 可安装 DX12 组合");
                unknown.Api = "Vulkan"; unknown.Proxy = "d3d12.dll";
                var unknownVkPlan = installer.Plan(unknown, new InstallOptions { OpenRr = false, CrossGpuNr = true, WeightSource = Path.GetDirectoryName(weightSeed) }, new Settings());
                installer.Install(unknown, new InstallOptions { OpenRr = false, CrossGpuNr = true, WeightSource = Path.GetDirectoryName(weightSeed) }, unknownVkPlan, report);
                Assert(File.Exists(Path.Combine(unknown.Root, "d3d12.dll")) && !File.Exists(Path.Combine(unknown.Root, "dxgi.dll")) &&
                       File.Exists(Path.Combine(unknown.Root, "OptiScaler", "plugins", "2radeonnr_vk.asi")), "未知 exe 可切换 Vulkan 与 d3d12.dll 代理并清理旧代理");
                Game unknownReloaded = Game.FromExe(unknown.Executable);
                installer.ApplySavedProfile(unknownReloaded);
                Assert(unknownReloaded.Api == "Vulkan" && unknownReloaded.Proxy == "d3d12.dll", "自定义接口与代理写入管理记录并在重读时恢复");
                Assert(installer.Uninstall(unknownReloaded, report) == 0 && !File.Exists(Path.Combine(unknown.Root, "d3d12.dll")), "卸载未知 exe 自定义游戏");
                foreach (Game game in new[] { dx, vk })
                {
                    bool vulkan = game.Api == "Vulkan";
                    var optFull = new InstallOptions { OpenRr = !vulkan, CrossGpuNr = true, WeightSource = Path.GetDirectoryName(weightSeed), DlssdSource = dlssdGood };
                    string proxy = Path.Combine(game.Root, game.Proxy);
                    File.WriteAllText(proxy, "unrelated file");
                    var conflict = installer.Plan(game, optOptiOnly, new Settings());
                    Assert(conflict.Conflicts.Contains(game.Proxy), "陌生同名代理");
                    File.Delete(proxy);

                    bool blockedMissingWeights = false;
                    try { installer.Plan(game, new InstallOptions { OpenRr = !vulkan, CrossGpuNr = true, DlssdSource = dlssdGood }, new Settings()); }
                    catch (IOException) { blockedMissingWeights = true; }
                    Assert(blockedMissingWeights, game.Api + " 缺少权重禁止安装跨卡 NR");

                    if (!vulkan)
                    {
                        bool blockedMissingDlssd = false;
                        try { installer.Plan(game, new InstallOptions { OpenRr = true, CrossGpuNr = false }, new Settings()); }
                        catch (IOException) { blockedMissingDlssd = true; }
                        Assert(blockedMissingDlssd, "DX12 缺少 nvngx_dlssd.dll 禁止安装 OpenRR");
                        bool blockedOldDlssd = false;
                        try { installer.Plan(game, new InstallOptions { OpenRr = true, CrossGpuNr = false, DlssdSource = dlssdOld }, new Settings()); }
                        catch (IOException) { blockedOldDlssd = true; }
                        Assert(blockedOldDlssd, "DX12 旧版 nvngx_dlssd.dll 禁止安装 OpenRR");
                    }

                    if (vulkan)
                    {
                        bool blockedVkRr = false;
                        try { installer.Plan(game, new InstallOptions { OpenRr = true, CrossGpuNr = true, WeightSource = weightSeed }, new Settings()); }
                        catch (IOException) { blockedVkRr = true; }
                        Assert(blockedVkRr, "Vulkan 不支持 OpenRR");
                    }

                    installer.Install(game, optOptiOnly, installer.Plan(game, optOptiOnly, new Settings()), report);
                    Assert(File.Exists(proxy) && !File.Exists(Path.Combine(game.Root, "dlssnr_core.dll")) &&
                           !File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "OtterRR.asi")) &&
                           !File.Exists(Path.Combine(game.Root, Installer.OptiPatcherTarget)), "干净目录仅装 OptiScaler");
                    var optOptiPatcher = new InstallOptions { OptiPatcher = true, OpenRr = false, CrossGpuNr = false };
                    installer.Install(game, optOptiPatcher, installer.Plan(game, optOptiPatcher, new Settings()), report);
                    Assert(File.Exists(Path.Combine(game.Root, Installer.OptiPatcherTarget)) &&
                           new Ini(File.ReadAllText(Path.Combine(game.Root, Installer.OptiIni))).Get("Plugins", "LoadAsiPlugins") == "true" &&
                           installer.InstalledOptiPatcher(game) == true &&
                           installer.InstalledMode(game).Contains("OptiPatcher"), game.Api + " 选装 OptiPatcher 并开启 LoadAsiPlugins");
                    installer.Install(game, optOptiOnly, installer.Plan(game, optOptiOnly, new Settings()), report);
                    Assert(!File.Exists(Path.Combine(game.Root, Installer.OptiPatcherTarget)) &&
                           installer.InstalledOptiPatcher(game) == false, game.Api + " 取消 OptiPatcher 后清理 OptiPatcher.asi");
                    Assert(installer.Uninstall(game, report) == 0, "卸载新装的仅 OptiScaler");

                    if (!vulkan)
                    {
                        installer.Install(game, optOpenRrOnly, installer.Plan(game, optOpenRrOnly, new Settings()), report);
                        Assert(File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "OtterRR.asi")) &&
                               !File.Exists(Path.Combine(game.Root, "dlssnr_core.dll")) &&
                               !File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "2radeonnr.asi")), "DX12 仅装 OptiScaler + OpenRR");
                        var optNrOnly = new InstallOptions { OpenRr = false, CrossGpuNr = true, WeightSource = weightSeed };
                        installer.Install(game, optNrOnly, installer.Plan(game, optNrOnly, new Settings()), report);
                        Assert(File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "2radeonnr.asi")) &&
                               File.Exists(Path.Combine(game.Root, "dlssnr_core.dll")) &&
                               !File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "OtterRR.asi")), "DX12 仅装 OptiScaler + 跨卡 NR");
                    }

                    string menu = Path.Combine(game.Root, "xess_proxy.saved.ini");
                    File.WriteAllText(menu, "xefg_mult=4\r\n");
                    string menuHash = Paths.Hash(menu);
                    var full = installer.Plan(game, optFull, new Settings());
                    Assert(full.Conflicts.Count == 0, "全新安装预览");
                    installer.Install(game, optFull, full, report);
                    Assert(Paths.Same(menuHash, Paths.Hash(menu)), "升级后保留用户菜单及插帧设置");
                    Settings defaults = Settings.Read(game);
                    Assert(!defaults.Enabled && defaults.Model == Settings.Small && defaults.Level == 3, "首版默认值");
                    Assert(File.Exists(Path.Combine(game.Root, "dlssnr_core.dll")), "无头内核");
                    Assert(File.Exists(Path.Combine(game.Root, "dlssnr-amd", "CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin")), "自动导入权重");
                    string plugin = vulkan ? "2radeonnr_vk.asi" : "2radeonnr.asi";
                    Assert(File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", plugin)), "匹配 ASI");
                    Assert(!File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "dlssnr-amd.asi")), "单一 NR 加载路径");
                    foreach (Change change in full.Changes)
                        Assert(Paths.Same(Paths.Hash(Path.Combine(game.Root, change.Target)), change.Hash), "已部署哈希 " + change.Target);
                    if (installer.HasAutoBackend)
                    {
                        string backend = Path.Combine(game.Root, "2radeonnr.backend.ini");
                        Assert(File.ReadAllText(backend).Contains("Backend=Auto"), "新安装自动后端");
                        Assert(File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx_dlssnr.dll")) &&
                               File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx.dll_dlssnr.dll")), "双后端文件");
                        File.WriteAllText(backend, "[NR]\r\nBackend=AMD\r\n");
                        installer.Install(game, optFull, installer.Plan(game, optFull, new Settings()), report);
                        Assert(File.ReadAllText(backend).Contains("Backend=AMD"), "升级保留手动后端");
                    }
                    else if (installer.HasNvidiaBackendPayload)
                    {
                        Assert(!File.Exists(Path.Combine(game.Root, "2radeonnr.backend.ini")), "默认不装 N 卡后端配置");
                        Assert(!File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx.dll_dlssnr.dll")), "默认不装 N 卡转发器");
                        bool nvRejected = false;
                        try
                        {
                            installer.Plan(game, new InstallOptions {
                                OpenRr = !vulkan, CrossGpuNr = true, NvidiaBackend = true,
                                WeightSource = Path.GetDirectoryName(weightSeed), DlssdSource = dlssdGood
                            }, new Settings());
                        }
                        catch (IOException) { nvRejected = true; }
                        Assert(nvRejected, "勾选 N 卡后端未提供 nvngx_dlssnr.dll 时拒绝安装");

                        var optDual = new InstallOptions {
                            OpenRr = !vulkan, CrossGpuNr = true, NvidiaBackend = true,
                            WeightSource = Path.GetDirectoryName(weightSeed),
                            NvidiaDllSource = dlssnr3109,
                            DlssdSource = dlssdGood
                        };
                        installer.Install(game, optDual, installer.Plan(game, optDual, new Settings()), report);
                        string backend = Path.Combine(game.Root, "2radeonnr.backend.ini");
                        Assert(File.ReadAllText(backend).Contains("Backend=Auto"), "可选双后端默认 Auto");
                        Assert(File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx_dlssnr.dll")) &&
                               File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx.dll_dlssnr.dll")), "可选双后端文件完整");
                        File.WriteAllText(backend, "[NR]\r\nBackend=AMD\r\n");
                        installer.Install(game, optDual, installer.Plan(game, optDual, new Settings()), report);
                        Assert(File.ReadAllText(backend).Contains("Backend=AMD"), "可选双后端升级保留手动后端");
                        installer.Install(game, optFull, installer.Plan(game, optFull, new Settings()), report);
                        Assert(!File.Exists(backend) && !File.Exists(Path.Combine(game.Root, "2radeonnr-nvidia", "nvngx_dlssnr.dll")), "取消勾选 N 卡后端时自动清理");

                        // 校验：RTX 20/30/40 系本机禁止安装 NVIDIA 官方原版（仅 50 系）nvngx_dlssnr.dll
                        try
                        {
                            Assert(NvidiaGpuInventory.IsBlackwellOrNewer("NVIDIA GeForce RTX 5070 Ti", @"PCI\VEN_10DE&DEV_2C05"), "5070 Ti 识别为 Blackwell");
                            Assert(!NvidiaGpuInventory.IsBlackwellOrNewer("NVIDIA GeForce RTX 4090", @"PCI\VEN_10DE&DEV_2684"), "4090 识别为非 Blackwell");
                            Assert(!NvidiaGpuInventory.IsBlackwellOrNewer("NVIDIA GeForce RTX 4090 D", @"PCI\VEN_10DE&DEV_2685"), "4090 D 识别为非 Blackwell");

                            NvidiaGpuInventory.DetectOverride = () => new NvidiaGpuInventory {
                                HasAnyNvidia = true, HasBlackwellOrNewer = false, Summary = "NVIDIA GeForce RTX 4090 / NVIDIA GeForce RTX 4090 D"
                            };
                            NvidiaDllReport.OfficialSignedOverride = p => Paths.Same(p, dlssnr3109);

                            bool stockBlocked = false;
                            try
                            {
                                installer.Plan(game, new InstallOptions {
                                    OpenRr = !vulkan, CrossGpuNr = true, NvidiaBackend = true,
                                    WeightSource = Path.GetDirectoryName(weightSeed),
                                    NvidiaDllSource = dlssnr3109,
                                    DlssdSource = dlssdGood
                                }, new Settings());
                            }
                            catch (IOException ex) { stockBlocked = ex.Message.Contains("已禁止安装"); }
                            Assert(stockBlocked, "40 系本机手选官方原版 nvngx_dlssnr.dll 时禁止安装");

                            bool reusedStockBlocked = false;
                            NvidiaDllReport reusedCheck = NvidiaDllReport.Inspect(game, "", dlssnr3109);
                            reusedStockBlocked = !reusedCheck.Ready && reusedCheck.Error.Contains("已禁止安装");
                            Assert(reusedStockBlocked, "40 系本机禁止静默复用权重源官方原版 nvngx_dlssnr.dll");

                            NvidiaDllReport crossGenCheck = NvidiaDllReport.Inspect(game, dlssnr3108, "");
                            Assert(crossGenCheck.Ready && !crossGenCheck.IsOfficialStock, "40 系本机允许安装跨代重建版 nvngx_dlssnr.dll");

                            NvidiaGpuInventory.DetectOverride = () => new NvidiaGpuInventory {
                                HasAnyNvidia = true, HasBlackwellOrNewer = true, Summary = "NVIDIA GeForce RTX 5070 Ti"
                            };
                            NvidiaDllReport rtx50StockCheck = NvidiaDllReport.Inspect(game, dlssnr3109, "");
                            Assert(rtx50StockCheck.Ready && rtx50StockCheck.IsOfficialStock, "50 系本机允许安装官方原版 nvngx_dlssnr.dll");
                        }
                        finally
                        {
                            NvidiaGpuInventory.DetectOverride = null;
                            NvidiaDllReport.OfficialSignedOverride = null;
                        }
                    }
                    var config = new Ini(File.ReadAllText(Path.Combine(game.Root, Installer.OptiIni)));
                    AssertMenuShortcuts(config);
                    Assert(config.Get("Plugins", "LoadAsiPlugins") == "true", "加载 ASI");
                    if (vulkan)
                        Assert(config.Get("Upscalers", "VulkanUpscaler") == "auto", "Vulkan 超分配置已解除强制绑定");
                    else
                    {
                        Assert(File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "OtterRR.asi")), "DX12 RedOtter OpenRR 插件");
                        Assert(File.Exists(Path.Combine(game.Root, "OtterRR", "nvngx_dlssd.dll")), "DX12 RedOtter OpenRR 运行库");
                        Assert(File.Exists(Path.Combine(game.Root, "OtterRR.ini")), "DX12 RedOtter OpenRR 配置");
                        var otter = new Ini(File.ReadAllText(Path.Combine(game.Root, "OtterRR.ini")));
                        Assert(otter.Get("OtterRR", "CoexistSplit") == "auto" &&
                               !File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "openrr-amd.asi")) &&
                               !File.Exists(Path.Combine(game.Root, "OpenNrRrRuntime.dll")), "普通路线只安装 OtterRR");
                        Assert(config.Get("Spoofing", "Dxgi") == "auto", "DX12 OpenRR Dxgi 配置");
                    }

                    string weight = Path.Combine(game.Root, "dlssnr-amd", "CC_SMALL_FP8_OPTIMIZED.bin");
                    Assert(File.Exists(weight), "切换前存在权重");
                    string other = Path.Combine(game.Root, "other-mod.txt");
                    File.WriteAllText(other, "dummy independent mod");
                    config.Set("Menu", "FpsShortcutKey", "0x78");
                    File.WriteAllText(Path.Combine(game.Root, Installer.OptiIni), config.ToString());
                    File.AppendAllText(Path.Combine(game.Root, Installer.OptiIni), "\r\n[Custom]\r\nPreserveMe = yes\r\n");
                    installer.Install(game, optOptiOnly, installer.Plan(game, optOptiOnly, new Settings()), report);
                    Assert(!File.Exists(Path.Combine(game.Root, "dlssnr_core.dll")) &&
                           !File.Exists(Path.Combine(game.Root, "OptiScaler", "plugins", "OtterRR.asi")) &&
                           !File.Exists(weight), "切回仅 OptiScaler 一并清理游戏目录权重");
                    Assert(new Ini(File.ReadAllText(Path.Combine(game.Root, Installer.OptiIni))).Get("Custom", "PreserveMe") == "yes", "切换后保留其他配置");
                    Assert(Paths.Same(menuHash, Paths.Hash(menu)), "切换组件保留菜单设置");
                    Assert(new Ini(File.ReadAllText(Path.Combine(game.Root, Installer.OptiIni))).Get("Menu", "FpsShortcutKey") == "0x78", "切换组件保留自定义快捷键");
                    Assert(File.Exists(proxy) && File.Exists(other), "切换后保留无关文件");
                    log.Add(game.Api + " 独立路线切换、权重硬校验、文件哈希与默认值通过。");
                }

                Assert(installer.Managed().Count == 2, "批量卸载前管理记录");
                string locked = Path.Combine(dx.Root, dx.Proxy);
                using (var hold = File.Open(locked, FileMode.Open, FileAccess.Read, FileShare.None))
                    Assert(installer.Uninstall(dx, report) == 1, "占用的文件仍保留在管理记录");
                Assert(installer.Managed().Count == 2 && File.Exists(locked), "占用失败保留");
                foreach (string executable in installer.Managed())
                {
                    Game game = Game.FromExe(executable);
                    Assert(installer.Uninstall(game, report) == 0, "批量卸载");
                    Assert(!Directory.Exists(Path.Combine(game.Root, "dlssnr-amd")), "卸载彻底清理游戏目录权重与空目录");
                    Assert(File.Exists(Path.Combine(game.Root, "other-mod.txt")), "卸载保留无关文件");
                    Assert(!Directory.EnumerateFiles(game.Root, "*", SearchOption.AllDirectories)
                        .Any(file => file.EndsWith(".bak", StringComparison.OrdinalIgnoreCase) ||
                                     file.EndsWith(".2radeonnr-new", StringComparison.OrdinalIgnoreCase)), "卸载无备份");
                }
                Assert(installer.Managed().Count == 0, "清除已卸载项");

                Payload stock = package.Files.Single(file => file.Group == "host");
                File.Copy(Path.Combine(packageRoot, stock.Source), Path.Combine(dx.Root, "version.dll"));
                File.Copy(Path.Combine(packageRoot, package.Files.Single(file => file.Group == "optiini").Source),
                          Path.Combine(dx.Root, Installer.OptiIni));
                File.Copy(Path.Combine(packageRoot, package.Files.Single(file => file.Target == "dlssnr_core.dll").Source),
                          Path.Combine(dx.Root, "dlssnr_core.dll"));
                var old = installer.AdoptPreview(dx);
                Assert(old.Legacy.ContainsKey("version.dll") && old.Legacy.ContainsKey("dlssnr_core.dll") &&
                       old.Legacy.ContainsKey(Installer.OptiIni), "识别旧组件");
                installer.Adopt(dx, old);
                Assert(installer.Managed().Count == 1, "接管写入管理记录");
                Assert(installer.Uninstall(dx, report) == 0 && !File.Exists(Path.Combine(dx.Root, "version.dll")), "直接卸载旧组件");

                var custom = new Settings { Enabled = true, Model = Settings.Silver, Level = 2 };
                var startPlan = installer.Plan(vk, new InstallOptions { CrossGpuNr = true, WeightSource = weightSeed }, custom);
                Assert(System.Text.Encoding.UTF8.GetString(startPlan.Changes.Single(c => c.Target == Settings.StartName).Content).StartsWith("1"), "Vulkan 开启时写入开关");
                var customIni = new Ini(System.Text.Encoding.UTF8.GetString(startPlan.Changes.Single(c => c.Target == Settings.IniName).Content));
                Assert(customIni.Get("2RadeonNR.WorkerDirect", "Enabled") == "1", "AMD DX12 副卡直通默认开启");
                Assert(customIni.Get("Network", "Model") == Settings.Silver && customIni.Get(Settings.Silver, "Layers") == "2", "读取非默认模型档位");

                bool blockedVkOpenNr = false;
                try { installer.Plan(vk, new InstallOptions { OptiSource = "opennr", OpenRr = false, CrossGpuNr = true, WeightSource = weightSeed }, new Settings()); }
                catch (IOException) { blockedVkOpenNr = true; }
                Assert(blockedVkOpenNr, "已弃用的 OpenNR 宿主选择被统一拦截");

                File.Copy(dlssdOld, Path.Combine(re9.Root, "nvngx_dlssd.dll"), true);
                byte[] vanillaRe9Dlssd = File.ReadAllBytes(Path.Combine(re9.Root, "nvngx_dlssd.dll"));
                bool blockedRe9OldDlssd = false;
                try { installer.Plan(re9, new InstallOptions { OptiSource = "redotter", OpenRr = true, CrossGpuNr = false }, new Settings()); }
                catch (IOException) { blockedRe9OldDlssd = true; }
                Assert(blockedRe9OldDlssd, "RE9 原版 310.3.0 不满足 OtterRR 版本要求");
                VerifyDlssd(installer, re9, fixDir, dlssdGood, dlssnr3109, report);
                bool blockedRe9OpenNr = false;
                try { installer.Plan(re9, new InstallOptions { OptiSource = "opennr", OpenRr = true, CrossGpuNr = true, WeightSource = weightSeed, DlssdSource = dlssdGood }, new Settings()); }
                catch (IOException) { blockedRe9OpenNr = true; }
                Assert(blockedRe9OpenNr, "RE9 路线同样拦截已弃用的 OpenNR 宿主选择");

                // 1.2.0 验收：RE 引擎统一使用 RedOtter 宿主 + 非 ASI 独立版 OtterRR + REFramework
                var re9RedOtter = new InstallOptions { OptiSource = "redotter", OptiPatcher = false, OpenRr = true, CrossGpuNr = true, WeightSource = weightSeed, DlssdSource = dlssdGood };
                installer.Install(re9, re9RedOtter, installer.Plan(re9, re9RedOtter, new Settings()), report);
                Assert(File.Exists(Path.Combine(re9.Root, "OptiScaler", "custom", "OtterRR", "dlssd", "nvngx_dlssd.dll")) &&
                       !File.Exists(Path.Combine(re9.Root, "OptiScaler", "plugins", "OtterRR.asi")) &&
                       !File.Exists(Path.Combine(re9.Root, "OptiScaler", "plugins", "2radeonnr.asi")) &&
                       File.Exists(Path.Combine(re9.Root, "OtterRR", "nvngx_dlssd.dll")) &&
                       File.Exists(Path.Combine(re9.Root, "OtterRR.ini")) &&
                       File.Exists(Path.Combine(re9.Root, "reframework", "plugins", "2radeonnr.dll")) &&
                       File.Exists(Path.Combine(re9.Root, "dinput8.dll")) &&
                       File.ReadAllBytes(Path.Combine(re9.Root, "nvngx_dlssd.dll")).SequenceEqual(vanillaRe9Dlssd), "RE9 统一部署 RedOtter 非 ASI 独立版 OtterRR 与 REFramework 且不覆写原版 nvngx_dlssd.dll");
                var re9RedIni = new Ini(File.ReadAllText(Path.Combine(re9.Root, Installer.OptiIni)));
                AssertMenuShortcuts(re9RedIni);
                Assert(re9RedIni.Get("Plugins", "LoadAsiPlugins") == "false" &&
                       re9RedIni.Get("FrameGen", "Enabled") == "false" &&
                       re9RedIni.Get("FrameGen", "FGInput") == "nofg" &&
                       re9RedIni.Get("FrameGen", "FGOutput") == "nofg", "RE9 RedOtter 保持 LoadAsiPlugins=false 且默认 FGInput=nofg（原生 HUDLess 由菜单按需开启）");
                installer.Install(re9, optOptiOnly, installer.Plan(re9, optOptiOnly, new Settings()), report);
                Assert(File.ReadAllBytes(Path.Combine(re9.Root, "nvngx_dlssd.dll")).SequenceEqual(vanillaRe9Dlssd) &&
                       !File.Exists(Path.Combine(re9.Root, "OptiScaler", "custom", "OtterRR", "dlssd", "nvngx_dlssd.dll")) &&
                       !File.Exists(Path.Combine(re9.Root, "OtterRR.ini")) &&
                       !File.Exists(Path.Combine(re9.Root, "reframework", "plugins", "2radeonnr.dll")), "RE9 切回仅 OptiScaler 清理独立版 OtterRR 与 REFramework 插件");
                Assert(installer.Uninstall(re9, report) == 0 &&
                       File.ReadAllBytes(Path.Combine(re9.Root, "nvngx_dlssd.dll")).SequenceEqual(vanillaRe9Dlssd) &&
                       !Directory.Exists(Path.Combine(re9.Root, "dlssnr-amd")), "RE9 卸载保持原版 nvngx_dlssd.dll 并清理权重目录");
                File.Delete(Path.Combine(re9.Root, "nvngx_dlssd.dll"));

                // 1.2.0 新增验收：DX11 路线安装、32 位拦截、选项互斥与卸载清理
                Game dx11Game = FakeGame(Path.Combine(exeRoot, "BG3"), "bg3_dx11.exe");
                Assert(dx11Game.Api == "DX11" && dx11Game.Proxy == "dxgi.dll", "bg3_dx11.exe 默认识别为 DX11 路线");
                bool blockedDx11Rr = false;
                try { installer.Plan(dx11Game, new InstallOptions { OpenRr = true, CrossGpuNr = true, WeightSource = weightSeed, DlssdSource = dlssdGood }, new Settings()); }
                catch (IOException) { blockedDx11Rr = true; }
                Assert(blockedDx11Rr, "DX11 禁止安装 OpenRR");
                bool blockedDx11OpenNr = false;
                try { installer.Plan(dx11Game, new InstallOptions { OptiSource = "opennr", OpenRr = false, CrossGpuNr = true, WeightSource = weightSeed }, new Settings()); }
                catch (IOException) { blockedDx11OpenNr = true; }
                Assert(blockedDx11OpenNr, "DX11 跨卡 NR 拦截 OpenNR 宿主选择");
                var dx11Opt = new InstallOptions { OpenRr = false, CrossGpuNr = true, WeightSource = weightSeed };
                var dx11Plan = installer.Plan(dx11Game, dx11Opt, new Settings());
                installer.Install(dx11Game, dx11Opt, dx11Plan, report);
                Assert(File.Exists(Path.Combine(dx11Game.Root, "dxgi.dll")) &&
                       File.Exists(Path.Combine(dx11Game.Root, "OptiScaler", "plugins", "2radeonnr_dx11.asi")) &&
                       File.Exists(Path.Combine(dx11Game.Root, "2radeonnr_vulkan_worker.dll")) &&
                       File.Exists(Path.Combine(dx11Game.Root, "dlssnr_core.dll")) &&
                       !File.Exists(Path.Combine(dx11Game.Root, "OptiScaler", "plugins", "2radeonnr_vk.asi")) &&
                       !File.Exists(Path.Combine(dx11Game.Root, "OptiScaler", "plugins", "2radeonnr.asi")), "DX11 部署 2radeonnr_dx11.asi + 统一副卡模块且不误装 DX12/Vulkan 插件");
                var dx11Ini = new Ini(File.ReadAllText(Path.Combine(dx11Game.Root, Installer.OptiIni)));
                AssertMenuShortcuts(dx11Ini);
                Assert(dx11Ini.Get("Plugins", "LoadAsiPlugins") == "true" &&
                       dx11Ini.Get("FrameGen", "Enabled") == "false" &&
                       dx11Ini.Get("FrameGen", "FGInput") == "nofg" &&
                       dx11Ini.Get("FrameGen", "FGOutput") == "nofg", "DX11 配置开启 LoadAsiPlugins 且默认 FGInput=nofg");
                Assert(installer.Uninstall(dx11Game, report) == 0 &&
                       !File.Exists(Path.Combine(dx11Game.Root, "OptiScaler", "plugins", "2radeonnr_dx11.asi")) &&
                       !File.Exists(Path.Combine(dx11Game.Root, "2radeonnr_vulkan_worker.dll")), "DX11 卸载彻底清理插件与统一副卡模块");

                // 校验：32 位 PE 程序在 DX11 路线下被明确拦截
                string pe32Dir = Path.Combine(exeRoot, "OldDx11x86");
                Directory.CreateDirectory(pe32Dir);
                string pe32Exe = Path.Combine(pe32Dir, "old32.exe");
                byte[] pe32Stub = new byte[0x80];
                pe32Stub[0] = (byte)'M'; pe32Stub[1] = (byte)'Z';
                pe32Stub[0x3C] = 0x40;
                pe32Stub[0x40] = (byte)'P'; pe32Stub[0x41] = (byte)'E';
                pe32Stub[0x44] = 0x4C; pe32Stub[0x45] = 0x01; // IMAGE_FILE_MACHINE_I386
                File.WriteAllBytes(pe32Exe, pe32Stub);
                Game pe32Game = Game.FromExe(pe32Exe);
                pe32Game.Api = "DX11";
                bool blockedPe32 = false;
                try { installer.Plan(pe32Game, dx11Opt, new Settings()); }
                catch (IOException ex) { blockedPe32 = ex.Message.Contains("32 位"); }
                Assert(blockedPe32, "DX11 路线拦截 32 位 PE 主程序");

                Assert(!package.Files.Any(f => f.Group == "rehost" || f.Group == "rebase" || f.Group == "reopenrr" || f.Group == "reoptiini"), "离线包已彻底移除弃用的 OpenNR 底座");
                Assert(package.Files.Any(f => f.Group == "optipatcher" && f.Target == Installer.OptiPatcherTarget), "离线包附带 OptiPatcher.asi");
                Assert(File.Exists(Path.Combine(packageRoot, "来源目录说明.md")), "离线包附带来源目录说明");
                Assert(package.Files.Any(f => f.Group == "modeltools" && f.Target == "dlssnr_extract_model.exe") &&
                       package.Files.Any(f => f.Group == "modeltools" && f.Target == "dlssnr-int4-weights.exe") &&
                       package.Files.Any(f => f.Group == "modeltools" && f.Target == @"CC_SILVER_AARDWOLD_OPTIMIZED\CC_SILVER_AARDWOLD_OPTIMIZED.delta") &&
                       package.Files.Any(f => f.Group == "modeltools" && f.Target == @"CC_SILVER_AARDWOLD_OPTIMIZED\CC_SILVER_AARDWOLD_OPTIMIZED_RDNA4.delta") &&
                       package.Files.Any(f => f.Group == "modeltools" && f.Target == @"CC_SMALL_FP8_OPTIMIZED\CC_SMALL_FP8_OPTIMIZED.delta") &&
                       package.Files.Any(f => f.Group == "modeltools" && f.Target == @"CC_SMALL_FP8_OPTIMIZED\CC_SMALL_FP8_OPTIMIZED_RDNA4.delta"),
                       "离线包附带 RedOtter 模型转换工具与 RDNA3/RDNA4 差分表");

                Game cleanDx = FakeGame(Path.Combine(exeRoot, "Clean2077", "bin", "x64"), "Cyberpunk2077.exe");
                WeightReport wr3108Small = new Settings { Model = Settings.Small, Level = 3 }.AnalyzeWeights(cleanDx, dlssnr3108);
                WeightReport wr3108Silver = new Settings { Model = Settings.Silver, Level = 3 }.AnalyzeWeights(cleanDx, dlssnr3108);
                WeightReport wr3109Small = new Settings { Model = Settings.Small, Level = 3 }.AnalyzeWeights(cleanDx, dlssnr3109);
                WeightReport wr3109Silver = new Settings { Model = Settings.Silver, Level = 3 }.AnalyzeWeights(cleanDx, dlssnr3109);
                Assert(wr3108Small.SmallRestrictedBy3108 && !wr3108Small.Ready, "310.8.0 权重禁止 Small 模型");
                Assert(!wr3108Silver.SmallRestrictedBy3108 && wr3108Silver.Ready &&
                       wr3108Silver.GeneratedItems.Count == 4 &&
                       wr3108Silver.GeneratedItems.Contains(Settings.Silver + "_RDNA4.bin") &&
                       !wr3108Silver.GeneratedItems.Any(i => i.StartsWith("CC_SMALL")), "310.8.0 权重仅生成 Silver 4 个权重（含 RDNA4）");
                Assert(wr3109Small.DllSupportsSmall && wr3109Small.Ready && wr3109Small.GeneratedItems.Count == 9 &&
                       wr3109Small.GeneratedItems.Contains(Settings.Silver + "_RDNA4.bin") &&
                       wr3109Small.GeneratedItems.Contains(Settings.Small + "_RDNA4.bin"), "310.9.16 权重一并生成 Silver+Small 全部 9 个权重（含 RDNA4）");
                Assert(wr3109Silver.DllSupportsSmall && wr3109Silver.Ready && wr3109Silver.GeneratedItems.Count == 9, "310.9.16 选 Silver 时同样生成全部 9 个权重");

                string silverOnlySeed = Path.Combine(output, "silver-only-seed");
                Directory.CreateDirectory(silverOnlySeed);
                File.WriteAllText(Path.Combine(silverOnlySeed, "CC_SILVER_AARDWOLD.bin"), "silver base");
                Assert(new Settings { Model = "CC_SILVER_AARDWOLD", Level = 0 }.AnalyzeWeights(cleanDx, silverOnlySeed).Ready, "仅含 Silver 基础权重时可装 Silver");
                Assert(!new Settings { Model = Settings.Small, Level = 3 }.AnalyzeWeights(cleanDx, silverOnlySeed).Ready, "仅含 Silver 时拦截 Small");
                WeightReport pkgCacheHit = new Settings { Model = "CC_SILVER_AARDWOLD", Level = 0 }.AnalyzeWeights(cleanDx, null, silverOnlySeed);
                Assert(pkgCacheHit.Ready && pkgCacheHit.UsedPackageCache && pkgCacheHit.DirectImports.ContainsKey("CC_SILVER_AARDWOLD.bin"), "安装器目录留存权重免重复提取");

                byte[] basePayload = { 1, 2, 3, 4 };
                byte[] deltaXor = { 0x10, 0x20, 0x30, 0x40 };
                byte[] layerName = System.Text.Encoding.UTF8.GetBytes("w0");
                string synBase = Path.Combine(output, "syn-base.bin");
                string synDelta = Path.Combine(output, "syn-delta.delta");
                string synOut = Path.Combine(output, "syn-out.bin");
                using (var bw = new BinaryWriter(File.Create(synBase)))
                {
                    bw.Write(System.Text.Encoding.ASCII.GetBytes("NRMODEL1"));
                    bw.Write((uint)1); bw.Write((uint)0);
                    bw.Write((uint)layerName.Length); bw.Write(layerName);
                    bw.Write((ulong)(16 + 4 + layerName.Length + 16)); bw.Write((ulong)basePayload.Length);
                    bw.Write(basePayload);
                }
                using (var bw = new BinaryWriter(File.Create(synDelta)))
                {
                    bw.Write(System.Text.Encoding.ASCII.GetBytes("NRXDIFF1"));
                    bw.Write((uint)1);
                    bw.Write((uint)layerName.Length); bw.Write(layerName);
                    bw.Write((ulong)deltaXor.Length); bw.Write(deltaXor);
                }
                Installer.ApplyDeltaPatch(synBase, synDelta, synOut);
                byte[] patched = File.ReadAllBytes(synOut);
                Assert(patched.Skip(patched.Length - 4).SequenceEqual(new byte[] { 0x11, 0x22, 0x33, 0x44 }), "NRXDIFF1 差分合成校验");

                Assert(package.Files.Any(f => f.Target == @"dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED-ultra\settings.txt") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED-balanced\settings.txt") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED-performance\settings.txt") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\CC_SMALL_FP8_OPTIMIZED-performance\shaders\vit-kv-pool.txt") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\CC_SMALL_FP8_OPTIMIZED-ultra\settings.txt") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\aco\rdna3\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\width128.bin") &&
                       package.Files.Any(f => f.Target == @"dlssnr-amd\aco\rdna3\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\block62.layer0.layer.attn_pos_bias.bin"),
                       "离线包附带 Silver/Small 全档位资产与 RDNA3 实验版偏置");

                var expSettings = new Settings { Model = Settings.Silver, Level = 4 };
                string expMissing = expSettings.MissingWeights(cleanDx);
                Assert(expMissing.Contains("CC_SILVER_AARDWOLD.bin") && expMissing.Contains("CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin"), "Silver 缺权重时完整提示基础与 INT4 权重");

                installer.Install(vk, optOptiOnly, installer.Plan(vk, optOptiOnly, new Settings()), report);
                var legacyIni = new Ini(File.ReadAllText(Path.Combine(vk.Root, Installer.OptiIni)));
                legacyIni.Set("Upscalers", "VulkanUpscaler", "CoGPU Vulkan");
                File.WriteAllText(Path.Combine(vk.Root, Installer.OptiIni), legacyIni.ToString());
                installer.Install(vk, optOptiOnly, installer.Plan(vk, optOptiOnly, new Settings()), report);
                Assert(new Ini(File.ReadAllText(Path.Combine(vk.Root, Installer.OptiIni))).Get("Upscalers", "VulkanUpscaler") == "auto", "切回仅 OptiScaler 清理旧 CoGPU Vulkan 配置");
                Assert(installer.Uninstall(vk, report) == 0, "清理旧配置测试目录");

                string[] oldAsiHashes;
                Assert(package.Legacy.TryGetValue(@"OptiScaler\plugins\cogpu_nr.asi", out oldAsiHashes) && oldAsiHashes.Length > 0, "包内含旧版 cogpu_nr.asi 指纹");
                string legacyAsiPath = Path.Combine(dx.Root, "OptiScaler", "plugins", "cogpu_nr.asi");
                Directory.CreateDirectory(Path.GetDirectoryName(legacyAsiPath));
                File.WriteAllText(legacyAsiPath, "unknown cogpu asi");
                var conflictAsi = installer.Plan(dx, new InstallOptions { OpenRr = true, CrossGpuNr = true, WeightSource = weightSeed, DlssdSource = dlssdGood }, new Settings());
                Assert(conflictAsi.Conflicts.Contains(@"OptiScaler\plugins\cogpu_nr.asi"), "未收录旧 cogpu_nr.asi 拦截冲突防双插件");
                File.Delete(legacyAsiPath);

                string uiData = Path.Combine(output, "ui-custom-test");
                Directory.CreateDirectory(uiData);
                using (var win1 = new SetupWindow(installer, packageRoot, uiData, true))
                {
                    CreateControls(win1);
                    win1.AddCustomGameForTest(Game.FromExe(unknown.Executable));
                    Assert(win1.CustomCountForTest == 1 && win1.GameCountForTest == 1 && win1.CurrentGameForTest != null, "导入任意游戏后添加到列表并选中");
                }
                using (var win2 = new SetupWindow(installer, packageRoot, uiData, true))
                {
                    CreateControls(win2);
                    Assert(win2.CustomCountForTest == 1, "重启窗口自动加载已保存的导入游戏");
                    win2.AddCustomGameForTest(Game.FromExe(unknown.Executable));
                    win2.RemoveSelectedForTest();
                    Assert(win2.CustomCountForTest == 0 && win2.GameCountForTest == 0, "点击移除选中后清理列表与导入持久化记录");
                }
                using (var win3 = new SetupWindow(installer, packageRoot, uiData, true))
                {
                    Assert(win3.CustomCountForTest == 0, "移除导入后重启不再复现");
                }

                // 回归验证：已安装游戏切换代理不被旧记录弹回，不重置组件勾选，且切接口保留自定义代理、支持 winhttp.dll
                string proxyGameDir = Path.Combine(output, "proxy-switch-game");
                Directory.CreateDirectory(proxyGameDir);
                string proxyExe = Path.Combine(proxyGameDir, "ProxySwitch.exe");
                File.WriteAllText(proxyExe, "");
                Game proxyGame = Game.FromExe(proxyExe);
                installer.Install(proxyGame, optOptiOnly, installer.Plan(proxyGame, optOptiOnly, new Settings()), report);
                Assert(File.Exists(Path.Combine(proxyGame.Root, "dxgi.dll")), "初始按默认 dxgi.dll 安装");
                string uiProxyData = Path.Combine(output, "ui-proxy-test");
                Directory.CreateDirectory(uiProxyData);
                using (var winProxy = new SetupWindow(installer, packageRoot, uiProxyData, true))
                {
                    CreateControls(winProxy);
                    winProxy.AddCustomGameForTest(Game.FromExe(proxyExe));
                    Assert(winProxy.SelectedProxyTextForTest == "dxgi.dll", "已安装游戏初始显示已装代理 dxgi.dll");
                    winProxy.OptNrCheckedForTest = true;
                    winProxy.SelectProxyForTest("version.dll");
                    Assert(winProxy.SelectedProxyTextForTest == "version.dll" && winProxy.CurrentGameForTest.Proxy == "version.dll",
                        "已安装游戏切换代理为 version.dll 不被旧记录弹回");
                    Assert(winProxy.OptNrCheckedForTest, "切换代理不重置界面已勾选组件");
                    Assert(winProxy.StatusTextForTest.Contains("version.dll"), "切换代理同步刷新顶部状态栏");

                    Game switchedDx = winProxy.CurrentGameForTest;
                    installer.Install(switchedDx, optOptiOnly, installer.Plan(switchedDx, optOptiOnly, new Settings()), report);
                    Assert(File.Exists(Path.Combine(proxyGame.Root, "version.dll")) && !File.Exists(Path.Combine(proxyGame.Root, "dxgi.dll")),
                        "重装后部署新代理 version.dll 并自动移除旧代理 dxgi.dll");

                    winProxy.SelectRouteForTest(2); // 切到 Vulkan：已有非默认代理 version.dll 应被保留
                    Assert(winProxy.SelectedProxyTextForTest == "version.dll" && winProxy.CurrentGameForTest.Api == "Vulkan" &&
                           winProxy.CurrentGameForTest.Proxy == "version.dll", "切换接口保留用户已自选的非默认代理");

                    winProxy.SelectProxyForTest("winhttp.dll");
                    Game switchedVk = winProxy.CurrentGameForTest;
                    installer.Install(switchedVk, optOptiOnly, installer.Plan(switchedVk, optOptiOnly, new Settings()), report);
                    Assert(File.Exists(Path.Combine(proxyGame.Root, "winhttp.dll")) && !File.Exists(Path.Combine(proxyGame.Root, "version.dll")),
                        "Vulkan 使用 winhttp.dll 代理安装并自动清理旧代理 version.dll");

                    Game reloadedProxy = Game.FromExe(proxyExe);
                    installer.ApplySavedProfile(reloadedProxy);
                    Assert(reloadedProxy.Api == "Vulkan" && reloadedProxy.Proxy == "winhttp.dll", "重读档案保留 Vulkan + winhttp.dll");

                    // 默认代理随接口自动联动（d3d12.dll <-> dxgi.dll）
                    winProxy.SelectProxyForTest("d3d12.dll");
                    winProxy.SelectRouteForTest(0);
                    Assert(winProxy.SelectedProxyTextForTest == "dxgi.dll", "默认代理 d3d12.dll 切回 DX12 时自动联动为 dxgi.dll");
                    winProxy.SelectRouteForTest(2);
                    Assert(winProxy.SelectedProxyTextForTest == "d3d12.dll", "默认代理 dxgi.dll 切到 Vulkan 时自动联动为 d3d12.dll");
                }
                Assert(installer.Uninstall(Game.FromExe(proxyExe), report) == 0 && !File.Exists(Path.Combine(proxyGame.Root, "winhttp.dll")),
                    "卸载清理 winhttp.dll 代理");

                // 回归验证：接管旧代理（record.Proxy 为空）时 ApplySavedProfile 能从已接管文件推断代理名
                Payload hostPayload = package.Files.Single(f => f.Group == "host");
                File.Copy(Path.Combine(packageRoot, hostPayload.Source), Path.Combine(proxyGame.Root, "version.dll"));
                Preview adoptedProxyPlan = installer.AdoptPreview(Game.FromExe(proxyExe));
                Assert(adoptedProxyPlan.Legacy.ContainsKey("version.dll"), "接管识别旧版 version.dll 代理");
                installer.Adopt(Game.FromExe(proxyExe), adoptedProxyPlan);
                Game inferredProxy = Game.FromExe(proxyExe);
                installer.ApplySavedProfile(inferredProxy);
                Assert(inferredProxy.Proxy == "version.dll", "ApplySavedProfile 从接管记录自动推断 version.dll");
                Assert(installer.Uninstall(inferredProxy, report) == 0 && !File.Exists(Path.Combine(proxyGame.Root, "version.dll")),
                    "卸载清理接管的 version.dll 代理");

                VerifyOtaMinVersionGate(output, log);
                VerifyAnCompatHints(output, installer, log);

                CaptureLayout(installer, packageRoot, output, unknown, 960, 660, 1F, "layout-normal");
                CaptureLayout(installer, packageRoot, output, vk, 738, 488, 1F, "layout-compact");
                CaptureLayout(installer, packageRoot, output, vk, 1120, 810, 1.5F, "layout-150");
                log.Add("三种窗口布局完成边界与重叠检查。150% 为控件缩放模拟。");
                log.Add("PASS");
                File.WriteAllLines(Path.Combine(output, "result.txt"), log);
                return 0;
            }
            catch (Exception ex)
            {
                log.Add(ex.ToString());
                File.WriteAllLines(Path.Combine(output, "result.txt"), log);
                return 1;
            }
        }

        internal static void VerifyDlssd(Installer installer, Game game, string fixtures, string good, string nr, Action<string> report)
        {
            string file = "nvngx_dlssd.dll";
            string root = Path.Combine(game.Root, file);
            string sl = Path.Combine(game.Root, "streamline", file);
            string v7 = Path.Combine(fixtures, "310.7.128", file);
            string v9 = Path.Combine(fixtures, "310.9.0", file);
            string bad = Path.Combine(fixtures, "broken", file);
            byte[] original = File.ReadAllBytes(root);
            MakeVersionDll(v7, "310.7.128.0");
            MakeVersionDll(v9, "310.9.0.0");
            Directory.CreateDirectory(Path.GetDirectoryName(bad));
            File.WriteAllText(bad, "broken");
            Assert(!DlssdReport.Inspect(game, v7, false).Ready && !DlssdReport.Inspect(game, v9, false).Ready, "OtterRR 拒绝 310.7.128 / 310.9.0");
            var plan = installer.Plan(game, new InstallOptions { OptiSource = "redotter", OpenRr = true,
                CrossGpuNr = false, DlssdSource = good }, new Settings());
            Assert(Paths.Same(plan.DlssdPath, good) && plan.DlssdHash == Paths.Hash(good), "指定光线重建文件");
            report(plan.DlssdPath + " SHA256 " + plan.DlssdHash);
            foreach (string path in new[] { bad, nr, Path.Combine(fixtures, "missing", file), root })
                Assert(!DlssdReport.Inspect(game, path, false).Ready, "拒绝损坏、错误类型、缺失和旧模型");
            Directory.CreateDirectory(Path.GetDirectoryName(sl));
            File.Copy(v7, sl);
            try
            {
                Assert(DlssdReport.Inspect(game, null, false).SourcePath == null, "不搜索 streamline 旧版本");
                File.Copy(good, root, true);
                Assert(DlssdReport.Inspect(game, null, false).SourcePath == root, "合格的根目录优先");
                Assert(!DlssdReport.Inspect(game, bad, false).Ready, "显式选择损坏文件不静默回退");
            }
            finally { File.WriteAllBytes(root, original); File.Delete(sl); }
        }

        static void MakeVersionDll(string path, string version)
        {
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            using (var provider = new Microsoft.CSharp.CSharpCodeProvider())
            {
                var cp = new System.CodeDom.Compiler.CompilerParameters { OutputAssembly = path, GenerateExecutable = false };
                var res = provider.CompileAssemblyFromSource(cp, "[assembly: System.Reflection.AssemblyFileVersion(\"" + version + "\")]");
                if (res.Errors.HasErrors) throw new InvalidOperationException(res.Errors[0].ErrorText);
            }
        }

        static Game FakeGame(string folder, string exe)
        {
            Directory.CreateDirectory(folder);
            string path = Path.Combine(folder, exe);
            File.WriteAllText(path, "scratch fixture");
            return Game.FromExe(path);
        }

        static void CaptureLayout(Installer installer, string root, string output, Game game, int width, int height,
            float scale, string name)
        {
            using (var form = new SetupWindow(installer, root, output, true))
            {
                form.SetVerificationGame(game);
                if (scale != 1) form.Scale(new SizeF(scale, scale));
                form.ClientSize = new Size(width, height);
                CreateControls(form);
                form.PerformLayout();
                using (var bitmap = new Bitmap(form.Width, form.Height))
                {
                    form.DrawToBitmap(bitmap, new Rectangle(Point.Empty, bitmap.Size));
                    bitmap.Save(Path.Combine(output, name + ".png"));
                }
                VerifySiblingBounds(form, name);
            }
        }

        static void CreateControls(Control parent)
        {
            var handle = parent.Handle;
            foreach (Control child in parent.Controls) CreateControls(child);
        }

        static void VerifySiblingBounds(Control parent, string layout)
        {
            var controls = parent.Controls.Cast<Control>().Where(c => c.Visible && c.Width > 0 && c.Height > 0).ToArray();
            for (int i = 0; i < controls.Length; i++)
            {
                Control control = controls[i];
                if (!(parent is Panel) || !((Panel)parent).AutoScroll)
                {
                    Assert(control.Left >= 0 && control.Right <= parent.ClientSize.Width + 2,
                           layout + " 横向边界 " + control.GetType().Name + " " + control.Text);
                    Assert(control.Top >= 0 && control.Bottom <= parent.ClientSize.Height + 2,
                           layout + " 纵向边界 " + control.GetType().Name + " " + control.Text);
                }
                for (int j = i + 1; j < controls.Length; j++)
                {
                    Rectangle overlap = Rectangle.Intersect(control.Bounds, controls[j].Bounds);
                    Assert(overlap.Width <= 1 || overlap.Height <= 1,
                           layout + " 重叠 " + control.Text + " / " + controls[j].Text);
                }
                VerifySiblingBounds(control, layout);
            }
        }

        static void AssertMenuShortcuts(Ini ini)
        {
            Assert(ini.Get("Menu", "ShortcutKey") == "auto" &&
                   ini.Get("Menu", "FpsShortcutKey") == "-1" &&
                   ini.Get("Menu", "FpsCycleShortcutKey") == "-1" &&
                   ini.Get("Menu", "FGShortcutKey") == "-1", "OptiScaler 默认仅保留菜单快捷键");
        }

        static void VerifyOtaMinVersionGate(string sandbox, List<string> log)
        {
            string otaDir = Path.Combine(sandbox, "ota-min-gate");
            string appLow = Path.Combine(otaDir, "app-low");
            string appOk = Path.Combine(otaDir, "app-ok");
            string appFull = Path.Combine(otaDir, "app-full");
            string zips = Path.Combine(otaDir, "zips");
            Directory.CreateDirectory(zips);

            Action<string, string, int> seedApp = (dir, ver, code) =>
            {
                Directory.CreateDirectory(dir);
                File.WriteAllText(Path.Combine(dir, "2RadeonNR-Installer.exe"), "old-exe-" + ver);
                File.WriteAllText(Path.Combine(dir, "2RadeonNR-Installer.exe.config"), "<configuration/>");
                File.WriteAllText(Path.Combine(dir, "payload.json"), "{}");
                File.WriteAllText(Path.Combine(dir, "base_info_part1.json"), "{\"Part\":1,\"BaseVersion\":\"1.0\"}");
                File.WriteAllText(Path.Combine(dir, "base_info_part2.json"), "{\"Part\":2,\"BaseVersion\":\"1.0\"}");
                File.WriteAllText(Path.Combine(dir, "base_info_part3.json"), "{\"Part\":3,\"BaseVersion\":\"1.0\"}");
                var inv = new HotUpdate.Inventory {
                    SchemaVersion = 2, Part = 0, AppVersion = ver, AppVersionCode = code,
                    MinBaseVersion = new Dictionary<string, string> { { "1", "1.0" }, { "2", "1.0" }, { "3", "1.0" } },
                    Parts = new Dictionary<string, Dictionary<string, string>> {
                        { "0", new Dictionary<string, string> {
                            { "2RadeonNR-Installer.exe", Paths.Hash(Path.Combine(dir, "2RadeonNR-Installer.exe")) },
                            { "2RadeonNR-Installer.exe.config", Paths.Hash(Path.Combine(dir, "2RadeonNR-Installer.exe.config")) },
                            { "payload.json", Paths.Hash(Path.Combine(dir, "payload.json")) }
                        } },
                        { "1", new Dictionary<string, string> { { "base_info_part1.json", Paths.Hash(Path.Combine(dir, "base_info_part1.json")) } } },
                        { "2", new Dictionary<string, string> { { "base_info_part2.json", Paths.Hash(Path.Combine(dir, "base_info_part2.json")) } } },
                        { "3", new Dictionary<string, string> { { "base_info_part3.json", Paths.Hash(Path.Combine(dir, "base_info_part3.json")) } } }
                    }
                };
                File.WriteAllText(Path.Combine(dir, "part_manifest.json"), Json.Write(inv));
            };

            seedApp(appLow, "1.2.0", 120);
            seedApp(appOk, "1.2.1", 121);
            seedApp(appFull, "1.2.0", 120);

            string srcNew = Path.Combine(otaDir, "new-src");
            Directory.CreateDirectory(srcNew);
            File.WriteAllText(Path.Combine(srcNew, "2RadeonNR-Installer.exe"), "new-exe-1.2.2");
            File.WriteAllText(Path.Combine(srcNew, "2RadeonNR-Installer.exe.config"), "<configuration/>");
            File.WriteAllText(Path.Combine(srcNew, "payload.json"), "{}");
            File.WriteAllText(Path.Combine(srcNew, "base_info_part1.json"), "{\"Part\":1,\"BaseVersion\":\"1.0\"}");
            File.WriteAllText(Path.Combine(srcNew, "base_info_part2.json"), "{\"Part\":2,\"BaseVersion\":\"1.0\"}");
            File.WriteAllText(Path.Combine(srcNew, "base_info_part3.json"), "{\"Part\":3,\"BaseVersion\":\"1.0\"}");
            var newInv = new HotUpdate.Inventory {
                SchemaVersion = 2, Part = 0, AppVersion = "1.2.2", AppVersionCode = 122,
                MinAppVersionCode = 121, MinAppVersion = "1.2.1",
                MinBaseVersion = new Dictionary<string, string> { { "1", "1.0" }, { "2", "1.0" }, { "3", "1.0" } },
                Parts = new Dictionary<string, Dictionary<string, string>> {
                    { "0", new Dictionary<string, string> {
                        { "2RadeonNR-Installer.exe", Paths.Hash(Path.Combine(srcNew, "2RadeonNR-Installer.exe")) },
                        { "2RadeonNR-Installer.exe.config", Paths.Hash(Path.Combine(srcNew, "2RadeonNR-Installer.exe.config")) },
                        { "payload.json", Paths.Hash(Path.Combine(srcNew, "payload.json")) }
                    } },
                    { "1", new Dictionary<string, string> { { "base_info_part1.json", Paths.Hash(Path.Combine(srcNew, "base_info_part1.json")) } } },
                    { "2", new Dictionary<string, string> { { "base_info_part2.json", Paths.Hash(Path.Combine(srcNew, "base_info_part2.json")) } } },
                    { "3", new Dictionary<string, string> { { "base_info_part3.json", Paths.Hash(Path.Combine(srcNew, "base_info_part3.json")) } } }
                }
            };
            File.WriteAllText(Path.Combine(srcNew, "part_manifest.json"), Json.Write(newInv));

            string part0Zip = Path.Combine(zips, "part0.zip");
            using (var z = System.IO.Compression.ZipFile.Open(part0Zip, System.IO.Compression.ZipArchiveMode.Create))
            {
                foreach (string f in new[] { "part_manifest.json", "2RadeonNR-Installer.exe", "2RadeonNR-Installer.exe.config", "payload.json" })
                    System.IO.Compression.ZipFileExtensions.CreateEntryFromFile(z, Path.Combine(srcNew, f), f);
            }
            string fullZip = Path.Combine(zips, "full.zip");
            using (var z = System.IO.Compression.ZipFile.Open(fullZip, System.IO.Compression.ZipArchiveMode.Create))
            {
                foreach (string f in new[] { "part_manifest.json", "2RadeonNR-Installer.exe", "2RadeonNR-Installer.exe.config", "payload.json",
                    "base_info_part1.json", "base_info_part2.json", "base_info_part3.json" })
                    System.IO.Compression.ZipFileExtensions.CreateEntryFromFile(z, Path.Combine(srcNew, f), f);
            }

            // 1. 低于 MinAppVersionCode 时精准弹窗文案拦截
            string blockedMsg = null;
            try { HotUpdate.Apply(appLow, new[] { part0Zip }); }
            catch (IOException ex) { blockedMsg = ex.Message; }
            Assert(blockedMsg == "当前安装器版本（1.2.0）过旧，不适用于此热更新包。请备齐 1.2.0 到 1.2.2 的所有热更新包，或者直接下载 1.2.2 的完整包。",
                "OTA 低于最低版本门槛精准拦截并输出固定提示文案");

            // 2. 达到 MinAppVersionCode 时正常热更新放行
            string okMsg = HotUpdate.Apply(appOk, new[] { part0Zip });
            Assert(okMsg.Contains("已更新至 1.2.2") && File.ReadAllText(Path.Combine(appOk, "2RadeonNR-Installer.exe")) == "new-exe-1.2.2",
                "OTA 达到最低版本门槛正常放行更新");

            // 3. 完整包直装跳过前置版本门槛正常放行
            string fullMsg = HotUpdate.Apply(appFull, new[] { fullZip });
            Assert(fullMsg.Contains("已更新至 1.2.2") && File.ReadAllText(Path.Combine(appFull, "2RadeonNR-Installer.exe")) == "new-exe-1.2.2",
                "OTA 完整包直装不受前置版本门槛拦截");

            // 4. 单包文件级增量补丁包（hotupdate_patch.json）：版本拦截、本地篡改拦截、跨分包增量更新+删旧文件、缺选装路线跳过
            string patchBase = Path.Combine(otaDir, "patch-base-123");
            string patchNoRe = Path.Combine(otaDir, "patch-base-nore");
            string patchOld = Path.Combine(otaDir, "patch-base-122");
            string patchDirty = Path.Combine(otaDir, "patch-base-dirty");
            Action<string, string, int, bool> seedPatchApp = (dir, ver, code, includeRe) =>
            {
                Directory.CreateDirectory(Path.Combine(dir, "payload", "shared"));
                Directory.CreateDirectory(Path.Combine(dir, "payload", "re"));
                File.WriteAllText(Path.Combine(dir, "2RadeonNR-Installer.exe"), "exe-" + ver);
                File.WriteAllText(Path.Combine(dir, "2RadeonNR-Installer.exe.config"), "<configuration/>");
                File.WriteAllText(Path.Combine(dir, "payload.json"), "{\"v\":\"" + ver + "\"}");
                File.WriteAllText(Path.Combine(dir, "payload", "shared", "keep.bin"), "unchanged-shared-data");
                File.WriteAllText(Path.Combine(dir, "payload", "shared", "update.bin"), "old-shared-data");
                File.WriteAllText(Path.Combine(dir, "payload", "shared", "obsolete.bin"), "obsolete-data");
                File.WriteAllText(Path.Combine(dir, "base_info_part1.json"), "{\"Part\":1,\"BaseVersion\":\"20270102.1\"}");
                File.WriteAllText(Path.Combine(dir, "base_info_part2.json"), "{\"Part\":2,\"BaseVersion\":\"20270102.1\"}");
                if (includeRe)
                {
                    File.WriteAllText(Path.Combine(dir, "base_info_part3.json"), "{\"Part\":3,\"BaseVersion\":\"20261230.1\"}");
                    File.WriteAllText(Path.Combine(dir, "payload", "re", "re.dll"), "re-old");
                }
                var parts = new Dictionary<string, Dictionary<string, string>> {
                    { "0", new Dictionary<string, string> {
                        { "2RadeonNR-Installer.exe", Paths.Hash(Path.Combine(dir, "2RadeonNR-Installer.exe")) },
                        { "2RadeonNR-Installer.exe.config", Paths.Hash(Path.Combine(dir, "2RadeonNR-Installer.exe.config")) },
                        { "payload.json", Paths.Hash(Path.Combine(dir, "payload.json")) }
                    } },
                    { "1", new Dictionary<string, string> {
                        { "base_info_part1.json", Paths.Hash(Path.Combine(dir, "base_info_part1.json")) },
                        { @"payload\shared\keep.bin", Paths.Hash(Path.Combine(dir, "payload", "shared", "keep.bin")) },
                        { @"payload\shared\update.bin", Paths.Hash(Path.Combine(dir, "payload", "shared", "update.bin")) },
                        { @"payload\shared\obsolete.bin", Paths.Hash(Path.Combine(dir, "payload", "shared", "obsolete.bin")) }
                    } },
                    { "2", new Dictionary<string, string> {
                        { "base_info_part2.json", Paths.Hash(Path.Combine(dir, "base_info_part2.json")) }
                    } },
                    { "3", new Dictionary<string, string> {
                        { "base_info_part3.json", includeRe ? Paths.Hash(Path.Combine(dir, "base_info_part3.json")) : "0000" },
                        { @"payload\re\re.dll", includeRe ? Paths.Hash(Path.Combine(dir, "payload", "re", "re.dll")) : "0000" }
                    } }
                };
                var inv = new HotUpdate.Inventory {
                    SchemaVersion = 2, Part = 0, AppVersion = ver, AppVersionCode = code,
                    MinBaseVersion = new Dictionary<string, string> { { "1", "20270102.1" }, { "2", "20270102.1" }, { "3", "20261230.1" } },
                    Parts = parts
                };
                File.WriteAllText(Path.Combine(dir, "part_manifest.json"), Json.Write(inv));
            };

            seedPatchApp(patchBase, "1.2.3", 12003, true);
            seedPatchApp(patchNoRe, "1.2.3", 12003, false);
            seedPatchApp(patchOld, "1.2.2", 12002, true);
            seedPatchApp(patchDirty, "1.2.3", 12003, true);
            File.WriteAllText(Path.Combine(patchDirty, "payload", "shared", "keep.bin"), "tampered!");

            string patchSrc = Path.Combine(otaDir, "patch-src-124");
            Directory.CreateDirectory(Path.Combine(patchSrc, "payload", "shared"));
            Directory.CreateDirectory(Path.Combine(patchSrc, "payload", "re"));
            File.WriteAllText(Path.Combine(patchSrc, "2RadeonNR-Installer.exe"), "exe-1.2.4");
            File.WriteAllText(Path.Combine(patchSrc, "payload.json"), "{\"v\":\"1.2.4\"}");
            File.WriteAllText(Path.Combine(patchSrc, "payload", "shared", "update.bin"), "new-shared-data-124");
            File.WriteAllText(Path.Combine(patchSrc, "payload", "shared", "added.bin"), "added-data-124");
            File.WriteAllText(Path.Combine(patchSrc, "payload", "re", "re.dll"), "re-new-124");
            File.WriteAllText(Path.Combine(patchSrc, "base_info_part1.json"), "{\"Part\":1,\"BaseVersion\":\"20270103.1\"}");
            File.WriteAllText(Path.Combine(patchSrc, "base_info_part3.json"), "{\"Part\":3,\"BaseVersion\":\"20270103.1\"}");

            var inv124 = new HotUpdate.Inventory {
                SchemaVersion = 2, Part = 0, AppVersion = "1.2.4", AppVersionCode = 12004,
                MinAppVersion = "1.2.3", MinAppVersionCode = 12003,
                MinBaseVersion = new Dictionary<string, string> { { "1", "20270103.1" }, { "2", "20270102.1" }, { "3", "20270103.1" } },
                Parts = new Dictionary<string, Dictionary<string, string>> {
                    { "0", new Dictionary<string, string> {
                        { "2RadeonNR-Installer.exe", Paths.Hash(Path.Combine(patchSrc, "2RadeonNR-Installer.exe")) },
                        { "2RadeonNR-Installer.exe.config", Paths.Hash(Path.Combine(patchBase, "2RadeonNR-Installer.exe.config")) },
                        { "payload.json", Paths.Hash(Path.Combine(patchSrc, "payload.json")) }
                    } },
                    { "1", new Dictionary<string, string> {
                        { "base_info_part1.json", Paths.Hash(Path.Combine(patchSrc, "base_info_part1.json")) },
                        { @"payload\shared\keep.bin", Paths.Hash(Path.Combine(patchBase, "payload", "shared", "keep.bin")) },
                        { @"payload\shared\update.bin", Paths.Hash(Path.Combine(patchSrc, "payload", "shared", "update.bin")) },
                        { @"payload\shared\added.bin", Paths.Hash(Path.Combine(patchSrc, "payload", "shared", "added.bin")) }
                    } },
                    { "2", new Dictionary<string, string> {
                        { "base_info_part2.json", Paths.Hash(Path.Combine(patchBase, "base_info_part2.json")) }
                    } },
                    { "3", new Dictionary<string, string> {
                        { "base_info_part3.json", Paths.Hash(Path.Combine(patchSrc, "base_info_part3.json")) },
                        { @"payload\re\re.dll", Paths.Hash(Path.Combine(patchSrc, "payload", "re", "re.dll")) }
                    } }
                }
            };
            File.WriteAllText(Path.Combine(patchSrc, "part_manifest.json"), Json.Write(inv124));
            var pm124 = new HotUpdate.PatchManifest {
                SchemaVersion = 1, FromAppVersion = "1.2.3", FromAppVersionCode = 12003,
                ToAppVersion = "1.2.4", ToAppVersionCode = 12004,
                RemovedFiles = new[] { @"payload\shared\obsolete.bin" }
            };
            File.WriteAllText(Path.Combine(patchSrc, "hotupdate_patch.json"), Json.Write(pm124));

            string deltaZip = Path.Combine(zips, "2RadeonNR-HotUpdate-1.2.3-to-1.2.4.zip");
            using (var z = System.IO.Compression.ZipFile.Open(deltaZip, System.IO.Compression.ZipArchiveMode.Create))
            {
                // Intentionally omit unchanged keep.bin, exe.config, base_info_part2.json
                foreach (string rel in new[] {
                    "hotupdate_patch.json", "part_manifest.json", "2RadeonNR-Installer.exe", "payload.json",
                    "base_info_part1.json", @"payload\shared\update.bin", @"payload\shared\added.bin",
                    "base_info_part3.json", @"payload\re\re.dll" })
                    System.IO.Compression.ZipFileExtensions.CreateEntryFromFile(z, Path.Combine(patchSrc, rel), rel.Replace('\\', '/'));
            }

            string patchOldErr = null;
            try { HotUpdate.Apply(patchOld, new[] { deltaZip }); }
            catch (IOException ex) { patchOldErr = ex.Message; }
            Assert(patchOldErr == "当前安装器版本（1.2.2）过旧，不适用于此热更新包。请备齐 1.2.2 到 1.2.4 的所有热更新包，或者直接下载 1.2.4 的完整包。",
                "增量补丁包拦截低于 FromAppVersionCode 的旧安装器");

            bool dirtyBlocked = false;
            try { HotUpdate.Apply(patchDirty, new[] { deltaZip }); }
            catch (IOException ex) { dirtyBlocked = ex.Message.Contains("基线不一致"); }
            Assert(dirtyBlocked && File.ReadAllText(Path.Combine(patchDirty, "2RadeonNR-Installer.exe")) == "exe-1.2.3",
                "增量补丁包拦截本地未改动文件被篡改且不破坏原目录");

            string patchOkMsg = HotUpdate.Apply(patchBase, new[] { deltaZip });
            Assert(patchOkMsg.Contains("已更新至 1.2.4") &&
                   File.ReadAllText(Path.Combine(patchBase, "2RadeonNR-Installer.exe")) == "exe-1.2.4" &&
                   File.ReadAllText(Path.Combine(patchBase, "payload", "shared", "keep.bin")) == "unchanged-shared-data" &&
                   File.ReadAllText(Path.Combine(patchBase, "payload", "shared", "update.bin")) == "new-shared-data-124" &&
                   File.ReadAllText(Path.Combine(patchBase, "payload", "shared", "added.bin")) == "added-data-124" &&
                   File.ReadAllText(Path.Combine(patchBase, "payload", "re", "re.dll")) == "re-new-124" &&
                   !File.Exists(Path.Combine(patchBase, "payload", "shared", "obsolete.bin")) &&
                   !File.Exists(Path.Combine(patchBase, "hotupdate_patch.json")),
                "单包文件级增量热更新正确覆盖变更文件、保留未改动文件、清理废弃文件");

            string patchNoReMsg = HotUpdate.Apply(patchNoRe, new[] { deltaZip });
            Assert(patchNoReMsg.Contains("已更新至 1.2.4") &&
                   File.ReadAllText(Path.Combine(patchNoRe, "payload", "shared", "update.bin")) == "new-shared-data-124" &&
                   File.Exists(Path.Combine(patchNoRe, "payload", "re", "re.dll")),
                "单包增量补丁在缺选装路线目录也能平滑更新");

            log.Add("OTA MinAppVersionCode 与单包文件级增量补丁离线用例全部通过。");
        }

        static void VerifyAnCompatHints(string sandbox, Installer installer, List<string> log)
        {
            string anDir = Path.Combine(sandbox, "an-compat");
            string cpDir = Path.Combine(anDir, "cp2077");
            string w3Dir = Path.Combine(anDir, "witcher3");
            Directory.CreateDirectory(cpDir);
            Directory.CreateDirectory(w3Dir);
            string cpExe = Path.Combine(cpDir, "Cyberpunk2077.exe");
            string w3Exe = Path.Combine(w3Dir, "witcher3.exe");
            File.WriteAllText(cpExe, "stub");
            File.WriteAllText(w3Exe, "stub");

            Game cpGame = Game.FromExe(cpExe);
            Game w3Game = Game.FromExe(w3Exe);
            var hwAn = new Hardware { Detected = true, Adapters = 2, Radeon = 1, Nvidia = 1 };
            var hwAa = new Hardware { Detected = true, Adapters = 2, Radeon = 2, Nvidia = 0 };

            // 1. A+N 普通游戏：仅显示通用提示
            AnCompatNotice gen = AnCompatAdvisor.Evaluate(hwAn, AnGpuRole.AmdRenderNvidiaOutput, cpGame, true);
            Assert(gen.Level == AnCompatLevel.General && gen.Body == AnCompatAdvisor.GeneralText,
                "A+N 普通游戏仅显示通用提示");

            // 2. A+N 《巫师三》：仅显示重点提示（含超分影响说明）
            AnCompatNotice w3 = AnCompatAdvisor.Evaluate(hwAn, AnGpuRole.AmdRenderNvidiaOutput, w3Game, true);
            Assert(w3.Level == AnCompatLevel.Witcher3 && w3.Body == AnCompatAdvisor.Witcher3Text,
                "A+N 《巫师三》显示重点提示并替代通用提示");

            // 3. A+A 与 N+A 反向组合：不显示提示
            Assert(AnCompatAdvisor.Evaluate(hwAa, AnGpuRole.AmdRenderNvidiaOutput, w3Game, true).Level == AnCompatLevel.None,
                "A+A 组合不显示 A+N 提示");
            Assert(AnCompatAdvisor.Evaluate(hwAn, AnGpuRole.NvidiaRenderAmdOutput, w3Game, true).Level == AnCompatLevel.None,
                "N+A 反向组合不显示 A+N 提示");

            // 4. 先正常安装含 OptiPatcher，再模拟用户手动关闭 FakeNVAPI，核对提示状态与升级保留
            Action<string> noop = _ => { };
            var optInitial = new InstallOptions { OptiSource = "redotter", OptiPatcher = true, DisableFakeNvapi = false };
            installer.Install(w3Game, optInitial, installer.Plan(w3Game, optInitial, new Settings()), noop);
            string w3IniPath = Path.Combine(w3Dir, "OptiScaler.ini");
            var w3IniEdit = new Ini(File.ReadAllText(w3IniPath));
            w3IniEdit.Set("fakenvapi", "UseFakenvapi", "false");
            File.WriteAllText(w3IniPath, w3IniEdit.ToString());

            AnCompatNotice w3Existing = AnCompatAdvisor.Evaluate(hwAn, AnGpuRole.AmdRenderNvidiaOutput, w3Game, false);
            Assert(w3Existing.HasExistingOptiPatcher && w3Existing.StateLine.Contains("false（已关闭") &&
                   w3Existing.StateLine.Contains("不会删除已有插件"),
                "A+N 提示准确显示已有 FakeNVAPI 关闭状态与旧 OptiPatcher 说明");

            var optKeep = new InstallOptions { OptiSource = "redotter", OptiPatcher = false, DisableFakeNvapi = false };
            installer.Install(w3Game, optKeep, installer.Plan(w3Game, optKeep, new Settings()), noop);
            var iniAfter = new Ini(File.ReadAllText(w3IniPath));
            Assert(string.Equals(iniAfter.Get("fakenvapi", "UseFakenvapi"), "false", StringComparison.OrdinalIgnoreCase),
                "默认升级保留用户已有 UseFakenvapi=false 显式配置");

            var optDisable = new InstallOptions { OptiSource = "redotter", OptiPatcher = false, DisableFakeNvapi = true };
            installer.Install(cpGame, optDisable, installer.Plan(cpGame, optDisable, new Settings()), noop);
            var cpIniAfter = new Ini(File.ReadAllText(Path.Combine(cpDir, "OptiScaler.ini")));
            Assert(string.Equals(cpIniAfter.Get("fakenvapi", "UseFakenvapi"), "false", StringComparison.OrdinalIgnoreCase),
                "显式勾选关闭 FakeNVAPI 时正确写入 UseFakenvapi=false");

            installer.Uninstall(w3Game, noop);
            installer.Uninstall(cpGame, noop);
            log.Add("A+N 分级兼容性提示与升级保留配置验证通过。");
        }

        static void Assert(bool condition, string name)
        {
            if (!condition) throw new InvalidOperationException("未通过：" + name);
        }
    }
}
