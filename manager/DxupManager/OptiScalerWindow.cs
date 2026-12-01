using System;
using System.IO;
using System.Threading.Tasks;
using System.Windows;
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
