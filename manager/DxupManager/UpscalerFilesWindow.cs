using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Media;
using Dxup.Shared;

namespace Dxup.Manager
{
    // "Load files": the upscalers' DLLs from their makers, for every game
    // (UpscalerFiles does the work).
    sealed class UpscalerFilesWindow : Window
    {
        readonly string m_folder;
        readonly List<(RuntimeGroup group, CheckBox box)> m_groups = new List<(RuntimeGroup, CheckBox)>();
        readonly TextBlock m_status = new TextBlock { TextWrapping = TextWrapping.Wrap, MaxWidth = 480, Margin = new Thickness(0, 12, 0, 0), Visibility = Visibility.Collapsed };
        readonly ProgressBar m_progress = new ProgressBar { Height = 6, Margin = new Thickness(0, 8, 0, 0), Visibility = Visibility.Collapsed };
        readonly Button m_load = new Button { MinWidth = 80 };
        readonly Button m_close = new Button { MinWidth = 80, IsCancel = true };
        CancellationTokenSource m_cancel;

        public UpscalerFilesWindow(Window owner, DxupInstall install, RuntimeGroup wanted)
        {
            m_folder = UpscalerFiles.SharedFolder(install);
            Title = Loc.T("FilesTitle");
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
            body.Children.Add(new TextBlock { Text = Loc.T("FilesTitle"), FontSize = 16, FontWeight = FontWeights.SemiBold });
            body.Children.Add(new TextBlock { Text = Loc.T("FilesText"), TextWrapping = TextWrapping.Wrap, MaxWidth = 480, Margin = new Thickness(0, 8, 0, 4) });
            foreach (RuntimeGroup group in UpscalerFiles.Groups)
            {
                bool installed = UpscalerFiles.Installed(m_folder, group);
                string size = (group.Size / 1e6).ToString("0", CultureInfo.CurrentCulture);
                var box = new CheckBox
                {
                    IsChecked = group == wanted,
                    VerticalAlignment = VerticalAlignment.Center,
                    Content = new TextBlock { Text = Loc.F(installed ? "FilesInstalled" : "FilesSize", group.Title, size) },
                };
                box.Checked += (s, e) => UpdateButtons();
                box.Unchecked += (s, e) => UpdateButtons();
                var link = new Hyperlink(new Run(Loc.T("FilesTerms")));
                link.Click += (s, e) => Unelevated.Start(group.License);
                var line = new DockPanel { Margin = new Thickness(0, 8, 0, 0) };
                var terms = new TextBlock(link) { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(20, 0, 0, 0) };
                DockPanel.SetDock(terms, Dock.Right);
                line.Children.Add(terms);
                line.Children.Add(box);
                body.Children.Add(line);
                m_groups.Add((group, box));
            }
            body.Children.Add(m_status);
            body.Children.Add(m_progress);

            var buttons = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 16, 0, 0) };
            m_load.Content = Loc.T("FilesLoadNow");
            m_load.SetResourceReference(StyleProperty, "AccentButton");
            m_load.Click += async (s, e) => await Load();
            m_close.Content = Loc.T("OptiClose");
            m_close.Click += (s, e) => { if (m_cancel != null) m_cancel.Cancel(); else Close(); };
            buttons.Children.Add(m_load);
            buttons.Children.Add(m_close);
            body.Children.Add(buttons);
            Content = body;
            Closing += (s, e) => { if (m_cancel != null) { m_cancel.Cancel(); e.Cancel = true; } };
            UpdateButtons();
        }

        void UpdateButtons()
        {
            bool loading = m_cancel != null;
            m_load.IsEnabled = !loading && m_groups.Any(entry => entry.box.IsChecked == true);
            m_close.Content = Loc.T(loading ? "Cancel" : "OptiClose");
            foreach (var (_, box) in m_groups)
                box.IsEnabled = !loading;
        }

        async Task Load()
        {
            m_cancel = new CancellationTokenSource();
            m_status.Visibility = m_progress.Visibility = Visibility.Visible;
            UpdateButtons();
            try
            {
                foreach (var (group, box) in m_groups.Where(entry => entry.box.IsChecked == true).ToList())
                {
                    var progress = new Progress<double>(share =>
                    {
                        if (m_cancel == null)
                            return;
                        m_progress.Value = share * 100.0;
                        m_status.Text = Loc.F("FilesLoading", group.Title, (int)(share * 100.0));
                    });
                    await UpscalerFiles.Load(group, m_folder, progress, m_cancel.Token);
                    string size = (group.Size / 1e6).ToString("0", CultureInfo.CurrentCulture);
                    ((TextBlock)box.Content).Text = Loc.F("FilesInstalled", group.Title, size);
                    box.IsChecked = false;
                }
                m_cancel = null;
                m_status.Text = Loc.T("FilesDone");
            }
            catch (OperationCanceledException) when (m_cancel != null && m_cancel.IsCancellationRequested)
            {
                m_cancel = null;
                m_status.Text = Loc.T("FilesCancelled");
            }
            catch (Exception e)
            {
                m_cancel = null;
                m_status.Text = Loc.F("FilesFailed", e.InnerException?.Message ?? e.Message);
            }
            m_progress.Visibility = Visibility.Collapsed;
            UpdateButtons();
        }
    }
}
