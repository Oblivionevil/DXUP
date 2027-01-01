using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Data;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using Dxup.Shared;
using Microsoft.Win32;

namespace Dxup.Manager
{
    public partial class MainWindow : Window
    {
        readonly DxupInstall m_install;
        readonly GameDeployer m_deployer;
        readonly ObservableCollection<GameItem> m_games = new ObservableCollection<GameItem>();
        bool m_loading;

        public MainWindow(string[] args)
        {
            InitializeComponent();
            Theme.Attach(this);
            Theme.Changed += () => { foreach (var item in m_games) item.Notify(); ShowDetails(); };
            // The manager lives in the installation, next to bin\ and games.cfg.
            m_install = new DxupInstall(AppDomain.CurrentDomain.BaseDirectory);
            m_deployer = new GameDeployer(m_install);
            // The DLLs carry no beta number, this program does.
            var own = DxupVersion.Own;
            VersionText.Text = Loc.F("Version", own != null && m_install.DllVersion.StartsWith($"{own.Major}.{own.Minor}.{own.Patch}", StringComparison.Ordinal)
                ? own.Display : m_install.DllVersion);
            string registered = DxupInstall.RegisteredDir();
            NotInstalledBanner.Visibility = registered != null && GameDeployer.SameFolder(registered, m_install.Dir)
                ? Visibility.Collapsed : Visibility.Visible;

            FillOptions();
            // The upscaler and frame generation settings stay visible without
            // the upscalers' runtimes too: OptiScaler next to a game brings
            // AMD's (the hint says so).
            GameList.ItemsSource = m_games;
            m_view = CollectionViewSource.GetDefaultView(m_games);
            // The other lines of games.cfg (comments, other sections) stay
            // when the manager saves it.
            m_document = GamesConfig.LoadDocument(m_install.GamesConfigPath);
            var entries = m_document.Games;
            foreach (var entry in entries)
                m_games.Add(new GameItem(entry));
            TakeOverUserSaves();
            // The window shows at once; the folders are checked in the
            // background (a game's state reads its executable and DLLs).
            RefreshAll();
            if (m_games.Count != 0)
                GameList.SelectedIndex = 0;
            SourceInitialized += (s, e) => AcceptDroppedFiles();
            Loaded += async (s, e) =>
            {
                foreach (string arg in args.Where(a => a.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) && File.Exists(a)))
                    AddGame(arg, null, null);
                await Task.Run(() =>
                {
                    foreach (var entry in entries.Where(entry => entry.Enabled))
                        GameDeployer.CleanOldFiles(entry.Dir);
                });
            };
            Loaded += async (s, e) => await LoadAdapters();
            Loaded += async (s, e) => await CheckForUpdate();
        }

        readonly ICollectionView m_view;
        readonly GamesDocument m_document;
        int m_refresh;   // the newest refresh; an older one that ends later is dropped

        // ---- Settings lists ----

        void FillOptions()
        {
            Func<object, string> times = value => Convert.ToString(value, CultureInfo.InvariantCulture) + "x";
            Func<object, string> plain = value => Convert.ToString(value, CultureInfo.InvariantCulture);
            SetOptions(AnisotropyBox, times,
                new Option(Loc.T("OptGame"), null), new Option(Loc.T("OptOff"), 0), new Option("2x", 2),
                new Option("4x", 4), new Option("8x", 8), new Option("16x", 16));
            SetOptions(MsaaBox, times,
                new Option(Loc.T("OptGame"), null), new Option("2x", 2), new Option("4x", 4), new Option("8x", 8));
            SetOptions(ScopeBox, plain,
                new Option(Loc.T("OptScopeGeometry"), false), new Option(Loc.T("OptScopeAll"), true));
            SetOptions(SgssaaBox, plain,
                new Option(Loc.T("OptOff"), "off"), new Option(Loc.T("OptSgssaaAlpha"), "alpha"), new Option(Loc.T("OptSgssaaFull"), "true"));
            SetOptions(UpscalerBox, plain,
                new Option(Loc.T("OptOff"), "off"), new Option("NVIDIA DLSS", "dlss"), new Option("AMD FSR", "fsr"),
                new Option("Intel XeSS", "xess"), new Option(Loc.T("OptUpscalerDxup"), "dxup"));
            SetOptions(FrameGenBox, plain,
                new Option(Loc.T("OptOff"), "off"), new Option("AMD FSR", "fsr"), new Option("NVIDIA DLSS", "dlss"));
            SetOptions(FrameGenFramesBox, plain,
                new Option("2x", "2"), new Option("3x", "3"), new Option("4x", "4"), new Option("5x", "5"), new Option("6x", "6"),
                new Option(Loc.T("OptAuto"), "auto"));
            SetOptions(ReflexBox, plain,
                new Option(Loc.T("OptOff"), "off"), new Option(Loc.T("OptOn"), "on"), new Option(Loc.T("OptReflexBoost"), "boost"));
            Func<object, string> nits = value => Convert.ToString(value, CultureInfo.CurrentCulture) + " nits";
            Option Nits(int value) => new Option(nits(value), value);
            SetOptions(HdrPaperWhiteBox, nits, new Option(Loc.T("OptAuto"), null), Nits(100), Nits(150), Nits(200), Nits(250), Nits(300), Nits(400));
            SetOptions(HdrPeakBox, nits, new Option(Loc.T("OptAuto"), null), Nits(400), Nits(600), Nits(800), Nits(1000), Nits(1500), Nits(2000), Nits(4000));
            SetOptions(UpscalerQualityBox, plain,
                new Option(Loc.T("OptQualityNative"), "native"), new Option(Loc.T("OptQualityQuality"), "quality"),
                new Option(Loc.T("OptQualityBalanced"), "balanced"), new Option(Loc.T("OptQualityPerformance"), "performance"),
                new Option(Loc.T("OptQualityUltra"), "ultra"));
            SetOptions(VSyncBox, value => Loc.F("OptVSyncInterval", value),
                new Option(Loc.T("OptGame"), null), new Option(Loc.T("OptOff"), 0), new Option(Loc.T("OptOn"), 1));
            SetOptions(FramesBox, plain,
                new Option(Loc.T("OptGame"), null), new Option("1", 1), new Option("2", 2), new Option("3", 3), new Option("4", 4));
            SetOptions(LimiterBox, plain,
                new Option(Loc.T("OptOff"), null), new Option(Loc.T("OptAuto"), "auto"), new Option(Loc.T("OptLimiterLatency"), "latency"),
                new Option(Loc.T("OptLimiterSmooth"), "smooth"));
            SetOptions(RenderScaleBox, value => ((double)value).ToString("0.##", CultureInfo.CurrentCulture) + " %",
                new Option(Loc.T("OptOff"), null), new Option("90 %", 90.0), new Option("75 %", 75.0), new Option("67 %", 67.0),
                new Option("50 %", 50.0));
            SetOptions(SdrGammaBox, value => ((float)value).ToString("0.0#", CultureInfo.CurrentCulture),
                new Option(Loc.T("OptSdrGammaWindows"), null), new Option("2.0", 2.0f), new Option("2.2", 2.2f), new Option("2.4", 2.4f),
                new Option("2.6", 2.6f));
            AdapterBox.ItemsSource = AdapterOptions(null);
            SetOptions(SpoofBox, plain,
                new Option(Loc.T("OptRealGpu"), null), new Option("NVIDIA", "nvidia"), new Option("AMD", "amd"),
                new Option("Intel", "intel"));
            SetOptions(FloatBox, plain,
                new Option(Loc.T("OptAuto"), null), new Option(Loc.T("OptFloatStrict"), "strict"), new Option(Loc.T("OptFloatIeee"), "off"));
            SetOptions(NanDepthBox, plain,
                new Option(Loc.T("OptNanAuto"), null), new Option(Loc.T("OptNanDiscard"), "discard"), new Option(Loc.T("OptNanZero"), "zero"));
            SetOptions(CompilerBox, plain,
                new Option(Loc.T("OptCompilerDxup"), false), new Option(Loc.T("OptCompilerFxc"), true));
            SetOptions(D3d9WorkerBox, plain,
                new Option(Loc.T("OptAuto"), null), new Option(Loc.T("OptD3d9WorkerOn"), true), new Option(Loc.T("OptD3d9WorkerOff"), false));
            SetOptions(UavBox, plain,
                new Option(Loc.T("OptAuto"), null), new Option(Loc.T("OptUavRelaxed"), true), new Option(Loc.T("OptUavStrict"), false));
            SetOptions(LazyBox, plain,
                new Option(Loc.T("OptLazyAuto"), null), new Option(Loc.T("OptLazyOn"), true), new Option(Loc.T("OptLazyOff"), false));
            SetOptions(FastAnisotropyBox, plain,
                new Option(Loc.T("OptAuto"), null), new Option(Loc.T("OptFastAnisotropyOn"), true), new Option(Loc.T("OptFastAnisotropyOff"), false));
        }

        // The choices of each list. A value of games.cfg that is none of them
        // (msaaSamples = 16, maxFrameLatency = 8, renderScale = 0.8) is shown
        // as one more choice, so that saving another setting keeps it.
        readonly Dictionary<ComboBox, (Option[] presets, Func<object, string> text)> m_presets =
            new Dictionary<ComboBox, (Option[], Func<object, string>)>();

        void SetOptions(ComboBox box, Func<object, string> text, params Option[] presets)
        {
            m_presets[box] = (presets, text);
            box.ItemsSource = presets;
        }

        // The graphics cards Windows knows (WMI takes a moment: they come in
        // after the window shows).
        List<string> m_gpus = new List<string>();

        async Task LoadAdapters()
        {
            m_gpus = await Task.Run(() =>
            {
                var names = new List<string>();
                try
                {
                    using (var searcher = new System.Management.ManagementObjectSearcher("SELECT Name FROM Win32_VideoController"))
                    {
                        foreach (var gpu in searcher.Get())
                        {
                            string name = (gpu["Name"] as string)?.Trim();
                            if (!string.IsNullOrEmpty(name))
                                names.Add(name);
                        }
                    }
                }
                catch (Exception)
                {
                    // Without WMI only the game's choice and the one set.
                }
                return names;
            });
            bool loading = m_loading;
            m_loading = true;
            string current = Selected?.Entry.Settings.Adapter;
            AdapterBox.ItemsSource = AdapterOptions(current);
            Select(AdapterBox, current);
            m_loading = loading;
        }

        // By name; DXUP takes the first graphics card whose name contains the value.
        List<Option> AdapterOptions(string current)
        {
            var options = new List<Option> { new Option(Loc.T("OptGame"), null) };
            foreach (string name in m_gpus)
            {
                if (!options.Exists(o => Equals(o.Value, name.ToLowerInvariant())))
                    options.Add(new Option(name, name.ToLowerInvariant()));
            }
            if (!string.IsNullOrEmpty(current) && !options.Exists(o => Equals(o.Value, current)))
                options.Add(new Option(current, current));
            return options;
        }

        void Select(ComboBox box, object value)
        {
            if (m_presets.TryGetValue(box, out var list))
            {
                var (options, selected) = Option.Including(list.presets, value, list.text);
                box.ItemsSource = options;
                box.SelectedItem = selected;
                return;
            }
            foreach (Option option in box.ItemsSource)
            {
                if (Equals(option.Value, value))
                {
                    box.SelectedItem = option;
                    return;
                }
            }
            box.SelectedIndex = 0;
        }

        static T Value<T>(ComboBox box) => box.SelectedItem is Option option && option.Value is T value ? value : default(T);
        static int? IntValue(ComboBox box) => (box.SelectedItem as Option)?.Value as int?;
        static bool? BoolValue(ComboBox box) => (box.SelectedItem as Option)?.Value as bool?;

        GameItem Selected => GameList.SelectedItem as GameItem;

        // The global settings are shown instead of a game's (OnGlobal).
        bool m_global;

        // The settings the controls show and change: the global ones or the
        // selected game's (which hold the global ones it does not set itself).
        GameSettings Current => m_global ? m_document.Global.Settings : Selected?.Entry.Settings;

        void OnGlobal(object sender, RoutedEventArgs e)
        {
            m_global = true;
            GameList.SelectedItem = null;
            ShowDetails();
        }

        // Every setting of the shown settings back to its default: the global
        // ones to DXUP's, a game's to the global ones.
        void OnResetAll(object sender, RoutedEventArgs e)
        {
            if (Current == null)
                return;
            string question = m_global ? Loc.T("ConfirmResetGlobal") : Loc.F("ConfirmResetGame", Selected.Name);
            if (!Dialog.Show(this, question, Dialog.Kind.Question, Loc.T("Yes"), Loc.T("No")))
                return;
            if (m_global)
            {
                var before = m_document.Global.Settings;
                m_document.Global.Settings = new GameSettings();
                GameSettings.FollowGlobal(before, m_document.Global.Settings, m_games.Select(item => item.Entry.Settings));
            }
            else
            {
                Selected.Entry.Settings = m_document.Global.Settings.Clone();
            }
            Save();
            ShowDetails();
        }

        // Everything back to a fresh installation: DXUP out of every game's
        // folder (the files it replaced come back, as with Remove), every game
        // off the list, the global settings back to DXUP's defaults. A game
        // whose folder DXUP cannot be taken out of stays on the list.
        void OnResetEverything(object sender, RoutedEventArgs e)
        {
            if (!Dialog.Show(this, Loc.F("ConfirmResetEverything", m_games.Count), Dialog.Kind.Warning, Loc.T("Yes"), Loc.T("No")))
                return;
            var failed = new List<string>();
            foreach (var item in m_games.ToList())
            {
                if (item.Entry.Enabled && !m_deployer.Remove(item.Entry, m_games.Select(game => game.Entry), out string error))
                {
                    failed.Add(item.Name + ": " + error);
                    continue;
                }
                m_games.Remove(item);
            }
            m_document.Global.Settings = new GameSettings();
            m_document.Global.Extra.Clear();
            m_document.Global.Lines.Clear();
            m_global = false;
            Save();
            RefreshAll();
            UpdateEmptyText();
            ShowDetails();
            StatusText.Text = Loc.T("StatusResetEverything");
            if (failed.Count != 0)
                Error(Loc.F("ErrRemove", string.Join("\n", failed)));
        }

        // After a change of the global settings: the games that had them follow.
        void FollowGlobal(GameSettings before)
        {
            if (m_global && before != null)
                GameSettings.FollowGlobal(before, m_document.Global.Settings, m_games.Select(item => item.Entry.Settings));
        }

        // ---- List and details ----

        // The games' states, checked in the background.
        async void RefreshAll()
        {
            int refresh = ++m_refresh;
            UpdateEmptyText();
            var items = m_games.ToList();
            var states = await Task.Run(() => items.Select(item => CheckGame(item.Entry)).ToList());
            if (refresh != m_refresh)
                return;
            for (int i = 0; i < items.Count; i++)
                items[i].SetState(states[i].state, states[i].legacy);
            int outdated = m_games.Count(item => item.Known && item.State == GameState.Outdated);
            OutdatedBanner.Visibility = outdated != 0 ? Visibility.Visible : Visibility.Collapsed;
            OutdatedText.Text = Loc.F("OutdatedBanner", outdated);
            if (Selected != null && items.Contains(Selected))
                ShowDetails();
        }

        // A game's state and whether it gets the Direct3D 7-9 DLLs. A game
        // that cannot be checked (a folder that cannot be read) counts as
        // one whose folder is missing; the others are checked still.
        (GameState state, bool legacy) CheckGame(GameEntry entry)
        {
            try
            {
                return (m_deployer.State(entry), GameDeployer.DllsFor(entry).Count > DxupInstall.Dlls.Length);
            }
            catch (Exception)
            {
                return (entry.Enabled ? GameState.FolderMissing : GameState.Inactive, false);
            }
        }

        void UpdateEmptyText()
        {
            bool none = m_games.Count == 0, hidden = !none && m_view.IsEmpty;
            EmptyText.Text = Loc.T(hidden ? "NoMatch" : "NoGames");
            EmptyText.Visibility = none || hidden ? Visibility.Visible : Visibility.Collapsed;
        }

        // ---- Search ----

        void OnSearchChanged(object sender, TextChangedEventArgs e)
        {
            string search = SearchBox.Text.Trim();
            SearchHint.Visibility = SearchBox.Text.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
            m_view.Filter = search.Length == 0 ? null : (Predicate<object>)(item => ((GameItem)item).Matches(search));
            if (Selected == null && !m_view.IsEmpty)
                GameList.SelectedIndex = 0;
            UpdateEmptyText();
        }

        void OnSelectionChanged(object sender, SelectionChangedEventArgs e)
        {
            if (Selected != null)
                m_global = false;
            ShowDetails();
        }

        void ShowDetails()
        {
            var item = Selected;
            bool global = m_global && item == null;
            RemoveButton.IsEnabled = item != null;
            DetailPanel.Visibility = item != null || global ? Visibility.Visible : Visibility.Collapsed;
            SelectText.Visibility = item != null || global ? Visibility.Collapsed : Visibility.Visible;
            if (item == null && !global)
                return;
            m_loading = true;
            // The global settings: the same controls without what belongs to
            // one game (its folder, memory, diagnostics, the GPU it uses).
            GlobalHeader.Visibility = global ? Visibility.Visible : Visibility.Collapsed;
            foreach (UIElement element in new UIElement[] { GameHeader, Warnings, DiagnosticsSection })
                element.Visibility = global ? Visibility.Collapsed : Visibility.Visible;
            foreach (UIElement element in GpuIdentityRows())
                element.Visibility = global ? Visibility.Collapsed : Visibility.Visible;
            ResetHint.Text = Loc.T(global ? "ResetGlobalHint" : "ResetGameHint");
            if (global)
            {
                LoadSettings(m_document.Global.Settings);
                UpdateCheckBox.IsChecked = Updates.Enabled;
                UpdateBetasBox.IsChecked = Updates.Betas;
                MemorySection.Visibility = Visibility.Collapsed;
                LegacySection.Visibility = Visibility.Visible;
                UpdateEnabledControls();
                m_loading = false;
                return;
            }
            var entry = item.Entry;
            DetailIcon.Source = item.Icon;
            NameBox.Text = entry.Name;
            ExeText.Text = entry.ExePath;
            StateText.Text = item.StateText;
            StateBadge.Background = item.StateBrush;
            ToggleButton.Content = Loc.T(entry.Enabled ? "Deactivate" : "Activate");
            ToggleButton.Style = (Style)FindResource(entry.Enabled ? "Button" : "AccentButton");
            FixButton.Visibility = item.Known && (item.State == GameState.Outdated || item.State == GameState.Missing)
                ? Visibility.Visible : Visibility.Collapsed;
            FixButton.Content = Loc.T(item.State == GameState.Outdated ? "Update" : "Repair");
            ShowOptiScaler(entry);
            LoadSettings(entry.Settings);
            LegacySection.Visibility = item.UsesLegacy ? Visibility.Visible : Visibility.Collapsed;
            ShowLargeAddress(item);
            ShowDiagnostics(item);
            UpdateEnabledControls();
            ShowWarnings(item);
            m_loading = false;
        }

        // The rows of the GPU a game renders on and the one it sees, in the
        // display settings' grid: each game's own, not global.
        IEnumerable<UIElement> GpuIdentityRows()
        {
            var grid = (Grid)AdapterBox.Parent;
            int first = Grid.GetRow(AdapterBox);
            return grid.Children.OfType<UIElement>().Where(element => Grid.GetRow(element) >= first).ToList();
        }

        void LoadSettings(GameSettings settings)
        {
            Select(AnisotropyBox, settings.Anisotropy);
            // A bias beyond the slider's -2..2 widens it (to whole numbers,
            // so that its ticks stay on quarters) rather than being cut off.
            double lod = settings.LodBias ?? 0.0;
            LodSlider.Minimum = Math.Min(-2.0, Math.Floor(lod));
            LodSlider.Maximum = Math.Max(2.0, Math.Ceiling(lod));
            LodSlider.Value = lod;
            UpdateLodText();
            Select(MsaaBox, settings.MsaaSamples);
            ForceBox.IsChecked = settings.MsaaForce;
            Select(ScopeBox, settings.MsaaScopeAll);
            Select(SgssaaBox, settings.Sgssaa);
            Select(UpscalerBox, settings.Upscaler);
            Select(FrameGenBox, settings.FrameGeneration);
            Select(FrameGenFramesBox, settings.FrameGenerationFrames);
            Select(ReflexBox, settings.Reflex);
            HdrBox.IsChecked = settings.Hdr;
            Select(HdrPaperWhiteBox, settings.HdrPaperWhite);
            Select(HdrPeakBox, settings.HdrPeak);
            StartGuardBox.IsChecked = !settings.StartGuardOff;
            Select(UpscalerQualityBox, settings.UpscalerQuality);
            SpatialBox.IsChecked = settings.SpatialUpscale;
            Select(RenderScaleBox, settings.RenderScale);
            Select(SdrGammaBox, settings.SdrGamma);
            AlwaysOnTopBox.IsChecked = settings.AlwaysOnTop;
            AlwaysOnTopFocusBox.IsChecked = settings.AlwaysOnTopFocus;
            DisableWinKeyBox.IsChecked = settings.DisableWinKey;
            DisableAltTabBox.IsChecked = settings.DisableAltTab;
            HighPriorityBox.IsChecked = settings.HighPriority;
            HotkeyBox.Text = settings.AlwaysOnTopHotkey ?? GameSettings.DefaultHotkey;
            MenuBox.IsChecked = !settings.MenuOff;
            MenuKeyBox.Text = settings.MenuKey ?? GameSettings.DefaultMenuKey;
            if (!string.IsNullOrEmpty(settings.Adapter) && !((List<Option>)AdapterBox.ItemsSource).Exists(o => Equals(o.Value, settings.Adapter)))
                AdapterBox.ItemsSource = AdapterOptions(settings.Adapter);
            Select(AdapterBox, settings.Adapter);
            Select(SpoofBox, settings.SpoofVendor);
            SharpnessSlider.Value = settings.SpatialSharpness ?? DefaultSharpness;
            UpdateSharpnessText();
            SharpenSlider.Value = settings.Sharpen ?? 0.0;
            UpdateSharpenText();
            VendorIdBox.Text = settings.CustomVendorId ?? "";
            DeviceIdBox.Text = settings.CustomDeviceId ?? "";
            DeviceDescBox.Text = settings.CustomDeviceDesc ?? "";
            Select(FloatBox, settings.FloatEmulation);
            Select(NanDepthBox, settings.NanDepth);
            Select(CompilerBox, settings.FxcCompiler);
            Select(D3d9WorkerBox, settings.D3d9WorkerThread);
            D3d9DirectBox.IsChecked = settings.D3d9Direct;
            D3d8DirectBox.IsChecked = settings.D3d8Direct;
            DdrawDirectBox.IsChecked = settings.DdrawDirect;
            SubmitThreadBox.IsChecked = settings.SubmitThread;
            RecordThreadBox.IsChecked = settings.RecordThread;
            DirectBackBufferBox.IsChecked = settings.DirectBackBuffer;
            OutputMasksBox.IsChecked = settings.PixelOutputMasks;
            HoistingBox.IsChecked = settings.BarrierHoisting;
            Select(UavBox, settings.RelaxedUavBarriers);
            Select(LazyBox, settings.LazyTargets);
            Select(FastAnisotropyBox, settings.FastAnisotropy);
            Select(VSyncBox, settings.SyncInterval);
            Select(FramesBox, settings.MaxFrameLatency);
            LowLatencyBox.IsChecked = settings.LowLatency;
            Select(LimiterBox, settings.MaxFrameRate.HasValue ? settings.FrameLimiter : null);
            ShowFrameRate(settings);
            AsyncBox.IsChecked = settings.AsyncShaders;
            PrecompileBox.IsChecked = settings.ShaderPrecompile;
        }

        static string AntiCheatWarning(string antiCheat) =>
            antiCheat == GameDeployer.BattleNetAntiCheat ? Loc.T("WarnBattleNet") : Loc.F("WarnAntiCheat", antiCheat);

        void ShowWarnings(GameItem item)
        {
            Warnings.Children.Clear();
            var entry = item.Entry;
            if (entry.Enabled && StartGuard.IsNative(StartGuard.DefaultPath, entry.ExePath))
                AddStartGuardNotice(item);
            if (GameDeployer.HasLocalConfig(entry))
                AddWarning(Loc.T("WarnLocalConf"));
            string antiCheat = GameDeployer.AntiCheat(entry);
            if (antiCheat != null)
                AddWarning(AntiCheatWarning(antiCheat));
            var pe = PeFile.Read(entry.ExePath);
            if (pe != null && pe.ImportsDirect3D12Only)
                AddWarning(Loc.T("WarnD3D12"));
            if (entry.Enabled && GameDeployer.IsRunning(entry))
                AddWarning(Loc.T("WarnRunning"));
            if (entry.Enabled && Directory.Exists(entry.Dir) && DiagnosticMarkers.AnyOn(entry.Dir))
                AddWarning(Loc.T("WarnDiagnostics"));
        }

        // ---- Address space of 32-bit games ----

        void ShowLargeAddress(GameItem item)
        {
            var entry = item.Entry;
            bool? bit = LargeAddressAware.Get(entry.ExePath);
            MemorySection.Visibility = bit.HasValue ? Visibility.Visible : Visibility.Collapsed;
            if (!bit.HasValue)
                return;
            // The game's executable has the bit itself: nothing to choose.
            bool own = bit == true && !LargeAddressAware.SetByDxup(entry.ExePath);
            bool drm = !own && LargeAddressAware.SteamDrm(entry.ExePath);
            bool antiCheat = GameDeployer.AntiCheat(entry) != null;
            LaaBox.IsChecked = own || (entry.LargeAddressAware && !drm);
            LaaBox.IsEnabled = !own && !drm && (!antiCheat || entry.LargeAddressAware);
            LaaHint.Text = Loc.T(own ? "LaaOwn" : drm ? "LaaSteamDrm" : antiCheat ? "LaaAntiCheat" : "LaaHint");
        }

        // While DXUP is in the game's folder the executable changes at once;
        // else when DXUP goes in.
        void OnLaaChanged(object sender, RoutedEventArgs e)
        {
            if (m_loading || Selected == null)
                return;
            var entry = Selected.Entry;
            bool on = LaaBox.IsChecked == true;
            if (entry.Enabled)
            {
                try
                {
                    if (on)
                        LargeAddressAware.Enable(entry.ExePath);
                    else
                        LargeAddressAware.Disable(entry.ExePath);
                }
                catch (Exception ex)
                {
                    m_loading = true;
                    LaaBox.IsChecked = !on;
                    m_loading = false;
                    Error(Loc.F("ErrLaa", ex.Message));
                    return;
                }
            }
            entry.LargeAddressAware = on;
            Save();
            RefreshAll();
        }

        // ---- Diagnostics ----

        IEnumerable<CheckBox> DiagBoxes => DiagSwitches.Children.OfType<CheckBox>();

        void ShowDiagnostics(GameItem item)
        {
            var entry = item.Entry;
            bool active = entry.Enabled && Directory.Exists(entry.Dir);
            foreach (var box in DiagBoxes)
            {
                box.IsChecked = active && DiagnosticMarkers.IsOn(entry.Dir, (string)box.Tag);
                box.IsEnabled = active;
            }
            bool layer = DiagnosticMarkers.DebugLayerInstalled;
            DiagLayerMissing.Visibility = layer ? Visibility.Collapsed : Visibility.Visible;
            if (!layer)
                DiagLayerBox.IsEnabled = DiagGpuBox.IsEnabled = false;
            DiagInactive.Visibility = active ? Visibility.Collapsed : Visibility.Visible;
            bool recording = active && DiagnosticMarkers.AnyOn(entry.Dir);
            RecordButton.IsEnabled = active;
            RecordButton.Content = Loc.T(recording ? "DiagRecordStop" : "DiagRecord");
            RenderDocButton.Content = Loc.T(m_renderDoc.Value != null ? "DiagRenderDoc" : "DiagRenderDocGet");
            PixButton.Content = Loc.T(m_pix.Value != null ? "DiagPix" : "DiagPixGet");
            // PIX takes 64-bit programs only.
            bool is32Bit = PeFile.Read(entry.ExePath)?.Is32Bit == true;
            PixButton.IsEnabled = !is32Bit;
            PixButton.ToolTip = is32Bit ? Loc.T("DiagPix32") : null;
        }

        // One click for a bug report: the diagnostics that cost little enough
        // to play with (the debug layer only when Windows has it), from a
        // fresh start; pressed again, or after the package, they go off.
        static readonly string[] RecordMarkers =
            { DiagnosticMarkers.Log, DiagnosticMarkers.DebugLayer, DiagnosticMarkers.Exceptions, DiagnosticMarkers.FrameDump };

        void OnRecord(object sender, RoutedEventArgs e)
        {
            if (Selected == null)
                return;
            string dir = Selected.Entry.Dir;
            try
            {
                bool recording = DiagnosticMarkers.AnyOn(dir);
                DiagnosticMarkers.ClearAll(dir);
                DiagnosticMarkers.DeleteFrames(dir);
                if (!recording)
                {
                    foreach (string marker in RecordMarkers)
                    {
                        if (marker != DiagnosticMarkers.DebugLayer || DiagnosticMarkers.DebugLayerInstalled)
                            DiagnosticMarkers.Set(dir, marker, true);
                    }
                }
                ShowDetails();
                StatusText.Text = Loc.T(recording ? "StatusRecordStopped" : "StatusRecording");
            }
            catch (Exception ex) { Error(ex.Message); }
        }

        // For the buttons' labels; pressing one looks again.
        readonly Lazy<string> m_renderDoc = new Lazy<string>(Diagnostics.RenderDocPath);
        readonly Lazy<string> m_pix = new Lazy<string>(Diagnostics.PixPath);

        void OnDiagChanged(object sender, RoutedEventArgs e)
        {
            if (m_loading || Selected == null)
                return;
            var box = (CheckBox)sender;
            bool on = box.IsChecked == true;
            // GPU-based validation runs on the debug layer.
            m_loading = true;
            if (box == DiagGpuBox && on)
                DiagLayerBox.IsChecked = true;
            if (box == DiagLayerBox && !on)
                DiagGpuBox.IsChecked = false;
            m_loading = false;
            try
            {
                foreach (var each in DiagBoxes)
                    DiagnosticMarkers.Set(Selected.Entry.Dir, (string)each.Tag, each.IsChecked == true);
                // Saved frames are large: a new run starts without old ones, and
                // turning them off removes them.
                if (box == DiagFramesBox)
                    DiagnosticMarkers.DeleteFrames(Selected.Entry.Dir);
                StatusText.Text = Loc.T("StatusSaved");
            }
            catch (Exception ex)
            {
                Error(Loc.F("ErrSave", ex.Message));
            }
            ShowWarnings(Selected);
        }

        void OnDiagPackage(object sender, RoutedEventArgs e)
        {
            if (Selected == null)
                return;
            // One click: the zip goes to the desktop, Explorer shows it.
            var entry = Selected.Entry;
            string safeName = new string(entry.Name.Select(c => c < 128 && (char.IsLetterOrDigit(c) || c == '-') ? c : '_').ToArray());
            string folder = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
            if (string.IsNullOrEmpty(folder) || !Directory.Exists(folder))
                folder = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
            string zip = Path.Combine(folder, "DXUP-Diagnose-" + safeName + "-" + DateTime.Now.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture) + ".zip");
            Mouse.OverrideCursor = Cursors.Wait;
            string error;
            try { error = Diagnostics.CreatePackage(entry, GamesConfig.Format(new[] { entry }), m_install.DllVersion, zip); }
            finally { Mouse.OverrideCursor = null; }
            if (error != null)
            {
                Error(Loc.F("ErrPackage", error));
                return;
            }
            // Packed: the diagnostics go off and the saved frames go.
            try
            {
                DiagnosticMarkers.ClearAll(entry.Dir);
                DiagnosticMarkers.DeleteFrames(entry.Dir);
            }
            catch (Exception) { }
            ShowDetails();
            StatusText.Text = Loc.F("StatusPackage", zip);
            Process.Start("explorer.exe", "/select,\"" + zip + "\"");
        }

        void OnRenderDoc(object sender, RoutedEventArgs e)
        {
            if (Selected == null)
                return;
            string path = Diagnostics.RenderDocPath();
            if (path == null)
            {
                Unelevated.Start("https://renderdoc.org/");
                return;
            }
            try
            {
                Diagnostics.StartRenderDoc(path, Selected.Entry);
                StatusText.Text = Loc.T("StatusRenderDoc");
            }
            catch (Exception ex) { Error(ex.Message); }
        }

        void OnPix(object sender, RoutedEventArgs e)
        {
            if (Selected == null)
                return;
            string path = Diagnostics.PixPath();
            if (path == null)
            {
                Unelevated.Start("https://devblogs.microsoft.com/pix/download/");
                return;
            }
            try
            {
                Clipboard.SetText(Selected.Entry.ExePath);
                Diagnostics.StartPix(path, Selected.Entry);
                Dialog.Show(this, Loc.F("PixHowTo", Selected.Entry.ExePath), Dialog.Kind.Info);
            }
            catch (Exception ex) { Error(ex.Message); }
        }

        // DXUP stays out of a game whose last starts crashed: says so, and
        // turns it on again.
        void AddStartGuardNotice(GameItem item)
        {
            AddWarning(Loc.T("StartGuardNotice"));
            var text = (UIElement)((Border)Warnings.Children[Warnings.Children.Count - 1]).Child;
            var panel = new StackPanel();
            ((Border)Warnings.Children[Warnings.Children.Count - 1]).Child = panel;
            panel.Children.Add(text);
            var buttons = new WrapPanel { Margin = new Thickness(0, 6, 0, 0) };
            var again = new Button { Content = Loc.T("StartGuardAgain") };
            again.Click += (s, e) =>
            {
                try { StartGuard.Forget(StartGuard.DefaultPath, item.Entry.ExePath); }
                catch (Exception ex) { Error(ex.Message); }
                ShowDetails();
            };
            var package = new Button { Content = Loc.T("DiagPackage") };
            package.Click += OnDiagPackage;
            buttons.Children.Add(again);
            buttons.Children.Add(package);
            panel.Children.Add(buttons);
        }

        void AddWarning(string text)
        {
            var border = new Border
            {
                BorderThickness = new Thickness(1),
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(10, 6, 10, 6),
                Margin = new Thickness(0, 0, 0, 6),
                Child = new TextBlock { Text = text, TextWrapping = TextWrapping.Wrap },
            };
            border.SetResourceReference(Border.BackgroundProperty, "WarnBack");
            border.SetResourceReference(Border.BorderBrushProperty, "WarnBorder");
            Warnings.Children.Add(border);
        }

        void UpdateEnabledControls()
        {
            bool force = ForceBox.IsChecked == true;
            ScopeBox.IsEnabled = force;
            bool upscaler = (Value<string>(UpscalerBox) ?? "off") != "off";
            // Frame generation takes the upscaler's inputs.
            FrameGenBox.IsEnabled = upscaler;
            FrameGenFramesBox.Visibility = upscaler && Value<string>(FrameGenBox) == "dlss" ? Visibility.Visible : Visibility.Collapsed;
            // The render size (DXUP's own anti-aliasing, which games without TAA get).
            UpscalerQualityBox.IsEnabled = upscaler;
            // The sharpening of DXUP's upscale at Present.
            SharpnessSlider.IsEnabled = SpatialBox.IsChecked == true || (RenderScaleBox.SelectedItem as Option)?.Value != null;
            ShowMissingFiles();
        }

        // ---- The upscalers' files (UpscalerFiles) ----

        // What keeps the chosen upscaler or frame generation from running in
        // this game: files that are not there, or a 32-bit game.
        void ShowMissingFiles()
        {
            string upscaler = Value<string>(UpscalerBox) ?? "off";
            string frames = upscaler == "off" ? "off" : Value<string>(FrameGenBox) ?? "off";
            bool is32Bit = !m_global && Selected != null && PeFile.Read(Selected.Entry.ExePath)?.Is32Bit == true;
            bool makers = upscaler == "fsr" || upscaler == "xess" || upscaler == "dlss";
            m_missingFiles = is32Bit ? null : UpscalerFiles.Missing(m_install, m_global ? m_install.Dir : Selected?.Entry.Dir,
                new GameSettings { Upscaler = upscaler, FrameGeneration = frames });
            string text = is32Bit && (makers || frames != "off") ? Loc.T("Files32Bit")
                : m_missingFiles != null ? Loc.F("FilesMissing", m_missingFiles.Title) : null;
            FilesNotice.Visibility = text != null ? Visibility.Visible : Visibility.Collapsed;
            FilesNoticeText.Text = text ?? "";
            FilesButton.Visibility = m_missingFiles != null ? Visibility.Visible : Visibility.Collapsed;
        }

        RuntimeGroup m_missingFiles;

        void OnLoadFiles(object sender, RoutedEventArgs e)
        {
            new UpscalerFilesWindow(this, m_install, m_missingFiles).ShowDialog();
            ShowMissingFiles();
        }

        // ---- A newer DXUP (Updates) ----

        DxupRelease m_update;

        async Task CheckForUpdate()
        {
            UpdateBanner.Visibility = Visibility.Collapsed;
            var installed = DxupVersion.Own;
            if (!Updates.Enabled || installed == null || Updates.Postponed(DateTime.UtcNow))
                return;
            try
            {
                bool betas = Updates.Betas;
                m_update = await Task.Run(() => Updates.Check(installed, betas));
            }
            catch (Exception) { return; }   // no network, no notice
            if (m_update == null)
                return;
            UpdateText.Text = Loc.F("UpdateAvailable", m_update.Version.Display, installed.Display);
            UpdateBanner.Visibility = Visibility.Visible;
        }

        void OnUpdateNotes(object sender, RoutedEventArgs e) => Unelevated.Start(m_update.Page);

        void OnUpdateLater(object sender, RoutedEventArgs e)
        {
            Updates.Postpone(DateTime.UtcNow);
            UpdateBanner.Visibility = Visibility.Collapsed;
        }

        async void OnUpdateNow(object sender, RoutedEventArgs e)
        {
            UpdateButtons.IsEnabled = false;
            var release = m_update;
            try
            {
                var progress = new Progress<int>(percent => UpdateText.Text = Loc.F("UpdateLoading", release.Version.Display, percent));
                string setup = await Task.Run(() => Updates.DownloadSetup(release, progress, System.Threading.CancellationToken.None));
                Process.Start(setup);
                Close();
            }
            catch (Exception ex)
            {
                UpdateText.Text = Loc.F("UpdateFailed", ex.InnerException?.Message ?? ex.Message);
            }
            UpdateButtons.IsEnabled = true;
        }

        async void OnUpdateSettings(object sender, RoutedEventArgs e)
        {
            if (m_loading)
                return;
            Updates.Enabled = UpdateCheckBox.IsChecked == true;
            if (Updates.Betas != (UpdateBetasBox.IsChecked == true))
                Updates.Betas = UpdateBetasBox.IsChecked == true;
            await CheckForUpdate();
        }

        void UpdateLodText()
        {
            LodText.Text = LodSlider.Value == 0.0 ? Loc.T("OptGame") : LodSlider.Value.ToString("+0.00;-0.00", CultureInfo.CurrentCulture);
        }

        void ShowFrameRate(GameSettings settings)
        {
            FrameRateBox.Text = settings.MaxFrameRate?.ToString("0.##", CultureInfo.CurrentCulture) ?? "";
            FrameRateBox.IsEnabled = settings.MaxFrameRate.HasValue;
        }

        static float? ParseFrameRate(string text)
        {
            float rate;
            return float.TryParse(text, NumberStyles.Float, CultureInfo.CurrentCulture, out rate) && rate >= 1.0f && rate <= 10000.0f
                ? (float?)rate : null;
        }

        [System.Runtime.InteropServices.DllImport("user32.dll")]
        static extern IntPtr GetDC(IntPtr window);
        [System.Runtime.InteropServices.DllImport("user32.dll")]
        static extern int ReleaseDC(IntPtr window, IntPtr dc);
        [System.Runtime.InteropServices.DllImport("gdi32.dll")]
        static extern int GetDeviceCaps(IntPtr dc, int index);

        // 3 % below the main display's refresh: within its variable refresh range.
        static float DefaultFrameRate()
        {
            IntPtr dc = GetDC(IntPtr.Zero);
            int refresh = GetDeviceCaps(dc, 116);   // VREFRESH
            ReleaseDC(IntPtr.Zero, dc);
            return (float)Math.Floor((refresh > 1 ? refresh : 60) * 0.97);
        }

        // DXUP's sharpening when dxgi.upscaleSharpness is not set.
        const double DefaultSharpness = 0.2;

        void UpdateSharpnessText()
        {
            SharpnessText.Text = SharpnessSlider.Value == 0.0 ? Loc.T("OptOff") : SharpnessSlider.Value.ToString("0.00", CultureInfo.CurrentCulture);
        }

        void UpdateSharpenText()
        {
            SharpenText.Text = SharpenSlider.Value == 0.0 ? Loc.T("OptOff") : SharpenSlider.Value.ToString("0.00", CultureInfo.CurrentCulture);
        }

        // dxgi.sharpen: AMD RCAS at Present (0 off).
        void OnSharpenChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
        {
            if (SharpenText == null)
                return;
            UpdateSharpenText();
            if (m_loading || Current == null)
                return;
            var before = m_global ? Current.Clone() : null;
            Current.Sharpen = SharpenSlider.Value < 0.001 ? (float?)null : (float)SharpenSlider.Value;
            FollowGlobal(before);
            Save();
        }

        // ---- Editing ----

        void OnSettingChanged(object sender, RoutedEventArgs e)
        {
            UpdateEnabledControls();
            if (m_loading || Current == null)
                return;
            var settings = Current;
            var before = m_global ? settings.Clone() : null;
            settings.Anisotropy = IntValue(AnisotropyBox);
            settings.MsaaSamples = IntValue(MsaaBox);
            settings.MsaaForce = ForceBox.IsChecked == true;
            settings.MsaaScopeAll = Value<bool>(ScopeBox);
            settings.Sgssaa = Value<string>(SgssaaBox) ?? "off";
            settings.Upscaler = Value<string>(UpscalerBox) ?? "off";
            settings.FrameGeneration = Value<string>(FrameGenBox) ?? "off";
            settings.FrameGenerationFrames = Value<string>(FrameGenFramesBox) ?? "2";
            settings.Reflex = Value<string>(ReflexBox) ?? "off";
            settings.Hdr = HdrBox.IsChecked == true;
            settings.HdrPaperWhite = IntValue(HdrPaperWhiteBox);
            settings.HdrPeak = IntValue(HdrPeakBox);
            settings.StartGuardOff = StartGuardBox.IsChecked != true;
            settings.UpscalerQuality = Value<string>(UpscalerQualityBox) ?? "native";
            settings.SpatialUpscale = SpatialBox.IsChecked == true;
            settings.RenderScale = (RenderScaleBox.SelectedItem as Option)?.Value as double?;
            settings.SdrGamma = (SdrGammaBox.SelectedItem as Option)?.Value as float?;
            settings.AlwaysOnTop = AlwaysOnTopBox.IsChecked == true;
            settings.AlwaysOnTopFocus = AlwaysOnTopFocusBox.IsChecked == true;
            settings.DisableWinKey = DisableWinKeyBox.IsChecked == true;
            settings.DisableAltTab = DisableAltTabBox.IsChecked == true;
            settings.HighPriority = HighPriorityBox.IsChecked == true;
            // A key DXUP would not understand keeps the one before.
            string hotkey = HotkeyBox.Text.Trim();
            if (hotkey.Length == 0 || GameSettings.NormalizeHotkey(hotkey) != null || hotkey.Equals(GameSettings.DefaultHotkey, StringComparison.OrdinalIgnoreCase))
                settings.AlwaysOnTopHotkey = GameSettings.NormalizeHotkey(hotkey);
            settings.MenuOff = MenuBox.IsChecked != true;
            string menuKey = MenuKeyBox.Text.Trim();
            string normalizedMenuKey = GameSettings.NormalizeKeys(menuKey);
            if (menuKey.Length == 0 || normalizedMenuKey != null)
                settings.MenuKey = normalizedMenuKey == null || normalizedMenuKey == GameSettings.DefaultMenuKey ? null : normalizedMenuKey;
            settings.Adapter = Value<string>(AdapterBox);
            settings.SpoofVendor = Value<string>(SpoofBox);
            // Ids DXUP cannot read are left out (the box shows what is kept).
            settings.CustomVendorId = GameSettings.ParseHex(VendorIdBox.Text);
            settings.CustomDeviceId = GameSettings.ParseHex(DeviceIdBox.Text);
            string desc = GameSettings.BeforeComment(DeviceDescBox.Text);
            settings.CustomDeviceDesc = desc.Length > 0 ? desc : null;
            settings.FloatEmulation = Value<string>(FloatBox);
            settings.NanDepth = Value<string>(NanDepthBox);
            settings.FxcCompiler = Value<bool>(CompilerBox);
            settings.D3d9WorkerThread = BoolValue(D3d9WorkerBox);
            settings.D3d9Direct = D3d9DirectBox.IsChecked == true;
            settings.D3d8Direct = D3d8DirectBox.IsChecked == true;
            settings.DdrawDirect = DdrawDirectBox.IsChecked == true;
            settings.SubmitThread = SubmitThreadBox.IsChecked == true;
            settings.RecordThread = RecordThreadBox.IsChecked == true;
            settings.DirectBackBuffer = DirectBackBufferBox.IsChecked == true;
            settings.PixelOutputMasks = OutputMasksBox.IsChecked == true;
            settings.BarrierHoisting = HoistingBox.IsChecked == true;
            settings.RelaxedUavBarriers = BoolValue(UavBox);
            settings.LazyTargets = BoolValue(LazyBox);
            settings.FastAnisotropy = BoolValue(FastAnisotropyBox);
            settings.SyncInterval = IntValue(VSyncBox);
            settings.MaxFrameLatency = IntValue(FramesBox);
            settings.LowLatency = LowLatencyBox.IsChecked == true;
            // A limiter needs a rate: what was typed, else just below the display's.
            string limiter = Value<string>(LimiterBox);
            settings.FrameLimiter = limiter ?? "auto";
            settings.MaxFrameRate = limiter == null ? null
                : ParseFrameRate(FrameRateBox.Text) ?? settings.MaxFrameRate ?? DefaultFrameRate();
            m_loading = true;
            ShowFrameRate(settings);
            m_loading = false;
            settings.AsyncShaders = AsyncBox.IsChecked == true;
            settings.ShaderPrecompile = PrecompileBox.IsChecked == true;
            // Forcing MSAA needs a sample count.
            if (settings.MsaaForce && !settings.MsaaSamples.HasValue)
            {
                settings.MsaaSamples = 4;
                m_loading = true;
                Select(MsaaBox, 4);
                m_loading = false;
            }
            m_loading = true;
            HotkeyBox.Text = settings.AlwaysOnTopHotkey ?? GameSettings.DefaultHotkey;
            MenuKeyBox.Text = settings.MenuKey ?? GameSettings.DefaultMenuKey;
            VendorIdBox.Text = settings.CustomVendorId ?? "";
            DeviceIdBox.Text = settings.CustomDeviceId ?? "";
            DeviceDescBox.Text = settings.CustomDeviceDesc ?? "";
            m_loading = false;
            FollowGlobal(before);
            Save();
        }

        void OnSettingKeyDown(object sender, KeyEventArgs e)
        {
            if (e.Key == Key.Enter)
                OnSettingChanged(sender, e);
        }

        void OnSharpnessChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
        {
            if (SharpnessText == null)
                return;
            UpdateSharpnessText();
            if (m_loading || Current == null)
                return;
            var before = m_global ? Current.Clone() : null;
            Current.SpatialSharpness = Math.Abs(SharpnessSlider.Value - DefaultSharpness) < 0.001
                ? (float?)null : (float)SharpnessSlider.Value;
            FollowGlobal(before);
            Save();
        }

        void OnLodChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
        {
            if (LodText == null)
                return;
            UpdateLodText();
            if (m_loading || Current == null)
                return;
            var before = m_global ? Current.Clone() : null;
            Current.LodBias = LodSlider.Value == 0.0 ? (float?)null : (float)LodSlider.Value;
            FollowGlobal(before);
            Save();
        }

        void OnNameChanged(object sender, RoutedEventArgs e)
        {
            if (m_loading || Selected == null || NameBox.Text.Trim().Length == 0 || NameBox.Text == Selected.Entry.Name)
                return;
            Selected.Entry.Name = NameBox.Text.Trim();
            Selected.Notify();
            Save();
        }

        void OnNameKeyDown(object sender, KeyEventArgs e)
        {
            if (e.Key == Key.Enter)
                OnNameChanged(sender, e);
        }

        // What DXUP's in-game menu saved comes into games.cfg and out of its
        // own file, which keeps the settings of games that are not in the list.
        void TakeOverUserSaves()
        {
            try
            {
                string path = GamesConfig.UserSavesPath;
                if (!File.Exists(path))
                    return;
                int changed = GamesConfig.TakeOverUserSaves(File.ReadAllText(path), m_games.Select(item => item.Entry), out string left);
                if (changed == 0 || !Save())
                    return;
                if (left == null)
                    File.Delete(path);
                else
                    File.WriteAllText(path, left);
            }
            catch (Exception)
            {
                // Next time; DXUP reads the file meanwhile.
            }
        }

        bool Save()
        {
            try
            {
                GamesConfig.Save(m_install.GamesConfigPath, m_games.Select(item => item.Entry), m_document);
                StatusText.Text = Loc.T("StatusSaved");
                return true;
            }
            catch (Exception e)
            {
                Error(Loc.F("ErrSave", e.Message));
                return false;
            }
        }

        // ---- DXUP in a game's folder ----

        void OnToggle(object sender, RoutedEventArgs e)
        {
            var item = Selected;
            if (item == null)
                return;
            var entry = item.Entry;
            if (entry.Enabled)
            {
                if (!m_deployer.Remove(entry, m_games.Select(game => game.Entry), out string error))
                {
                    Error(Loc.F("ErrRemove", error));
                    return;
                }
                entry.Enabled = false;
            }
            else
            {
                if (!m_deployer.Install(entry, out string error))
                {
                    Error(Loc.F("ErrInstall", error));
                    return;
                }
                entry.Enabled = true;
            }
            Save();
            RefreshAll();
        }

        void OnFix(object sender, RoutedEventArgs e)
        {
            var item = Selected;
            if (item == null)
                return;
            if (!m_deployer.Install(item.Entry, out string error))
                Error(Loc.F("ErrInstall", error));
            RefreshAll();
        }

        void OnUpdateAll(object sender, RoutedEventArgs e)
        {
            int updated = 0;
            var errors = new StringBuilder();
            foreach (var item in m_games.Where(game => game.State == GameState.Outdated || game.State == GameState.Missing))
            {
                if (m_deployer.Install(item.Entry, out string error))
                    updated++;
                else
                    errors.AppendLine(item.Name + ": " + error);
            }
            RefreshAll();
            StatusText.Text = Loc.F("StatusUpdated", updated);
            if (errors.Length != 0)
                Error(Loc.F("ErrInstall", errors.ToString()));
        }

        // ---- OptiScaler in a game's folder (OptiScalerInstaller) ----

        void ShowOptiScaler(GameEntry entry)
        {
            string version = entry.ValidPath && Directory.Exists(entry.Dir) ? OptiScalerInstaller.InstalledVersion(entry.Dir) : null;
            OptiScalerButton.Content = version != null ? Loc.F("OptiInstalled", version) : Loc.T("OptiInstall");
        }

        void OnOptiScaler(object sender, RoutedEventArgs e)
        {
            var item = Selected;
            if (item == null)
                return;
            var entry = item.Entry;
            if (!GameDeployer.FolderExists(entry))
            {
                Error(Loc.T("OptiNoFolder"));
                return;
            }
            if (PeFile.Read(entry.ExePath)?.Is64Bit != true)
            {
                Error(Loc.T("Opti32Bit"));
                return;
            }
            if (GameDeployer.IsRunning(entry))
            {
                Error(Loc.T("OptiRunning"));
                return;
            }
            new OptiScalerWindow(this, entry.Dir).ShowDialog();
            ShowOptiScaler(entry);
        }

        void OnOpenFolder(object sender, RoutedEventArgs e)
        {
            if (Selected != null && Directory.Exists(Selected.Entry.Dir))
                Process.Start("explorer.exe", "\"" + Selected.Entry.Dir + "\"");
        }

        void OnRemove(object sender, RoutedEventArgs e)
        {
            var item = Selected;
            if (item == null)
                return;
            if (!Dialog.Show(this, Loc.F("ConfirmRemove", item.Name), Dialog.Kind.Question, Loc.T("Yes"), Loc.T("No")))
                return;
            if (item.Entry.Enabled && !m_deployer.Remove(item.Entry, m_games.Select(game => game.Entry), out string error))
            {
                Error(Loc.F("ErrRemove", error));
                return;
            }
            m_games.Remove(item);
            Save();
            RefreshAll();
            StatusText.Text = Loc.F("StatusRemoved", item.Name);
        }

        // ---- Adding games ----

        void OnAdd(object sender, RoutedEventArgs e)
        {
            var dialog = new OpenFileDialog { Filter = Loc.T("ExeFilter"), CheckFileExists = true };
            if (dialog.ShowDialog(this) == true)
                AddGame(dialog.FileName, null, null);
        }

        void OnFind(object sender, RoutedEventArgs e)
        {
            var window = new FinderWindow(m_games.Select(item => item.Entry).ToList()) { Owner = this };
            if (window.ShowDialog() != true)
                return;
            foreach (var choice in window.Chosen)
                AddGame(choice.exe, choice.game.Name, choice.game.Id);
        }

        // Adds a game by its executable and puts DXUP into its folder.
        public void AddGame(string exePath, string name, string appId)
        {
            exePath = Path.GetFullPath(exePath);
            string dir = Path.GetDirectoryName(exePath);
            string exe = Path.GetFileName(exePath);
            var existing = m_games.FirstOrDefault(item => GameDeployer.SameFolder(item.Entry.Dir, dir)
                && string.Equals(item.Entry.Exe, exe, StringComparison.OrdinalIgnoreCase));
            if (existing != null)
            {
                GameList.SelectedItem = existing;
                return;
            }
            if (exePath.IndexOf(@"\WindowsApps\", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                Error(Loc.T("ErrStore"));
                return;
            }
            var pe = PeFile.Read(exePath);
            if (pe == null)
            {
                Error(Loc.F("ErrNotExe", exe));
                return;
            }
            if (!pe.Is64Bit && !pe.Is32Bit)
            {
                Error(Loc.F("ErrArchitecture", exe));
                return;
            }
            // A new game starts with the global settings.
            var entry = new GameEntry { Dir = dir, Exe = exe, AppId = appId ?? "", Name = name ?? GameName(exePath),
                                        Settings = m_document.Global.Settings.Clone() };
            if (pe.ImportsDirect3D12Only && !Confirm(Loc.T("WarnD3D12")))
                return;
            string antiCheat = GameDeployer.AntiCheat(entry);
            if (antiCheat != null && !Confirm(AntiCheatWarning(antiCheat)))
                return;

            // A dxup.conf of the game's folder would take precedence: its
            // settings move into games.cfg. It is renamed once they are
            // saved there; until then it stays as it was.
            string conf = Path.Combine(dir, "dxup.conf");
            bool importing = false;
            if (File.Exists(conf))
            {
                try
                {
                    GamesConfig.Import(entry, File.ReadAllText(conf));
                    importing = true;
                }
                catch (Exception) { }
            }

            if (!m_deployer.Install(entry, out string error))
            {
                Error(Loc.F("ErrInstall", error));
                return;
            }
            entry.Enabled = true;
            var item = new GameItem(entry);
            m_games.Add(item);
            bool saved = Save();
            bool imported = false;
            if (importing && saved)
            {
                try
                {
                    File.Move(conf, FreeName(conf + ".imported"));
                    imported = true;
                }
                catch (Exception) { }
            }
            RefreshAll();
            GameList.SelectedItem = item;
            StatusText.Text = Loc.F("StatusAdded", entry.Name) + (imported ? "  " + Loc.T("Imported") : "");
        }

        // The path, or with .2, .3 ... when a file has it (an earlier import).
        static string FreeName(string path)
        {
            string name = path;
            for (int number = 2; File.Exists(name); number++)
                name = path + "." + number.ToString(CultureInfo.InvariantCulture);
            return name;
        }

        static string GameName(string exePath)
        {
            try
            {
                var info = FileVersionInfo.GetVersionInfo(exePath);
                foreach (string name in new[] { info.ProductName, info.FileDescription })
                {
                    if (!string.IsNullOrWhiteSpace(name) && name.Length < 60)
                        return name.Trim();
                }
            }
            catch (Exception) { }
            return Path.GetFileNameWithoutExtension(exePath);
        }

        bool Confirm(string text) =>
            Dialog.Show(this, Loc.F("ConfirmContinue", text), Dialog.Kind.Warning, Loc.T("Yes"), Loc.T("No"));

        void Error(string text) => Dialog.Show(this, text, Dialog.Kind.Error);

        // ---- Drag and drop from Explorer ----

        // Explorer runs without elevation: OLE drag and drop into this
        // elevated window is blocked, WM_DROPFILES is let through.
        void AcceptDroppedFiles()
        {
            IntPtr hwnd = new WindowInteropHelper(this).Handle;
            foreach (int message in new[] { NativeMethods.WM_DROPFILES, NativeMethods.WM_COPYDATA, NativeMethods.WM_COPYGLOBALDATA })
                NativeMethods.ChangeWindowMessageFilterEx(hwnd, message, NativeMethods.MSGFLT_ALLOW, IntPtr.Zero);
            NativeMethods.DragAcceptFiles(hwnd, true);
            HwndSource.FromHwnd(hwnd)?.AddHook(WndProc);
        }

        IntPtr WndProc(IntPtr hwnd, int message, IntPtr wParam, IntPtr lParam, ref bool handled)
        {
            if (message != NativeMethods.WM_DROPFILES)
                return IntPtr.Zero;
            var files = new List<string>();
            int count = NativeMethods.DragQueryFile(wParam, -1, null, 0);
            for (int i = 0; i < count; i++)
            {
                var name = new StringBuilder(32768);
                if (NativeMethods.DragQueryFile(wParam, i, name, name.Capacity) > 0)
                    files.Add(name.ToString());
            }
            NativeMethods.DragFinish(wParam);
            handled = true;
            Dispatcher.BeginInvoke(new Action(() =>
            {
                foreach (string file in files.Where(f => f.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)))
                    AddGame(file, null, null);
            }));
            return IntPtr.Zero;
        }
    }
}
