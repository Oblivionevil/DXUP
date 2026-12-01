using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Automation;
using System.Windows.Controls;
using System.Windows.Media;
using Dxup.Shared;
using Microsoft.Win32;

namespace Dxup.Manager
{
    // "Install OptiScaler": the newest release from GitHub or an archive the
    // user picks, or removal (OptiScalerInstaller does the work).
    sealed class OptiScalerWindow : Window
    {
        readonly string m_gameDir;
        readonly TextBlock m_status = new TextBlock { TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 12, 0, 0), MaxWidth = 480 };
        readonly ProgressBar m_progress = new ProgressBar { Height = 6, Margin = new Thickness(0, 8, 0, 0), Visibility = Visibility.Collapsed };
        readonly StackPanel m_buttons = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 16, 0, 0) };

        public OptiScalerWindow(Window owner, string gameDir)
        {
            m_gameDir = gameDir;
            Title = "OptiScaler";
            Owner = owner;
            SizeToContent = SizeToContent.WidthAndHeight;
            ResizeMode = ResizeMode.NoResize;
            ShowInTaskbar = false;
            WindowStartupLocation = WindowStartupLocation.CenterOwner;
            FontFamily = new FontFamily("Segoe UI");
            FontSize = 13;
            SetResourceReference(BackgroundProperty, "Panel");
            SetResourceReference(ForegroundProperty, "Text");
            Theme.Attach(this);

            var body = new StackPanel { Margin = new Thickness(22, 20, 22, 18) };
            body.Children.Add(new TextBlock { Text = Loc.T("OptiDialogTitle"), FontSize = 16, FontWeight = FontWeights.SemiBold });
            body.Children.Add(new TextBlock { Text = Loc.T("OptiDialogText"), TextWrapping = TextWrapping.Wrap, MaxWidth = 480, Margin = new Thickness(0, 8, 0, 0) });
            string version = OptiScalerInstaller.InstalledVersion(gameDir);
            m_status.Text = version != null ? Loc.F("OptiCurrent", version) : Loc.T("OptiNone");
            body.Children.Add(m_status);
            body.Children.Add(m_progress);
            if (version != null)
                body.Children.Add(SettingsPanel());

            var latest = AddButton(Loc.T("OptiLatest"), true, async () => await InstallLatest());
            AddButton(Loc.T("OptiArchive"), false, async () => await InstallArchive());
            if (version != null)
                AddButton(Loc.T("OptiRemove"), false, () => { Remove(); return Task.CompletedTask; });
            var close = new Button { Content = Loc.T("OptiClose"), IsCancel = true, MinWidth = 80 };
            close.Click += (s, e) => Close();
            m_buttons.Children.Add(close);
            body.Children.Add(m_buttons);
            Content = body;
            latest.Focus();
        }

        // OptiScaler's settings that matter with DXUP, in the game's
        // OptiScaler.ini (each change is saved at once; "default" is
        // OptiScaler's own, written as "auto").
        sealed class Setting
        {
            public string Section, Key, Label;
            public Option[] Options;
        }

        static Option O(string text, string value) => new Option(text, value);
        static Option Default() => new Option(Loc.T("OptiDefault"), OptiScalerIni.Auto);
        static Option[] Switch() => new[] { Default(), O(Loc.T("OptOn"), "true"), O(Loc.T("OptOff"), "false") };
        static Option[] Numbers(params string[] values)
        {
            var options = new List<Option> { Default() };
            foreach (string value in values)
                options.Add(O(value, value));
            return options.ToArray();
        }

        static Setting S(string section, string key, string label, params Option[] options) =>
            new Setting { Section = section, Key = key, Label = label, Options = options };

        static (string group, Setting[] settings)[] Settings() => new[]
        {
            ("OptiGroupUpscaler", new[]
            {
                S("Upscalers", "Dx12Upscaler", "OptiUpscaler", Default(), O("AMD FSR 3.1 / FSR 4", "fsr31"), O("Intel XeSS", "xess"),
                  O("NVIDIA DLSS", "dlss"), O("AMD FSR 2.2", "fsr22"), O("AMD FSR 2.1", "fsr21")),
                S("FSR", "UpscalerIndex", "OptiFsrVersion", Default(), O("FSR 4", "0"), O("FSR 3.1", "1"), O("FSR 2.3", "2")),
                S("FSR", "Fsr4Preset", "OptiFsr4Preset", Default(), O(Loc.T("OptiPreset0"), "0"), O(Loc.T("OptiPreset1"), "1"),
                  O(Loc.T("OptiPreset2"), "2"), O(Loc.T("OptiPreset3"), "3"), O(Loc.T("OptiPreset4"), "4"), O(Loc.T("OptiPreset5"), "5")),
                S("FSR", "Fsr4EnableWatermark", "OptiWatermark", Switch()),
            }),
            ("OptiGroupFrameGen", new[]
            {
                S("FrameGen", "Enabled", "OptiFgEnabled", Switch()),
                S("FrameGen", "FGInput", "OptiFgInput", Default(), O(Loc.T("OptiFgFromDxup"), "fsrfg"),
                  O(Loc.T("OptiFgFromUpscaler"), "upscaler"), O(Loc.T("OptOff"), "nofg")),
                S("FrameGen", "FGOutput", "OptiFgOutput", Default(), O("AMD FSR Frame Generation", "fsrfg"), O("Intel XeFG", "xefg"),
                  O(Loc.T("OptOff"), "nofg")),
                S("XeFG", "InterpolationCount", "OptiXefgCount", Default(), O("2x", "1"), O("3x", "2"), O("4x", "3")),
                S("OptiFG", "HUDFix", "OptiHudFix", Switch()),
                S("Framerate", "FramerateLimit", "OptiFpsLimit", Default(), O(Loc.T("OptOff"), "0.0"), O("60", "60.0"), O("90", "90.0"),
                  O("120", "120.0"), O("144", "144.0"), O("165", "165.0"), O("240", "240.0")),
            }),
            ("OptiGroupSharpness", new[]
            {
                S("Sharpness", "OverrideSharpness", "OptiOverrideSharpness", Switch()),
                S("Sharpness", "Sharpness", "OptiSharpness", Numbers("0.0", "0.1", "0.2", "0.3", "0.4", "0.5", "0.6", "0.7", "0.8", "0.9", "1.0")),
                S("CAS", "Enabled", "OptiRcas", Switch()),
                S("UpscaleRatio", "UpscaleRatioOverrideEnabled", "OptiRatioOverride", Switch()),
                S("UpscaleRatio", "UpscaleRatioOverrideValue", "OptiRatio", Numbers("1.0", "1.3", "1.5", "1.7", "2.0", "2.5", "3.0")),
                S("OutputScaling", "Enabled", "OptiOutputScaling", Switch()),
                S("OutputScaling", "Multiplier", "OptiOutputMultiplier", Numbers("1.25", "1.5", "1.75", "2.0", "2.5", "3.0")),
            }),
            ("OptiGroupMenu", new[]
            {
                S("Menu", "OverlayMenu", "OptiMenu", Switch()),
                S("Menu", "ShortcutKey", "OptiMenuKey", Default(), O(Loc.T("KeyInsert"), "0x2D"), O(Loc.T("KeyDelete"), "0x2E"),
                  O(Loc.T("KeyEnd"), "0x23"), O("F9", "0x78"), O("F10", "0x79"), O("F11", "0x7A")),
                S("Menu", "Scale", "OptiMenuScale", Numbers("0.75", "1.0", "1.25", "1.5", "2.0")),
                S("Menu", "ShowFps", "OptiShowFps", Switch()),
                S("Log", "LogToFile", "OptiLogToFile", Switch()),
                S("Log", "LogLevel", "OptiLogLevel", Default(), O("Trace", "0"), O("Debug", "1"), O("Info", "2"), O("Warning", "3"), O("Error", "4")),
            }),
        };

        UIElement SettingsPanel()
        {
            OptiScalerIni ini;
            try { ini = OptiScalerIni.Load(m_gameDir); }
            catch (Exception ex) { return new TextBlock { Text = Loc.F("OptiIniFailed", ex.Message), TextWrapping = TextWrapping.Wrap, MaxWidth = 480 }; }
            var grid = new Grid { Margin = new Thickness(0, 4, 12, 0) };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(210) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            void Row(UIElement element, int column, int span = 1)
            {
                if (column == 0)
                    grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                Grid.SetRow(element, grid.RowDefinitions.Count - 1);
                Grid.SetColumn(element, column);
                Grid.SetColumnSpan(element, span);
                grid.Children.Add(element);
            }
            var hint = new TextBlock { Text = Loc.T("OptiSettingsHint"), TextWrapping = TextWrapping.Wrap, FontSize = 11, MaxWidth = 470, HorizontalAlignment = HorizontalAlignment.Left };
            hint.SetResourceReference(TextBlock.ForegroundProperty, "Muted");
            Row(hint, 0, 2);
            foreach (var (group, settings) in Settings())
            {
                Row(new TextBlock { Text = Loc.T(group), FontWeight = FontWeights.SemiBold, Margin = new Thickness(0, 14, 0, 2) }, 0, 2);
                foreach (Setting setting in settings)
                {
                    Row(new TextBlock { Text = Loc.T(setting.Label), Margin = new Thickness(0, 8, 12, 0), VerticalAlignment = VerticalAlignment.Center }, 0);
                    var box = new ComboBox { DisplayMemberPath = "Text", HorizontalAlignment = HorizontalAlignment.Left, MinWidth = 200, Margin = new Thickness(0, 6, 0, 0) };
                    AutomationProperties.SetName(box, Loc.T(setting.Label));
                    // The file's value; OptiScaler writes some differently (0x2d, 60, True).
                    string current = ini.Get(setting.Section, setting.Key);
                    Option known = Array.Find(setting.Options, o => SameValue((string)o.Value, current));
                    var (options, selected) = Option.Including(setting.Options, known != null ? known.Value : current, value => (string)value);
                    box.ItemsSource = options;
                    box.SelectedItem = selected;
                    box.SelectionChanged += (s, e) =>
                    {
                        if (!(box.SelectedItem is Option option))
                            return;
                        try
                        {
                            ini.Set(setting.Section, setting.Key, (string)option.Value);
                            ini.Save(m_gameDir);
                        }
                        catch (Exception ex) { Fail(Loc.F("OptiIniFailed", ex.Message)); }
                    };
                    Row(box, 1);
                }
            }
            return new ScrollViewer
            {
                Content = grid,
                MaxHeight = 520,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                Margin = new Thickness(0, 12, 0, 0),
            };
        }

        // Equal as OptiScaler reads them: ignoring case, numbers by value
        // (hex keys as hex).
        internal static bool SameValue(string a, string b)
        {
            if (string.Equals(a, b, StringComparison.OrdinalIgnoreCase))
                return true;
            bool Number(string text, out double value)
            {
                value = 0;
                text = text.Trim();
                if (text.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
                {
                    bool ok = long.TryParse(text.Substring(2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out long hex);
                    value = hex;
                    return ok;
                }
                return double.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out value);
            }
            return Number(a, out double x) && Number(b, out double y) && x == y;
        }

        Button AddButton(string text, bool accent, Func<Task> action)
        {
            var button = new Button { Content = text, MinWidth = 80 };
            if (accent)
                button.SetResourceReference(StyleProperty, "AccentButton");
            button.Click += async (s, e) =>
            {
                m_buttons.IsEnabled = false;
                try { await action(); }
                catch (Exception ex) { Fail(ex.Message); }
                finally { m_buttons.IsEnabled = true; }
            };
            m_buttons.Children.Add(button);
            return button;
        }

        static string TempFolder()
        {
            string folder = Path.Combine(Path.GetTempPath(), "dxup_optiscaler_" + Guid.NewGuid().ToString("N").Substring(0, 8));
            Directory.CreateDirectory(folder);
            return folder;
        }

        async Task InstallLatest()
        {
            string temp = TempFolder();
            try
            {
                m_status.Text = Loc.T("OptiSearching");
                var release = await OptiScalerInstaller.FindLatest();
                m_status.Text = Loc.F("OptiDownloading", release.Key);
                m_progress.Visibility = Visibility.Visible;
                m_progress.Value = 0;
                string archive = Path.Combine(temp, release.Key);
                await OptiScalerInstaller.Download(release.Value, archive, new Progress<int>(p => m_progress.Value = p));
                await Install(archive, temp);
            }
            finally
            {
                m_progress.Visibility = Visibility.Collapsed;
                TryDelete(temp);
            }
        }

        async Task InstallArchive()
        {
            var dialog = new OpenFileDialog { Filter = Loc.T("OptiArchiveFilter") + "|*.zip;*.7z", CheckFileExists = true };
            if (dialog.ShowDialog(this) != true)
                return;
            string temp = TempFolder();
            try { await Install(dialog.FileName, temp); }
            finally { TryDelete(temp); }
        }

        async Task Install(string archive, string temp)
        {
            m_status.Text = Loc.T("OptiUnpacking");
            int count = await Task.Run(() =>
            {
                string source = OptiScalerInstaller.Extract(archive, Path.Combine(temp, "files"));
                return OptiScalerInstaller.Install(source, m_gameDir);
            });
            string version = OptiScalerInstaller.InstalledVersion(m_gameDir) ?? "?";
            m_status.Text = Loc.F("OptiDone", version, count);
            Dialog.Show(this, Loc.F("OptiDone", version, count) + "\n\n" + Loc.T("OptiDoneHint"), Dialog.Kind.Info);
            Close();
        }

        void Remove()
        {
            if (!Dialog.Show(this, Loc.T("OptiRemoveConfirm"), Dialog.Kind.Question, Loc.T("Yes"), Loc.T("No")))
                return;
            OptiScalerInstaller.Remove(m_gameDir);
            Close();
        }

        void Fail(string message)
        {
            m_status.Text = Loc.F("OptiFailed", message);
            Dialog.Show(this, Loc.F("OptiFailed", message), Dialog.Kind.Error);
        }

        static void TryDelete(string folder)
        {
            try { Directory.Delete(folder, true); } catch { }
        }
    }
}
