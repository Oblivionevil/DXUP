using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace Dxup.Shared
{
    // OptiScaler (github.com/optiscaler/OptiScaler) in a game's folder, as
    // OptiScaler.dll: DXUP's DLLs load it when the game starts and feed it
    // their upscaler and frame generation inputs (util_optiscaler.h). From a
    // release archive the user picks (.zip or .7z) or the newest release on
    // GitHub. Files of the game with the same names are kept as
    // *.dxup-backup and come back on removal; OptiScaler.dxup-files.txt lists
    // what was installed. An OptiScaler.ini already there stays (the user's
    // settings).
    public static class OptiScalerInstaller
    {
        public const string Manifest = "OptiScaler.dxup-files.txt";
        public const string LatestReleaseApi = "https://api.github.com/repos/optiscaler/OptiScaler/releases/latest";

        // Never taken from an archive: DXUP's own DLLs, scripts and notes for
        // a manual installation.
        static readonly string[] Skipped = { "dxgi.dll", "d3d11.dll", "d3d9.dll", "d3d8.dll", "ddraw.dll", "d3d12.dll",
                                             "winmm.dll", "version.dll", "setup_windows.bat", "setup_linux.sh" };

        public static bool IsInstalled(string gameDir) =>
            File.Exists(Path.Combine(gameDir, "OptiScaler.dll"));

        // The version of the OptiScaler.dll in the folder, or null.
        public static string InstalledVersion(string gameDir)
        {
            string dll = Path.Combine(gameDir, "OptiScaler.dll");
            if (!File.Exists(dll))
                return null;
            var info = FileVersionInfo.GetVersionInfo(dll);
            string version = (info.ProductVersion ?? info.FileVersion ?? "").Trim();
            return version.Length > 0 ? version : "?";
        }

        // The newest release's archive (name and download address).
        public static async Task<KeyValuePair<string, string>> FindLatest()
        {
            ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
            using (var client = NewClient())
            {
                string json = await client.GetStringAsync(LatestReleaseApi).ConfigureAwait(false);
                // "browser_download_url": "https://github.com/.../Optiscaler_x.y.z.7z"
                foreach (Match match in Regex.Matches(json, "\"browser_download_url\"\\s*:\\s*\"([^\"]+)\""))
                {
                    string url = match.Groups[1].Value;
                    string name = Uri.UnescapeDataString(url.Substring(url.LastIndexOf('/') + 1));
                    if (name.EndsWith(".7z", StringComparison.OrdinalIgnoreCase) || name.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
                        return new KeyValuePair<string, string>(name, url);
                }
            }
            throw new InvalidOperationException("no .7z or .zip in the newest OptiScaler release");
        }

        public static async Task Download(string url, string file, IProgress<int> percent)
        {
            ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
            using (var client = NewClient())
            using (var response = await client.GetAsync(url, HttpCompletionOption.ResponseHeadersRead).ConfigureAwait(false))
            {
                response.EnsureSuccessStatusCode();
                long total = response.Content.Headers.ContentLength ?? -1;
                using (var input = await response.Content.ReadAsStreamAsync().ConfigureAwait(false))
                using (var output = File.Create(file))
                {
                    var buffer = new byte[1 << 16];
                    long done = 0;
                    int read;
                    while ((read = await input.ReadAsync(buffer, 0, buffer.Length).ConfigureAwait(false)) > 0)
                    {
                        await output.WriteAsync(buffer, 0, read).ConfigureAwait(false);
                        done += read;
                        if (total > 0)
                            percent?.Report((int)(done * 100 / total));
                    }
                }
            }
        }

        static HttpClient NewClient()
        {
            var client = new HttpClient { Timeout = TimeSpan.FromMinutes(10) };
            // GitHub wants a User-Agent; a generic one.
            client.DefaultRequestHeaders.UserAgent.ParseAdd("DXUP-Manager");
            return client;
        }

        // Unpacks a .zip (.NET) or .7z (Windows' tar, libarchive, else an
        // installed 7-Zip) into a new folder; returns the folder that holds
        // OptiScaler.dll.
        public static string Extract(string archive, string folder)
        {
            Directory.CreateDirectory(folder);
            if (archive.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
                ZipFile.ExtractToDirectory(archive, folder);
            else if (!RunTool(Path.Combine(Environment.SystemDirectory, "tar.exe"), "-xf \"" + archive + "\" -C \"" + folder + "\"")
                  && !RunTool(SevenZip(), "x -y \"-o" + folder + "\" \"" + archive + "\""))
                throw new InvalidOperationException("the archive cannot be unpacked: .7z needs Windows 11's tar.exe or 7-Zip");
            string dll = Directory.EnumerateFiles(folder, "OptiScaler.dll", SearchOption.AllDirectories)
                .OrderBy(path => path.Length).FirstOrDefault();
            if (dll == null)
                throw new InvalidOperationException("no OptiScaler.dll in the archive");
            return Path.GetDirectoryName(dll);
        }

        static bool RunTool(string exe, string arguments)
        {
            if (exe == null || !File.Exists(exe))
                return false;
            var start = new ProcessStartInfo(exe, arguments) { UseShellExecute = false, CreateNoWindow = true };
            using (var process = Process.Start(start))
            {
                if (!process.WaitForExit(5 * 60 * 1000))
                {
                    try { process.Kill(); } catch { }
                    return false;
                }
                return process.ExitCode == 0;
            }
        }

        static string SevenZip()
        {
            foreach (var view in new[] { RegistryView.Registry64, RegistryView.Registry32 })
            {
                using (var root = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, view))
                using (var key = root.OpenSubKey(@"SOFTWARE\7-Zip"))
                {
                    if (key?.GetValue("Path") is string path)
                    {
                        string exe = Path.Combine(path, "7z.exe");
                        if (File.Exists(exe))
                            return exe;
                    }
                }
            }
            return null;
        }

        // Copies OptiScaler's files from source (the folder with
        // OptiScaler.dll) into the game's folder. A newer OptiScaler replaces
        // the files of the older one; the user's OptiScaler.ini stays.
        public static int Install(string source, string gameDir)
        {
            var listed = new HashSet<string>(Listed(gameDir), StringComparer.OrdinalIgnoreCase);
            var installed = new List<string>(listed);
            int count = 0;
            foreach (string file in Directory.EnumerateFiles(source, "*", SearchOption.AllDirectories))
            {
                string relative = file.Substring(source.Length).TrimStart('\\', '/');
                string name = Path.GetFileName(relative);
                if (Skipped.Contains(name, StringComparer.OrdinalIgnoreCase) || name.StartsWith("!!"))
                    continue;
                string target = Path.Combine(gameDir, relative);
                if (name.Equals("OptiScaler.ini", StringComparison.OrdinalIgnoreCase) && File.Exists(target))
                    continue;
                Directory.CreateDirectory(Path.GetDirectoryName(target));
                // A file of the game (not OptiScaler's from before) is kept.
                if (File.Exists(target) && !listed.Contains(relative))
                {
                    string backup = target + GameDeployer.BackupSuffix;
                    if (!File.Exists(backup))
                        File.Move(target, backup);
                    else
                        File.Delete(target);
                }
                File.Copy(file, target, true);
                if (!installed.Contains(relative, StringComparer.OrdinalIgnoreCase))
                    installed.Add(relative);
                count++;
            }
            File.WriteAllLines(Path.Combine(gameDir, Manifest), installed, new UTF8Encoding(false));
            return count;
        }

        // Takes OptiScaler's files out of the game's folder (the user's
        // OptiScaler.ini too) and puts the game's own files back.
        public static void Remove(string gameDir)
        {
            var files = Listed(gameDir).ToList();
            if (files.Count == 0 && IsInstalled(gameDir))
                files.Add("OptiScaler.dll");
            foreach (string relative in files)
            {
                string target = Path.Combine(gameDir, relative);
                if (File.Exists(target))
                {
                    try { File.Delete(target); }
                    catch (IOException) { GameDeployer.MoveAside(target); }
                    catch (UnauthorizedAccessException) { GameDeployer.MoveAside(target); }
                }
                string backup = target + GameDeployer.BackupSuffix;
                if (File.Exists(backup) && !File.Exists(target))
                    File.Move(backup, target);
            }
            // Folders it made that are empty now (deepest first).
            foreach (string dir in files.Select(f => Path.GetDirectoryName(f)).Where(d => !string.IsNullOrEmpty(d))
                         .Distinct(StringComparer.OrdinalIgnoreCase).OrderByDescending(d => d.Length))
            {
                string full = Path.Combine(gameDir, dir);
                try
                {
                    if (Directory.Exists(full) && !Directory.EnumerateFileSystemEntries(full).Any())
                        Directory.Delete(full);
                }
                catch (IOException) { }
            }
            File.Delete(Path.Combine(gameDir, Manifest));
        }

        static IEnumerable<string> Listed(string gameDir)
        {
            string manifest = Path.Combine(gameDir, Manifest);
            if (!File.Exists(manifest))
                return Enumerable.Empty<string>();
            return File.ReadAllLines(manifest).Select(line => line.Trim())
                .Where(line => line.Length > 0 && !Path.IsPathRooted(line) && !line.Contains(".."));
        }
    }
}
