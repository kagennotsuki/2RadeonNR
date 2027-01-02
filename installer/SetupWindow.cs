using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace RadeonInstaller
{
    static class Program
    {
        internal static string RestartPath;
        [STAThread]
        static int Main(string[] args)
        {
            AppContext.SetSwitch("Switch.System.IO.UseLegacyPathHandling", false);
            AppContext.SetSwitch("Switch.System.IO.BlockLongPaths", false);
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            if (args.Length == 2 && args[0] == "--verify")
                return Verification.Run(AppDomain.CurrentDomain.BaseDirectory, args[1]);
            if (args.Length == 2 && args[0] == "--verify-fast")
                return Verification.RunFast(AppDomain.CurrentDomain.BaseDirectory, args[1]);
            using (var app = new Mutex(false, @"Local\2RadeonNR.Installer"))
            {
                bool locked;
                try { locked = app.WaitOne(0); }
                catch (AbandonedMutexException) { locked = true; }
                if (!locked)
                {
                    MessageBox.Show("安装器已经打开。", "2RadeonNR");
                    return 1;
                }
                try
                {
                    string root = AppDomain.CurrentDomain.BaseDirectory;
                    string data = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                               "2RadeonNR", "Installer");
                    var installer = new Installer(root, Path.Combine(data, "records"));
                    Application.Run(new SetupWindow(installer, root, data));
                }
                catch (Exception ex) { MessageBox.Show(ex.Message, "2RadeonNR", MessageBoxButtons.OK, MessageBoxIcon.Error); return 1; }
                finally { app.ReleaseMutex(); }
            }
            if (RestartPath != null)
            {
                try { Process.Start(new ProcessStartInfo(RestartPath) { WorkingDirectory = Path.GetDirectoryName(RestartPath), UseShellExecute = false }); }
                catch (Exception e) { MessageBox.Show("请手动打开新版安装器。\n" + e.Message, "热更新"); }
            }
            return 0;
        }
    }

    sealed class SetupWindow : Form
    {
        readonly Installer installer;
        readonly string root;
        readonly string data;
        readonly string customFile;
        readonly ListBox games = new ListBox { Dock = DockStyle.Fill, IntegralHeight = false, AccessibleName = "游戏" };
        readonly TextBox location = new TextBox { ReadOnly = true, Dock = DockStyle.Fill, AccessibleName = "游戏程序路径" };
        readonly Label status = LabelText("正在扫描游戏…");
        readonly Label weights = LabelText("");
        readonly Label credits = LabelText(
            "组件来源、作者与仓库：\r\n" +
            "• 2RadeonNR 与本安装器：kagennotsuki（https://github.com/kagennotsuki/2RadeonNR · GPL-3.0）\r\n" +
            "• 跨卡 NR 核心上游：mochizuki0323 / DLSSNR-AMD 0.1.1-alpha-hotfix（MIT）+ TheAutomatic m9/m4 指定修改（特别许可纳入 GPL-3.0）\r\n" +
            "• 相机滤镜上游：D-PhoebeFOX / CameraFilters v4.1.2（https://github.com/D-PhoebeFOX/CameraFilters · MIT）\r\n" +
            "• XeFG 帧生成加速与发牌器参考：FakeMichau / dlssg-to-xefg · Coldwood1026 / OptiScalerDp4aUnlock（均 GPL-3.0）\r\n" +
            "• N 卡副卡转发器参考：janblade / OptiScaler-F5-DLSSNR-Multipass（GPL-3.0；离线包不含 NVIDIA 专有 DLL 与 CC_*.bin）\r\n" +
            "• 全路线统一宿主（修改版 OptiScaler GPL-3.0 + 独立 OtterRR）与权重工具：RedOtter / TheAutomatic（独立 PolyForm 组件按原许可）\r\n" +
            "• 许可与无担保：GPL-3.0 组件按 GPLv3 自由使用/修改/分发且不附担保；对应源码见同发布页与 Sources/Licenses 说明\r\n" +
            "• 来源与防倒卖标注：TheAutomatic 贡献部分官方版本完全免费，作者反对收费倒卖，收费买到请退款（不限制 GPL-3.0 权利）\r\n" +
            "• RE 引擎插件加载框架（REFramework）：praydog（MIT；旧 OpenNR 0.7.2 底座已弃用）"
        );
        readonly ComboBox gameRoute = Combo("游戏接口");
        readonly ComboBox proxySelect = Combo("代理 DLL");
        readonly ComboBox optiSource = Combo("OptiScaler 版本");
        readonly ComboBox model;
        readonly ComboBox level = Combo("默认档位");
        readonly CheckBox optOpti = new CheckBox { Text = "OptiScaler（必选基础）", Checked = true, Enabled = false, AutoSize = true, Margin = new Padding(0, 3, 10, 3) };
        readonly CheckBox optPatcher = new CheckBox { Text = "安装 OptiPatcher", Checked = true, AutoSize = true, Margin = new Padding(0, 3, 10, 3) };
        readonly CheckBox optOpenRr = new CheckBox { Text = "安装 OpenRR", Checked = true, AutoSize = true, Margin = new Padding(0, 3, 10, 3) };
        readonly CheckBox optNr = new CheckBox { Text = "安装 跨卡 NR", Checked = true, AutoSize = true, Margin = new Padding(0, 3, 10, 3) };
        readonly CheckBox optNvBackend = new CheckBox { Text = "同时安装 N 卡副卡后端（实验）", Checked = false, AutoSize = true, Margin = new Padding(0, 3, 0, 3) };
        readonly Label anRoleLabel = LabelText("双卡分工");
        readonly ComboBox anRole = Combo("双卡主副卡分工");
        readonly FlowLayoutPanel anCompatPanel = new FlowLayoutPanel {
            Dock = DockStyle.Fill, FlowDirection = FlowDirection.TopDown, WrapContents = false,
            AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
            Padding = new Padding(8, 6, 8, 6), Margin = new Padding(0, 4, 0, 4), Visible = false
        };
        readonly Label anCompatTitle = new Label { AutoSize = true, Font = new Font("Microsoft YaHei UI", 9F, FontStyle.Bold), Margin = new Padding(0, 0, 0, 2) };
        readonly Label anCompatBody = new Label { AutoSize = true, Margin = new Padding(0, 0, 0, 3) };
        readonly Label anCompatState = new Label { AutoSize = true, ForeColor = Color.FromArgb(70, 70, 70), Margin = new Padding(0, 0, 0, 3) };
        readonly CheckBox optDisableFakeNvapi = new CheckBox { Text = "本次安装时关闭 FakeNVAPI（写入 UseFakenvapi=false，默认保留原设置）", Checked = false, AutoSize = true, Margin = new Padding(0) };
        readonly TextBox dlssdPath = new TextBox { Dock = DockStyle.Fill, Margin = new Padding(0, 3, 0, 2), AccessibleName = "OpenRR DLSSD 文件" };
        readonly Button browseDlssd = new Button { Text = "选 DLSSD…", AutoSize = true, Padding = new Padding(5, 1, 5, 1), Margin = new Padding(6, 1, 0, 1) };
        readonly TextBox weightPath = new TextBox { Dock = DockStyle.Fill, Margin = new Padding(0, 3, 0, 2), AccessibleName = "权重来源" };
        readonly Button browseDll = new Button { Text = "选 DLL…", AutoSize = true, Padding = new Padding(5, 1, 5, 1), Margin = new Padding(6, 1, 0, 1) };
        readonly Button browseWeights = new Button { Text = "选目录…", AutoSize = true, Padding = new Padding(5, 1, 5, 1), Margin = new Padding(4, 1, 0, 1) };
        readonly TextBox nvDllPath = new TextBox { Dock = DockStyle.Fill, Margin = new Padding(0, 3, 0, 2), AccessibleName = "N 卡副卡 DLL" };
        readonly Button browseNvDll = new Button { Text = "选 N卡 DLL…", AutoSize = true, Padding = new Padding(5, 1, 5, 1), Margin = new Padding(6, 1, 0, 1) };
        readonly CheckBox enableNr = new CheckBox { Text = "进游戏时开启 NR", AutoSize = true, Anchor = AnchorStyles.Left };
        readonly Button scan = ButtonText("重新扫描");
        readonly Button browse = ButtonText("手动选游戏");
        readonly Button removeCustom = ButtonText("移除选中");
        readonly Button update = ButtonText("热更新");
        readonly Button help = ButtonText("使用帮助");
        readonly Button adopt = ButtonText("接管旧安装");
        readonly Button install = ButtonText("预览并安装");
        readonly Button remove = ButtonText("卸载此游戏");
        readonly Button removeAll = ButtonText("卸载全部");
        readonly TextBox output = new TextBox {
            Dock = DockStyle.Fill, Multiline = true, ScrollBars = ScrollBars.Vertical,
            ReadOnly = true, WordWrap = true, AccessibleName = "操作记录"
        };
        readonly List<Game> custom = new List<Game>();
        string[] managed = new string[0];
        Hardware hardware;
        bool busy;
        bool refreshing;
        bool smallBlockedByWeight;
        string currentModeText = "";

        sealed class Option
        {
            public string Text;
            public int Value;
            public override string ToString() { return Text; }
        }

        static readonly string[] ModelLabels = { "Small（优化）", "Silver（优化）", "Small（标准）", "Silver（标准）" };
        Game Selected { get { return games.SelectedItem as Game; } }
        bool CountAllowsNr { get { return hardware == null || !hardware.Detected || hardware.Adapters >= 2 && hardware.Radeon >= 1; } }

        public SetupWindow(Installer installer, string root, string data, bool verification = false)
        {
            this.installer = installer;
            this.root = root;
            this.data = data;
            customFile = Path.Combine(data, "custom-games.json");
            LoadCustomGames();
            model = Combo("默认模型", (idx, text) =>
                smallBlockedByWeight && (idx == 0 || idx == 2)
                    ? Tuple.Create<string, Color?>(text + " [310.8.0 仅支持 Silver]", Color.Gray)
                    : Tuple.Create<string, Color?>(text, null));
            Text = "2RadeonNR 安装器";
            StartPosition = FormStartPosition.CenterScreen;
            AutoScaleDimensions = new SizeF(96F, 96F);
            AutoScaleMode = AutoScaleMode.Dpi;
            Font = new Font("Microsoft YaHei UI", 9F);
            ClientSize = new Size(980, 740);
            MinimumSize = new Size(740, 520);

            var layout = Table(1);
            layout.Dock = DockStyle.Fill;
            layout.Padding = new Padding(14);
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 22));
            Controls.Add(layout);

            var banner = new FlowLayoutPanel {
                Dock = DockStyle.Fill, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
                WrapContents = true, BackColor = Color.FromArgb(253, 246, 227),
                Padding = new Padding(8, 5, 8, 5), Margin = new Padding(0, 0, 0, 6)
            };
            var freeNotice = new Label {
                Text = "本软件完全免费，如付费购买请立即退款！",
                AutoSize = true, ForeColor = Color.FromArgb(145, 90, 15),
                Font = new Font("Microsoft YaHei UI", 9F, FontStyle.Bold), Margin = new Padding(0, 1, 8, 1)
            };
            var authorText = new Label {
                Text = "· 2RadeonNR 与安装器作者：kagennotsuki · 仓库：",
                AutoSize = true, ForeColor = Color.FromArgb(90, 90, 90), Margin = new Padding(0, 1, 2, 1)
            };
            var repoLink = new LinkLabel {
                Text = "https://github.com/kagennotsuki/2RadeonNR",
                AutoSize = true, LinkColor = Color.FromArgb(30, 95, 175), Margin = new Padding(0, 1, 0, 1)
            };
            repoLink.LinkClicked += (sender, args) =>
            {
                try { Process.Start(new ProcessStartInfo("https://github.com/kagennotsuki/2RadeonNR") { UseShellExecute = true }); }
                catch (Exception ex) { Log(ex.Message); }
            };
            banner.Controls.AddRange(new Control[] { freeNotice, authorText, repoLink });
            layout.Controls.Add(banner, 0, 0);

            var toolbar = Flow(scan, browse, removeCustom, update, help, removeAll);
            layout.Controls.Add(toolbar, 0, 1);

            var middle = Table(2);
            middle.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 32));
            middle.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 68));
            middle.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            middle.Dock = DockStyle.Fill;
            layout.Controls.Add(middle, 0, 2);

            var library = Table(1);
            library.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            library.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            library.Dock = DockStyle.Fill;
            library.Controls.Add(LabelText("游戏"), 0, 0);
            library.Controls.Add(games, 0, 1);
            middle.Controls.Add(library, 0, 0);

            var right = Table(1);
            right.Dock = DockStyle.Fill;
            right.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            right.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            middle.Controls.Add(right, 1, 0);
            var scroll = new Panel { Dock = DockStyle.Fill, AutoScroll = true, Padding = new Padding(12, 0, 8, 0) };
            right.Controls.Add(scroll, 0, 0);
            var details = Table(1);
            details.AutoSize = true;
            details.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            details.Dock = DockStyle.Top;
            scroll.Controls.Add(details);
            AddRow(details, status);
            AddRow(details, location);

            var choices = Table(2);
            choices.AutoSize = true;
            choices.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            choices.Dock = DockStyle.Fill;
            choices.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            choices.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            var routePanel = installer.HasNvidiaBackendPayload
                ? Flow(optOpti, optPatcher, optOpenRr, optNr, optNvBackend)
                : Flow(optOpti, optPatcher, optOpenRr, optNr);
            routePanel.Margin = new Padding(0);
            var dlssdPanel = Table(2);
            dlssdPanel.AutoSize = true;
            dlssdPanel.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            dlssdPanel.Dock = DockStyle.Fill;
            dlssdPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            dlssdPanel.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            dlssdPanel.Controls.Add(dlssdPath, 0, 0);
            dlssdPanel.Controls.Add(browseDlssd, 1, 0);

            var weightPanel = Table(3);
            weightPanel.AutoSize = true;
            weightPanel.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            weightPanel.Dock = DockStyle.Fill;
            weightPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            weightPanel.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            weightPanel.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            weightPanel.Controls.Add(weightPath, 0, 0);
            weightPanel.Controls.Add(browseDll, 1, 0);
            weightPanel.Controls.Add(browseWeights, 2, 0);

            var profilePanel = Table(3);
            profilePanel.AutoSize = true;
            profilePanel.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            profilePanel.Dock = DockStyle.Fill;
            profilePanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 60));
            profilePanel.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            profilePanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 40));
            profilePanel.Controls.Add(gameRoute, 0, 0);
            profilePanel.Controls.Add(LabelText("代理"), 1, 0);
            profilePanel.Controls.Add(proxySelect, 2, 0);

            var nvDllPanel = Table(2);
            nvDllPanel.AutoSize = true;
            nvDllPanel.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            nvDllPanel.Dock = DockStyle.Fill;
            nvDllPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            nvDllPanel.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            nvDllPanel.Controls.Add(nvDllPath, 0, 0);
            nvDllPanel.Controls.Add(browseNvDll, 1, 0);

            choices.Controls.Add(LabelText("游戏接口"), 0, 0);
            choices.Controls.Add(profilePanel, 1, 0);
            choices.Controls.Add(LabelText("安装方式"), 0, 1);
            choices.Controls.Add(routePanel, 1, 1);
            choices.Controls.Add(LabelText("OptiScaler"), 0, 2);
            choices.Controls.Add(optiSource, 1, 2);
            choices.Controls.Add(LabelText("OpenRR DLSSD"), 0, 3);
            choices.Controls.Add(dlssdPanel, 1, 3);
            choices.Controls.Add(LabelText("跨卡 NR 权重"), 0, 4);
            choices.Controls.Add(weightPanel, 1, 4);
            int nextRow = 5;
            if (installer.HasNvidiaBackendPayload)
            {
                choices.Controls.Add(LabelText("N 卡副卡 DLL"), 0, nextRow);
                choices.Controls.Add(nvDllPanel, 1, nextRow);
                nextRow++;
            }
            choices.Controls.Add(LabelText("默认模型"), 0, nextRow);
            choices.Controls.Add(model, 1, nextRow++);
            choices.Controls.Add(LabelText("默认档位"), 0, nextRow);
            choices.Controls.Add(level, 1, nextRow++);
            choices.Controls.Add(anRoleLabel, 0, nextRow);
            choices.Controls.Add(anRole, 1, nextRow++);
            choices.Controls.Add(enableNr, 1, nextRow);
            AddRow(details, choices);
            anCompatPanel.Controls.AddRange(new Control[] { anCompatTitle, anCompatBody, anCompatState, optDisableFakeNvapi });
            AddRow(details, anCompatPanel);
            AddRow(details, weights);
            AddRow(details, credits);
            var actions = Flow(install, adopt, remove);
            actions.Padding = new Padding(12, 0, 0, 0);
            right.Controls.Add(actions, 0, 1);

            layout.Controls.Add(LabelText("操作记录"), 0, 3);
            layout.Controls.Add(output, 0, 4);

            scroll.ClientSizeChanged += (sender, args) =>
            {
                int width = Math.Max(180, scroll.ClientSize.Width - scroll.Padding.Horizontal - 18);
                status.MaximumSize = weights.MaximumSize = credits.MaximumSize = new Size(width, 0);
                int noticeW = Math.Max(160, width - 20);
                anCompatTitle.MaximumSize = anCompatBody.MaximumSize = anCompatState.MaximumSize = new Size(noticeW, 0);
            };

            anRole.Items.AddRange(new object[] {
                "AMD 主卡渲染 + NVIDIA 副卡输出（A+N）",
                "NVIDIA 主卡渲染 + AMD 副卡输出（N+A）"
            });
            anRole.SelectedIndex = 0;
            anRole.SelectedIndexChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            optDisableFakeNvapi.CheckedChanged += (sender, args) => { if (!refreshing) UpdateState(); };

            gameRoute.Items.AddRange(new object[] {
                "DX12（常规游戏）",
                "RE 引擎（REFramework）",
                "Vulkan",
                "DX11（常规 / 无超分游戏）"
            });
            gameRoute.SelectedIndex = 0;
            proxySelect.Items.AddRange(new object[] {
                "dxgi.dll", "d3d12.dll", "version.dll", "winmm.dll", "dbghelp.dll",
                "wininet.dll", "winhttp.dll", "OptiScaler.dll", "nvngx.dll"
            });
            proxySelect.SelectedIndex = 0;
            optiSource.Items.AddRange(new object[] {
                "RedOtter（全路线统一宿主 · 10.0.0-dev）"
            });
            optiSource.SelectedIndex = 0;
            model.Items.AddRange(ModelLabels);
            SetSettings(new Settings());

            games.SelectedIndexChanged += (sender, args) => { if (!refreshing) SelectGame(); };
            gameRoute.SelectedIndexChanged += (sender, args) => { if (!refreshing) ApplyRouteChoice(); };
            proxySelect.SelectedIndexChanged += (sender, args) => { if (!refreshing) ApplyProxyChoice(); };
            optPatcher.CheckedChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            optOpenRr.CheckedChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            optNr.CheckedChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            optNvBackend.CheckedChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            optiSource.SelectedIndexChanged += (sender, args) => { if (!refreshing) UpdateState(); };
            dlssdPath.TextChanged += (sender, args) => UpdateState();
            browseDlssd.Click += (sender, args) => BrowseDlssd();
            weightPath.TextChanged += (sender, args) => UpdateState();
            browseDll.Click += (sender, args) => BrowseWeightDll();
            browseWeights.Click += (sender, args) => BrowseWeights();
            nvDllPath.TextChanged += (sender, args) => UpdateState();
            browseNvDll.Click += (sender, args) => BrowseNvDll();
            model.SelectedIndexChanged += (sender, args) => { if (!refreshing) { PopulateLevels(3); UpdateState(); } };
            level.SelectedIndexChanged += (sender, args) => UpdateState();
            scan.Click += async (sender, args) => await Scan();
            browse.Click += (sender, args) => Browse();
            removeCustom.Click += (sender, args) => RemoveSelected();
            update.Click += async (sender, args) => await UpdateInstaller();
            help.Click += (sender, args) => OpenHelp();
            install.Click += async (sender, args) => await Install();
            adopt.Click += async (sender, args) => await Adopt();
            remove.Click += async (sender, args) => await Uninstall(false);
            removeAll.Click += async (sender, args) => await Uninstall(true);
            FormClosing += (sender, args) => { if (busy) args.Cancel = true; };
            Shown += async (sender, args) =>
            {
                if (verification) return;
                Rectangle area = Screen.FromControl(this).WorkingArea;
                MinimumSize = new Size(Math.Min(MinimumSize.Width, area.Width), Math.Min(MinimumSize.Height, area.Height));
                Size = new Size(Math.Min(Width, area.Width), Math.Min(Height, area.Height));
                Log("离线包 " + installer.Version);
                await Scan();
            };
            UpdateState();
        }

        static TableLayoutPanel Table(int count)
        {
            var table = new TableLayoutPanel { ColumnCount = count, Margin = new Padding(0), GrowStyle = TableLayoutPanelGrowStyle.AddRows };
            if (count == 1) table.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            return table;
        }

        static void AddRow(TableLayoutPanel table, Control control)
        {
            var row = table.RowCount++;
            table.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            table.Controls.Add(control, 0, row);
        }

        static FlowLayoutPanel Flow(params Control[] children)
        {
            var flow = new FlowLayoutPanel {
                Dock = DockStyle.Fill, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
                WrapContents = true, Margin = new Padding(0, 5, 0, 5)
            };
            flow.Controls.AddRange(children);
            return flow;
        }

        static Label LabelText(string text) { return new Label { Text = text, AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(3, 6, 3, 6) }; }
        static Button ButtonText(string text) { return new Button { Text = text, AutoSize = true, Padding = new Padding(7, 2, 7, 2) }; }
        static ComboBox Combo(string name, Func<int, string, Tuple<string, Color?>> formatter = null)
        {
            var combo = new ComboBox {
                DropDownStyle = ComboBoxStyle.DropDownList, Dock = DockStyle.Fill,
                AccessibleName = name, DrawMode = DrawMode.OwnerDrawFixed
            };
            combo.DrawItem += (sender, args) =>
            {
                args.DrawBackground();
                if (args.Index >= 0)
                {
                    string raw = combo.GetItemText(combo.Items[args.Index]);
                    Tuple<string, Color?> fmt = formatter == null ? null : formatter(args.Index, raw);
                    string text = fmt != null ? fmt.Item1 : raw;
                    Color color = fmt != null && fmt.Item2.HasValue && (args.State & DrawItemState.Selected) == 0
                        ? fmt.Item2.Value : args.ForeColor;
                    var bounds = Rectangle.Inflate(args.Bounds, -2, 0);
                    TextRenderer.DrawText(args.Graphics, text, combo.Font, bounds,
                        color, TextFormatFlags.VerticalCenter | TextFormatFlags.SingleLine |
                        TextFormatFlags.NoPrefix | TextFormatFlags.EndEllipsis);
                }
                args.DrawFocusRectangle();
            };
            return combo;
        }

        void SetSettings(Settings config)
        {
            refreshing = true;
            model.SelectedIndex = Math.Max(0, Array.IndexOf(Settings.Models, config.Model));
            enableNr.Checked = config.Enabled;
            PopulateLevels(config.Level);
            refreshing = false;
        }

        void PopulateLevels(int active)
        {
            level.Items.Clear();
            if (model.SelectedIndex >= 2)
            {
                level.Items.Add(new Option { Text = "固定", Value = 0 });
                level.SelectedIndex = 0;
                return;
            }
            string[] labels = { "Quality", "Balanced", "Performance", "Ultra", "实验版超级性能 (7000系)" };
            for (int i = 0; i < labels.Length; ++i)
                if (i != 1 || model.SelectedIndex == 1) level.Items.Add(new Option { Text = labels[i], Value = i });
            int index = level.Items.Cast<Option>().ToList().FindIndex(option => option.Value == active);
            level.SelectedIndex = Math.Max(0, index);
        }

        Settings CurrentSettings()
        {
            return new Settings {
                Enabled = enableNr.Checked,
                Model = Settings.Models[Math.Max(0, model.SelectedIndex)],
                Level = level.SelectedItem is Option ? ((Option)level.SelectedItem).Value : 3
            };
        }

        InstallOptions CurrentOptions()
        {
            Game game = Selected;
            bool isVulkan = game != null && string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
            bool isDx11 = game != null && string.Equals(game.Api, "DX11", StringComparison.OrdinalIgnoreCase);
            bool nr = optNr.Checked;
            return new InstallOptions {
                OptiSource = "redotter",
                OptiPatcher = optPatcher.Checked,
                DisableFakeNvapi = anCompatPanel.Visible && optDisableFakeNvapi.Checked,
                OpenRr = !isVulkan && !isDx11 && optOpenRr.Checked,
                CrossGpuNr = nr,
                NvidiaBackend = nr && installer.HasNvidiaBackendPayload && optNvBackend.Checked,
                WeightSource = weightPath.Text,
                NvidiaDllSource = nvDllPath.Text,
                DlssdSource = dlssdPath.Text
            };
        }

        void UpdateState()
        {
            Game game = Selected;
            bool hasGame = game != null && game.Supported;
            bool isVulkan = hasGame && string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
            bool isDx11 = hasGame && string.Equals(game.Api, "DX11", StringComparison.OrdinalIgnoreCase);
            bool noRrApi = isVulkan || isDx11;
            bool installOpenRr = hasGame && optOpenRr.Checked;
            bool installNr = hasGame && optNr.Checked;
            bool invalidNoRr = noRrApi && installOpenRr;
            bool pe32Blocked = isDx11 && Game.IsPe32(game.Executable);

            update.Enabled = scan.Enabled = browse.Enabled = !busy;
            removeCustom.Enabled = !busy && game != null;
            games.Enabled = !busy;
            gameRoute.Enabled = proxySelect.Enabled = !busy && hasGame;
            optPatcher.Enabled = !busy && hasGame;
            optOpenRr.Enabled = !busy && hasGame;
            optOpenRr.Text = isVulkan ? "安装 OpenRR（Vulkan 暂不适用）" : (isDx11 ? "安装 OpenRR（DX11 暂不适用）" : "安装 OpenRR");
            optNr.Enabled = !busy && hasGame;
            optNvBackend.Enabled = !busy && installNr && installer.HasNvidiaBackendPayload;
            optiSource.Enabled = false;
            dlssdPath.Enabled = browseDlssd.Enabled = !busy && installOpenRr;
            weightPath.Enabled = browseDll.Enabled = browseWeights.Enabled = model.Enabled = enableNr.Enabled = !busy && installNr;
            nvDllPath.Enabled = browseNvDll.Enabled = !busy && installNr && installer.HasNvidiaBackendPayload && optNvBackend.Checked;
            level.Enabled = model.Enabled && model.SelectedIndex < 2;
            bool showAnRole = hardware != null && hardware.HasBothAmdAndNvidia;
            anRoleLabel.Visible = anRole.Visible = showAnRole;
            anRole.Enabled = !busy && showAnRole;
            AnGpuRole role = !showAnRole ? AnGpuRole.Unknown
                : (anRole.SelectedIndex == 0 ? AnGpuRole.AmdRenderNvidiaOutput : AnGpuRole.NvidiaRenderAmdOutput);
            AnCompatNotice anNotice = AnCompatAdvisor.Evaluate(hardware, role, game, optPatcher.Checked);
            anCompatPanel.Visible = anNotice.Level != AnCompatLevel.None;
            if (anCompatPanel.Visible)
            {
                bool w3 = anNotice.Level == AnCompatLevel.Witcher3;
                anCompatPanel.BackColor = w3 ? Color.FromArgb(255, 243, 224) : Color.FromArgb(238, 245, 255);
                anCompatTitle.ForeColor = w3 ? Color.FromArgb(180, 60, 0) : Color.FromArgb(25, 80, 150);
                anCompatTitle.Text = anNotice.Title;
                anCompatBody.Text = anNotice.Body;
                anCompatState.Text = anNotice.StateLine;
                optDisableFakeNvapi.Enabled = !busy;
            }
            adopt.Enabled = !busy && hasGame;
            remove.Enabled = !busy && hasGame && managed.Contains(game.Executable, StringComparer.OrdinalIgnoreCase);
            removeAll.Enabled = !busy && managed.Length > 0;

            bool dlssdReady = true;
            bool weightsReady = false;
            bool nvReady = true;
            bool nextSmallBlocked = false;
            var notes = new List<string>();
            if (hasGame)
            {
                if (pe32Blocked)
                    notes.Add("注意：检测到 32 位游戏主程序，OptiScaler 与 2RadeonNR DX11 路线仅支持 64 位（x64）游戏。");
                if (isVulkan && installNr)
                    notes.Add("OptiScaler：Vulkan 跨卡 NR 使用 2RadeonNR 定制宿主（原生无界面底图优先 + 通用单通道拆分/链式兜底）。");
                else if (isDx11 && installNr)
                    notes.Add("OptiScaler：DX11 跨卡 NR 部署 2radeonnr_dx11.asi + 统一副卡模块（自动兼容有/无超分 DX11 游戏及链式 HUD 保护）。");
                else if (game.IsReframework)
                    notes.Add(installOpenRr
                        ? "OptiScaler：RE 引擎统一使用 RedOtter 宿主 + REFramework（跨卡 NR）与非 ASI 独立版 OtterRR（OptiScaler\\custom\\OtterRR\\dlssd\\nvngx_dlssd.dll），旧 OpenNR 底座已弃用。"
                        : "OptiScaler：RE 引擎统一使用 RedOtter 宿主 + REFramework（含 1x 空壳 DLSS-G 原生 HUD 保护，旧 OpenNR 底座已弃用）。");
                else
                    notes.Add("OptiScaler：RedOtter（10.0.0-dev · 全路线统一宿主，含 1x 空壳 DLSS-G 原生 HUD 保护）。");

                if (invalidNoRr)
                {
                    dlssdReady = false;
                    notes.Add("注意：当前游戏接口为 " + game.Api + "，离线包暂不包含该接口 OpenRR；请取消勾选「安装 OpenRR」，或切回 DX12 / RE 引擎。");
                }
                else if (installOpenRr)
                {
                    DlssdReport dr = DlssdReport.Inspect(game, dlssdPath.Text, false);
                    dlssdReady = dr.Ready;
                    if (!dr.Ready) notes.Add(dr.Error);
                    else notes.Add(dr.FromGameDir
                        ? "OpenRR：已选 " + dr.SourcePath + " (" + dr.Version + ")。"
                        : "OpenRR：已选择 nvngx_dlssd.dll (" + dr.Version + ")，安装时将写入游戏目录。");
                }
                if (!installNr)
                {
                    weightsReady = true;
                    notes.Add(installOpenRr
                        ? "跨卡 NR：未勾选（无需 NR 权重）。"
                        : (optPatcher.Checked
                            ? "当前安装 OptiScaler + OptiPatcher（无需 OpenRR DLSSD 与 NR 权重）。"
                            : "当前仅安装 OptiScaler（无需 OpenRR DLSSD 与 NR 权重）。"));
                }
                else
                {
                    if (!CountAllowsNr)
                        notes.Add("硬件提示：未检测到双卡/AMD 显卡（" + (hardware == null ? "" : hardware.Description) + "），当前仍允许自由选择并安装。");
                    try
                    {
                        WeightReport wr = CurrentSettings().AnalyzeWeights(game, weightPath.Text, installer.PackageWeightDir, installer.FallbackWeightDir);
                        nextSmallBlocked = wr.SourceDll != null && string.IsNullOrEmpty(wr.SourceError) && !wr.DllSupportsSmall;
                        weightsReady = wr.Ready;
                        if (!string.IsNullOrEmpty(wr.SourceError))
                            notes.Add(wr.SourceError);
                        else if (wr.SmallRestrictedBy3108)
                            notes.Add("检测到 nvngx_dlssnr.dll (" + wr.DllVersion + ")：该版本仅包含并仅允许使用 Silver 模型！请将「默认模型」切换为 Silver（优化 / 标准），或改用 310.9.16 的 nvngx_dlssnr.dll。");
                        else if (wr.MissingItems.Count > 0)
                            notes.Add("安装跨卡 NR 必须提供权重！缺少：" + string.Join("、", wr.MissingItems) +
                                "。\r\n请点击「选 DLL…」选择 nvngx_dlssnr.dll（310.8.0 仅支持 Silver / 310.9.16 支持 Silver 与 Small），或「选目录…」选择已提取的 dlssnr-amd\\；暂不提供请取消勾选「安装 跨卡 NR」。");
                        else if (wr.GeneratedItems.Count > 0)
                            notes.Add(wr.SourceDll != null
                                ? "跨卡 NR 已就绪：检测到 nvngx_dlssnr.dll (" + wr.DllVersion + "，" +
                                  (wr.DllSupportsSmall
                                      ? "支持 Silver 与 Small，安装时将一并生成并部署两套全部权重以便游戏内自由切换"
                                      : "仅支持 Silver") +
                                  ")，并留存至安装器 dlssnr-amd\\（后续免重复提取）。"
                                : "跨卡 NR 已就绪：检测到基础权重，安装时将生成校验所选档位权重并留存至安装器 dlssnr-amd\\。");
                        else
                            notes.Add(wr.UsedPackageCache
                                ? "跨卡 NR 已就绪：安装器目录 dlssnr-amd\\ 已留存所需权重（无需重复提取），安装时将直接部署。"
                                : wr.DirectImports.Count > 0
                                    ? "跨卡 NR 已就绪：所选目录权重校验通过，安装时将自动导入所需权重。"
                                    : "跨卡 NR 已就绪：游戏目录已具备所选档位全部权重。");
                    }
                    catch (IOException ex) { notes.Add(ex.Message); }

                    if (installer.HasNvidiaBackendPayload && optNvBackend.Checked)
                    {
                        NvidiaDllReport nrNv = NvidiaDllReport.Inspect(game, nvDllPath.Text, weightPath.Text);
                        nvReady = nrNv.Ready;
                        if (!nrNv.Ready) notes.Add(nrNv.Error);
                        else
                        {
                            string verPart = string.IsNullOrEmpty(nrNv.Version) ? "" : " (" + nrNv.Version + ")";
                            string kindPart = nrNv.IsOfficialStock ? "【官方原版 · 仅 50 系】" : "【跨代兼容版 · 20/30/40/50 系】";
                            notes.Add(nrNv.FromGameDir
                                ? "N 卡副卡后端（实验）：游戏目录已具备 2radeonnr-nvidia\\nvngx_dlssnr.dll" + verPart + kindPart + "，将写入 Backend=Auto（升级保留已有配置）。"
                                : nrNv.ReusedWeightDll
                                    ? "N 卡副卡后端（实验）：已自动复用上方 nvngx_dlssnr.dll" + verPart + kindPart + "（如需单独指定，可点「选 N卡 DLL…」）。"
                                    : "N 卡副卡后端（实验）：已选择 nvngx_dlssnr.dll" + verPart + kindPart + "，安装时将与转发器一并部署至 2radeonnr-nvidia\\。");
                        }
                    }
                }
            }
            bool allReady = dlssdReady && weightsReady && nvReady && !pe32Blocked;
            weights.ForeColor = !hasGame || (!installOpenRr && !installNr)
                ? SystemColors.ControlText
                : (allReady ? Color.DarkGreen : Color.Firebrick);
            weights.Text = string.Join("\r\n", notes);
            if (smallBlockedByWeight != nextSmallBlocked)
            {
                smallBlockedByWeight = nextSmallBlocked;
                model.Invalidate();
            }
            install.Enabled = !busy && hasGame;
        }

        void UpdateStatusText(Game game)
        {
            if (game == null)
            {
                status.Text = "请选择游戏，或点击「手动选游戏」导入任意游戏主程序（.exe）。";
                return;
            }
            bool isVulkan = string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
            bool isDx11 = string.Equals(game.Api, "DX11", StringComparison.OrdinalIgnoreCase);
            string proxyName = string.IsNullOrWhiteSpace(game.Proxy) ? (isVulkan ? "d3d12.dll" : "dxgi.dll") : game.Proxy;
            string routeText = isVulkan ? "Vulkan" : (isDx11 ? "DX11" : (game.IsReframework ? "RE 引擎 (REFramework)" : "DX12"));
            string originNote = game.IsPreset ? "已预设游戏档案 · 接口与代理可按需自调" : "手动导入游戏（未启用适配限制）· 可自由选择接口与全部组件";
            status.Text = "游戏档案：" + routeText + " · 代理 " + proxyName + "（" + originNote + "）\r\n硬件状态：" +
                (CountAllowsNr ? (hardware != null && hardware.Detected ? "双卡/AMD 就绪" : "硬件待确认")
                                : "未检测到双卡/AMD（仍允许自选安装）") +
                (hardware == null ? "" : " · " + hardware.Description) +
                (currentModeText.Length == 0 ? "" : "\r\n" + currentModeText);
        }

        void SelectGame()
        {
            Game game = Selected;
            location.Text = game == null ? "" : game.Executable;
            if (game == null)
            {
                currentModeText = "";
                UpdateStatusText(null);
            }
            else
            {
                string mode = "";
                string modeId = null;
                bool? patcherInstalled = null;
                bool? nvInstalled = null;
                try
                {
                    installer.ApplySavedProfile(game);
                    mode = installer.InstalledMode(game);
                    modeId = installer.InstalledModeId(game);
                    patcherInstalled = installer.InstalledOptiPatcher(game);
                    nvInstalled = installer.InstalledNvidiaBackend(game);
                    SetSettings(Settings.Read(game));
                }
                catch (Exception ex) { mode = ex.Message; SetSettings(new Settings()); }
                currentModeText = mode;
                bool isVulkan = string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
                bool isDx11 = string.Equals(game.Api, "DX11", StringComparison.OrdinalIgnoreCase);
                bool noRrApi = isVulkan || isDx11;
                refreshing = true;
                gameRoute.SelectedIndex = isDx11 ? 3 : (isVulkan ? 2 : (game.IsReframework ? 1 : 0));
                string proxyName = string.IsNullOrWhiteSpace(game.Proxy) ? (isVulkan ? "d3d12.dll" : "dxgi.dll") : game.Proxy;
                int pIdx = proxySelect.FindStringExact(proxyName);
                if (pIdx < 0) { proxySelect.Items.Add(proxyName); pIdx = proxySelect.Items.Count - 1; }
                proxySelect.SelectedIndex = pIdx;
                optPatcher.Checked = modeId != null ? (patcherInstalled ?? false) : !game.IsReframework;
                optDisableFakeNvapi.Checked = false;
                optNvBackend.Checked = installer.HasNvidiaBackendPayload && (nvInstalled ?? false);
                if (modeId == "full") { optOpenRr.Checked = !noRrApi; optNr.Checked = true; }
                else if (modeId == "nr") { optOpenRr.Checked = false; optNr.Checked = true; }
                else if (modeId == "openrr") { optOpenRr.Checked = !noRrApi; optNr.Checked = false; }
                else if (modeId == "opti") { optOpenRr.Checked = false; optNr.Checked = false; }
                else { optOpenRr.Checked = !noRrApi; optNr.Checked = true; }
                optiSource.SelectedIndex = 0;
                int gIdx = games.SelectedIndex;
                if (gIdx >= 0)
                {
                    games.Items[gIdx] = game;
                    games.SelectedIndex = gIdx;
                }
                refreshing = false;
                UpdateStatusText(game);
            }
            UpdateState();
        }

        void ApplyRouteChoice()
        {
            Game game = Selected;
            if (game == null) return;
            bool wasVulkan = string.Equals(game.Api, "Vulkan", StringComparison.OrdinalIgnoreCase);
            int idx = gameRoute.SelectedIndex;
            bool nowVulkan = idx == 2;
            bool nowDx11 = idx == 3;
            game.Api = nowDx11 ? "DX11" : (nowVulkan ? "Vulkan" : "DX12");
            game.IsReframework = idx == 1;
            string oldDefault = wasVulkan ? "d3d12.dll" : "dxgi.dll";
            string newDefault = nowVulkan ? "d3d12.dll" : "dxgi.dll";
            if (string.IsNullOrWhiteSpace(game.Proxy) ||
                string.Equals(game.Proxy, oldDefault, StringComparison.OrdinalIgnoreCase))
            {
                game.Proxy = newDefault;
            }
            refreshing = true;
            int pIdx = proxySelect.FindStringExact(game.Proxy);
            if (pIdx < 0) { proxySelect.Items.Add(game.Proxy); pIdx = proxySelect.Items.Count - 1; }
            proxySelect.SelectedIndex = pIdx;
            int gIdx = games.SelectedIndex;
            if (gIdx >= 0)
            {
                games.Items[gIdx] = game;
                games.SelectedIndex = gIdx;
            }
            refreshing = false;
            UpdateCustomEntry(game);
            UpdateStatusText(game);
            UpdateState();
        }

        void ApplyProxyChoice()
        {
            Game game = Selected;
            if (game == null || proxySelect.SelectedItem == null) return;
            game.Proxy = proxySelect.SelectedItem.ToString();
            UpdateCustomEntry(game);
            UpdateStatusText(game);
            UpdateState();
        }

        async Task UpdateInstaller()
        {
            using (var pick = new OpenFileDialog {
                Title = "选择一个增量热更新包、完整包，或一个或多个编号分包",
                Filter = "全部更新包 (*.zip)|*.zip|增量热更新包|*HotUpdate*.zip|编号分包|2RadeonNR-0-*.zip;2RadeonNR-1-*.zip;2RadeonNR-2-*.zip;2RadeonNR-3-*.zip|完整安装包|*Full*.zip",
                Multiselect = true, RestoreDirectory = true })
            {
                if (pick.ShowDialog(this) != DialogResult.OK) return;
                string[] files = pick.FileNames;
                if (MessageBox.Show(this, "仅使用可信发布包，更新将替换安装器程序并需要重启。请核对来源及发布页校验值。\n\n" +
                    string.Join("\n", files.Take(4)) + "\n\n覆盖目录：" + root + "\n不会自动更新游戏。继续吗？", "热更新",
                    MessageBoxButtons.OKCancel, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.OK) return;
                string result = null;
                await Busy(async () => {
                    Log("正在校验更新包和本地底包，请稍候…");
                    result = await Task.Run(() => HotUpdate.Apply(root, files));
                });
                if (result == null) return;
                if (MessageBox.Show(this, result + "\n\n必须重启安装器才能使用新版。现在重启吗？\n选择“否”将退出，请稍后手动打开。",
                    "热更新完成", MessageBoxButtons.YesNo, MessageBoxIcon.Information) == DialogResult.Yes)
                    Program.RestartPath = Path.Combine(root, "2RadeonNR-Installer.exe");
                Close();
            }
        }

        async Task Busy(Func<Task> action)
        {
            busy = true;
            UpdateState();
            try { await action(); }
            catch (Exception ex) { Log(ex.Message); MessageBox.Show(this, ex.Message, "操作未完成", MessageBoxButtons.OK, MessageBoxIcon.Warning); }
            finally { busy = false; UpdateState(); }
        }

        Task Scan()
        {
            string selection = Selected == null ? "" : Selected.Executable;
            return Busy(async () =>
            {
                var result = await Task.Run(() =>
                {
                    var records = installer.Managed().ToArray();
                    return Tuple.Create(records, Library.Scan(records), Hardware.Read());
                });
                managed = result.Item1;
                hardware = result.Item3;
                FillGames(result.Item2.Concat(custom), selection);
                Log("列表共 " + games.Items.Count + " 个游戏（扫描 " + result.Item2.Count + " 个，手动导入 " + custom.Count + " 个）。");
            });
        }

        void FillGames(IEnumerable<Game> list, string current)
        {
            Game[] unique = list.GroupBy(g => g.Executable, StringComparer.OrdinalIgnoreCase).Select(group => group.LastOrDefault(g => g.Id == "custom") ?? group.First()).ToArray();
            refreshing = true;
            games.BeginUpdate();
            try
            {
                games.Items.Clear();
                games.Items.AddRange(unique);
                int index = Array.FindIndex(unique, g => Paths.Same(g.Executable, current));
                if (unique.Length > 0) games.SelectedIndex = Math.Max(0, index);
            }
            finally { games.EndUpdate(); refreshing = false; }
            SelectGame();
        }

        void LoadCustomGames()
        {
            custom.Clear();
            try
            {
                if (!File.Exists(customFile)) return;
                var entries = Json.Read<CustomGameEntry[]>(customFile);
                if (entries == null) return;
                foreach (var entry in entries)
                {
                    if (entry == null || string.IsNullOrWhiteSpace(entry.Executable) || !File.Exists(entry.Executable)) continue;
                    Game game = Game.FromExe(entry.Executable);
                    if (!string.IsNullOrWhiteSpace(entry.Api)) game.Api = entry.Api;
                    game.IsReframework = entry.IsReframework;
                    if (!string.IsNullOrWhiteSpace(entry.Proxy)) game.Proxy = entry.Proxy;
                    custom.Add(game);
                }
            }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException || ex is ArgumentException) { }
        }

        void SaveCustomGames()
        {
            try
            {
                var entries = custom.Select(g => new CustomGameEntry {
                    Executable = g.Executable, Api = g.Api, IsReframework = g.IsReframework, Proxy = g.Proxy
                }).ToArray();
                Paths.AtomicWrite(customFile, tmp => File.WriteAllText(tmp, Json.Write(entries), new UTF8Encoding(false)));
            }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException) { }
        }

        void UpdateCustomEntry(Game game)
        {
            if (game == null) return;
            int idx = custom.FindIndex(g => Paths.Same(g.Executable, game.Executable));
            if (idx < 0) return;
            custom[idx] = game;
            SaveCustomGames();
        }

        void AddCustomGame(Game game)
        {
            custom.RemoveAll(g => Paths.Same(g.Executable, game.Executable));
            custom.Add(game);
            SaveCustomGames();
            FillGames(games.Items.Cast<Game>().Concat(new[] { game }), game.Executable);
        }

        void Browse()
        {
            using (var picker = new OpenFileDialog { Title = "选择游戏主程序", Filter = "游戏程序 (*.exe)|*.exe", CheckFileExists = true })
            {
                if (picker.ShowDialog(this) != DialogResult.OK) return;
                try
                {
                    Game game = Game.FromExe(picker.FileName);
                    AddCustomGame(game);
                    Log("已导入游戏：" + game.Executable);
                }
                catch (Exception ex) { Log(ex.Message); }
            }
        }

        void RemoveSelected(bool skipConfirm = false)
        {
            Game game = Selected;
            if (game == null) return;
            if (!skipConfirm && managed.Contains(game.Executable, StringComparer.OrdinalIgnoreCase))
            {
                if (!Confirm("从列表移除", "该游戏当前仍有已安装的 2RadeonNR 组件。从列表移除不会删除游戏目录中的组件文件。\r\n\r\n如果只是想从列表移除此记录，可点「移除」；如需先彻底卸载游戏内文件，请取消并点击右下角「卸载此游戏」。", "移除"))
                    return;
            }
            int idx = games.SelectedIndex;
            custom.RemoveAll(g => Paths.Same(g.Executable, game.Executable));
            SaveCustomGames();
            Game[] remaining = games.Items.Cast<Game>().Where(g => !Paths.Same(g.Executable, game.Executable)).ToArray();
            string nextSelection = idx >= 0 && idx < remaining.Length
                ? remaining[idx].Executable
                : remaining.Length > 0 ? remaining[remaining.Length - 1].Executable : "";
            FillGames(remaining, nextSelection);
            Log("已从列表移除：" + game.Executable);
        }

        internal void AddCustomGameForTest(Game game) { AddCustomGame(game); }
        internal void RemoveSelectedForTest() { RemoveSelected(true); }
        internal void SelectProxyForTest(string proxyName)
        {
            int idx = proxySelect.FindStringExact(proxyName);
            if (idx < 0) throw new InvalidOperationException("下拉列表缺少代理：" + proxyName);
            proxySelect.SelectedIndex = idx;
        }
        internal void SelectRouteForTest(int routeIndex) { gameRoute.SelectedIndex = routeIndex; }
        internal string SelectedProxyTextForTest { get { return proxySelect.SelectedItem == null ? null : proxySelect.SelectedItem.ToString(); } }
        internal bool OptNrCheckedForTest { get { return optNr.Checked; } set { optNr.Checked = value; } }
        internal string StatusTextForTest { get { return status.Text; } }
        internal int CustomCountForTest { get { return custom.Count; } }
        internal int GameCountForTest { get { return games.Items.Count; } }
        internal Game CurrentGameForTest { get { return Selected; } }

        void BrowseNvDll()
        {
            using (var picker = new OpenFileDialog
            {
                Title = "选择 N 卡副卡用 nvngx_dlssnr.dll（RTX 50 系用原版，20/30/40 系用 ShortFuse OpenNR 跨代版）",
                Filter = "nvngx_dlssnr.dll|nvngx_dlssnr.dll|DLL 文件 (*.dll)|*.dll",
                CheckFileExists = true
            })
            {
                if (picker.ShowDialog(this) != DialogResult.OK) return;
                nvDllPath.Text = picker.FileName;
                Log("已选择 N 卡副卡 DLL：" + picker.FileName);
            }
        }

        void BrowseDlssd()
        {
            using (var picker = new OpenFileDialog
            {
                Title = "选择 OpenRR 运行库 nvngx_dlssd.dll（" + DlssdReport.Requirement(false) + "）",
                Filter = "nvngx_dlssd.dll|nvngx_dlssd.dll|DLL 文件 (*.dll)|*.dll",
                CheckFileExists = true
            })
            {
                if (File.Exists(dlssdPath.Text)) picker.InitialDirectory = Path.GetDirectoryName(dlssdPath.Text);
                else if (Directory.Exists(dlssdPath.Text)) picker.InitialDirectory = dlssdPath.Text;
                if (picker.ShowDialog(this) == DialogResult.OK)
                    dlssdPath.Text = picker.FileName;
            }
        }

        void BrowseWeightDll()
        {
            using (var picker = new OpenFileDialog
            {
                Title = "选择 NVIDIA 权重文件 nvngx_dlssnr.dll（310.8.0 仅支持 Silver，310.9.16 支持 Silver 与 Small）",
                Filter = "nvngx_dlssnr.dll|nvngx_dlssnr.dll|DLL 文件 (*.dll)|*.dll",
                CheckFileExists = true
            })
            {
                if (File.Exists(weightPath.Text)) picker.InitialDirectory = Path.GetDirectoryName(weightPath.Text);
                else if (Directory.Exists(weightPath.Text)) picker.InitialDirectory = weightPath.Text;
                if (picker.ShowDialog(this) != DialogResult.OK) return;
                weightPath.Text = picker.FileName;
                if (Selected != null && Selected.Supported)
                {
                    WeightReport wr = CurrentSettings().AnalyzeWeights(Selected, picker.FileName, installer.PackageWeightDir, installer.FallbackWeightDir);
                    if (wr.SmallRestrictedBy3108 && Settings.IsSmallModel(CurrentSettings().Model))
                    {
                        refreshing = true;
                        model.SelectedIndex = 1;
                        PopulateLevels(3);
                        refreshing = false;
                        Log("检测到 nvngx_dlssnr.dll (" + wr.DllVersion + ")，该权重仅支持 Silver 模型，已自动切换默认模型为 Silver（优化）。");
                        UpdateState();
                    }
                }
            }
        }

        void BrowseWeights()
        {
            using (var picker = new FolderBrowserDialog
            {
                Description = "请选择包含跨卡 NR 权重 (.bin) 或 nvngx_dlssnr.dll 的文件夹",
                ShowNewFolderButton = false
            })
            {
                if (Directory.Exists(weightPath.Text)) picker.SelectedPath = weightPath.Text;
                else if (File.Exists(weightPath.Text)) picker.SelectedPath = Path.GetDirectoryName(weightPath.Text);
                if (picker.ShowDialog(this) == DialogResult.OK)
                    weightPath.Text = picker.SelectedPath;
            }
        }

        void OpenHelp()
        {
            try { Process.Start(new ProcessStartInfo(Path.Combine(root, "使用帮助.txt")) { UseShellExecute = true }); }
            catch (Exception ex) { Log(ex.Message); }
        }

        Task Install()
        {
            Game game = Selected;
            if (game == null) return Task.CompletedTask;
            Settings config = CurrentSettings();
            InstallOptions options = CurrentOptions();
            return Busy(async () =>
            {
                Preview plan = await Task.Run(() => installer.Plan(game, options, config));
                string optiLabel = game.Api == "Vulkan" && options.CrossGpuNr ? "2RadeonNR Vulkan + RedOtter" : "RedOtter";
                string modeText = "OptiScaler (" + optiLabel + ")" +
                    (options.OptiPatcher ? " + OptiPatcher" : "") +
                    (options.OpenRr ? " + OpenRR" : "") +
                    (options.CrossGpuNr ? " + 跨卡 NR" : "") +
                    (options.CrossGpuNr && options.NvidiaBackend ? " + N 卡副卡后端（实验）" : "");
                string lines = modeText + "\r\n" + plan.Summary + "\r\n" + game.Root + "\r\n";
                if (options.CrossGpuNr)
                {
                    if (installer.HasAutoBackend || options.NvidiaBackend)
                        lines += "\r\n双后端 · 新安装默认 Backend=Auto，升级保留已有后端与显卡绑定。下方模型仅用于 AMD 副卡。\r\n";
                    lines += "\r\nNR " + (config.Enabled ? "开启" : "关闭") + " · " +
                        ModelLabels[Array.IndexOf(Settings.Models, config.Model)] + " · " + ((Option)level.SelectedItem).Text + "\r\n";
                }
                if (weights.Text.Length > 0) lines += weights.Text + "\r\n";
                if (plan.Conflicts.Count > 0)
                    lines += "\r\n下列文件归属未确认，处理后可重试：\r\n" + string.Join("\r\n", plan.Conflicts.Distinct()) + "\r\n";
                int reused = plan.Changes.Count(c => !c.Remove && Paths.Same(c.Existing, c.Hash));
                if (reused > 0) lines += "\r\n沿用 " + reused + " 项。\r\n";
                var previewLines = plan.Changes.Where(c => c.Remove || !Paths.Same(c.Existing, c.Hash))
                    .OrderByDescending(c => c.Remove).Select(c =>
                    (c.Remove ? "移除  " : c.ExternalSource != null ? "导入权重  " : c.Existing == null ? "新增  " : "替换  ") + c.Target)
                    .Concat(plan.GeneratedWeights.Select(w => "生成权重  dlssnr-amd\\" + w));
                lines += "\r\n" + string.Join("\r\n", previewLines);
                if (!Confirm("安装预览", lines, plan.Conflicts.Count == 0 ? "安装" : null)) return;
                await Task.Run(() => installer.Install(game, options, plan, Log));
                RefreshManaged();
            });
        }

        Task Adopt()
        {
            Game game = Selected;
            if (game == null) return Task.CompletedTask;
            return Busy(async () =>
            {
                Preview plan = await Task.Run(() => installer.AdoptPreview(game));
                if (plan.Legacy.Count == 0) { Log("没有发现可接管的旧文件。"); return; }
                if (!Confirm("接管旧安装", game.Root + "\r\n\r\n" + string.Join("\r\n", plan.Legacy.Keys), "接管")) return;
                await Task.Run(() => installer.Adopt(game, plan));
                Log("已接管 " + plan.Legacy.Count + " 项。");
                RefreshManaged();
            });
        }

        Task Uninstall(bool all)
        {
            string[] executables = all ? managed : new[] { Selected.Executable };
            return Busy(async () =>
            {
                string locations = string.Join("\r\n", executables);
                if (!Confirm("直接卸载", "将彻底移除已管理的组件与游戏目录内的模型权重（安装包缓存区保留的权重不受影响），并恢复此前备份的原版文件。\r\n\r\n" + locations, "卸载")) return;
                await Task.Run(() =>
                {
                    foreach (string exe in executables)
                    {
                        try { Log(Path.GetDirectoryName(exe)); installer.Uninstall(Game.FromRecordedExe(exe), Log); }
                        catch (Exception ex) { Log(ex.Message); }
                    }
                });
                RefreshManaged();
            });
        }

        void RefreshManaged()
        {
            managed = installer.Managed().ToArray();
            SelectGame();
        }

        bool Confirm(string title, string text, string action)
        {
            using (var dialog = new Form
            {
                Text = title, Font = Font, StartPosition = FormStartPosition.CenterParent,
                MinimizeBox = false, MaximizeBox = false, ShowInTaskbar = false,
                ClientSize = new Size(Math.Min(680, ClientSize.Width - 40), Math.Min(482, ClientSize.Height - 40)),
                MinimumSize = new Size(420, 290), AutoScaleMode = AutoScaleMode.Dpi
            })
            {
                var panel = Table(1);
                panel.Dock = DockStyle.Fill;
                panel.Padding = new Padding(10);
                panel.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
                panel.RowStyles.Add(new RowStyle(SizeType.AutoSize));
                var details = new TextBox {
                    Text = text, ReadOnly = true, Multiline = true, WordWrap = true, ScrollBars = ScrollBars.Vertical,
                    Dock = DockStyle.Fill, AccessibleName = title
                };
                panel.Controls.Add(details, 0, 0);
                var close = ButtonText(action != null ? "取消" : "关闭");
                close.DialogResult = DialogResult.Cancel;
                var buttons = Flow(close);
                if (action != null)
                {
                    var commit = ButtonText(action);
                    commit.DialogResult = DialogResult.OK;
                    buttons.Controls.Add(commit);
                    dialog.AcceptButton = commit;
                }
                dialog.CancelButton = close;
                panel.Controls.Add(buttons, 0, 1);
                dialog.Controls.Add(panel);
                dialog.ActiveControl = close;
                return dialog.ShowDialog(this) == DialogResult.OK;
            }
        }

        void Log(string text)
        {
            if (InvokeRequired) { Invoke(new Action<string>(Log), text); return; }
            string entry = DateTime.Now.ToString("HH:mm:ss") + "  " + text;
            output.AppendText(entry + Environment.NewLine);
            try { Directory.CreateDirectory(data); File.AppendAllText(Path.Combine(data, "installer.log"), entry + Environment.NewLine); }
            catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException) { }
        }

        internal void SetVerificationGame(Game game)
        {
            hardware = new Hardware { Adapters = 2, Radeon = 2, Detected = true };
            FillGames(new[] { game }, game.Executable);
        }
    }
}
