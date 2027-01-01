using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Reflection;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Json;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace Dxup.Shared
{
    // A version as DXUP's releases are named: 1.2.0, or 1.2.0-beta.9, which
    // comes before 1.2.0.
    public sealed class DxupVersion : IComparable<DxupVersion>
    {
        public int Major, Minor, Patch;
        public int Beta;   // 0: no beta

        public static DxupVersion Parse(string text)
        {
            var match = Regex.Match(text ?? "", @"^\s*v?(\d{1,5})\.(\d{1,5})\.(\d{1,5})(?:\.0)?(?:-beta\.(\d{1,5}))?(?:\+.*)?\s*$", RegexOptions.IgnoreCase);
            if (!match.Success)
                return null;
            int Number(int group) => match.Groups[group].Success ? int.Parse(match.Groups[group].Value) : 0;
            return new DxupVersion { Major = Number(1), Minor = Number(2), Patch = Number(3), Beta = Number(4) };
        }

        public int CompareTo(DxupVersion other)
        {
            if (other == null)
                return 1;
            int order = Major.CompareTo(other.Major);
            if (order == 0) order = Minor.CompareTo(other.Minor);
            if (order == 0) order = Patch.CompareTo(other.Patch);
            if (order == 0) order = (Beta == 0 ? int.MaxValue : Beta).CompareTo(other.Beta == 0 ? int.MaxValue : other.Beta);
            return order;
        }

        public override string ToString() => $"{Major}.{Minor}.{Patch}" + (Beta > 0 ? "-beta." + Beta : "");

        // For people: 1.2.0 Beta 9.
        public string Display => $"{Major}.{Minor}.{Patch}" + (Beta > 0 ? " Beta " + Beta : "");

        // The version this program was built as (build_package.ps1 -Beta).
        public static DxupVersion Own => Parse(Assembly.GetExecutingAssembly()
            .GetCustomAttribute<AssemblyInformationalVersionAttribute>()?.InformationalVersion);
    }

    public sealed class DxupRelease
    {
        public DxupVersion Version;
        public string Page;
        public string SetupName;
        public string SetupUrl;
        public long Size;
        public string Sha256;
    }

    // Newer versions of DXUP on GitHub: the manager asks when it starts, for
    // the public list of releases only; nothing about the user goes out.
    public static class Updates
    {
        public const string Api = "https://api.github.com/repos/Oblivionevil/DXUP/releases?per_page=20";
        const string Downloads = "https://github.com/Oblivionevil/DXUP/releases/download/";

        [DataContract]
        sealed class Release
        {
            [DataMember(Name = "tag_name")] public string Tag = null;
            [DataMember(Name = "html_url")] public string Page = null;
            [DataMember(Name = "draft")] public bool Draft = false;
            [DataMember(Name = "assets")] public List<Asset> Assets = null;
        }

        [DataContract]
        sealed class Asset
        {
            [DataMember(Name = "name")] public string Name = null;
            [DataMember(Name = "size")] public long Size = 0;
            [DataMember(Name = "browser_download_url")] public string Url = null;
            [DataMember(Name = "digest")] public string Digest = null;
        }

        // The newest release in GitHub's list that is newer than the
        // installed version and has a setup whose hash GitHub names, or null.
        // Betas only when they are wanted.
        public static DxupRelease Newest(string json, DxupVersion installed, bool betas)
        {
            List<Release> releases;
            using (var stream = new MemoryStream(Encoding.UTF8.GetBytes(json)))
                releases = (List<Release>)new DataContractJsonSerializer(typeof(List<Release>)).ReadObject(stream);
            DxupRelease newest = null;
            foreach (Release release in releases)
            {
                DxupVersion version = DxupVersion.Parse(release.Tag);
                if (version == null || release.Draft || (version.Beta > 0 && !betas) || version.CompareTo(installed) <= 0
                 || (newest != null && version.CompareTo(newest.Version) <= 0))
                    continue;
                Asset setup = release.Assets?.FirstOrDefault(asset => asset.Name != null
                    && Regex.IsMatch(asset.Name, @"^DXUP-Setup-[0-9A-Za-z.\-]+\.exe$") && !asset.Name.Contains("Upscalers"));
                string digest = setup?.Digest ?? "";
                if (setup == null || !digest.StartsWith("sha256:") || digest.Length != 7 + 64 || setup.Size <= 0
                 || setup.Url == null || !setup.Url.StartsWith(Downloads, StringComparison.Ordinal))
                    continue;
                newest = new DxupRelease
                {
                    Version = version, Page = "https://github.com/Oblivionevil/DXUP/releases/tag/" + Uri.EscapeDataString(release.Tag),
                    SetupName = setup.Name, SetupUrl = setup.Url, Size = setup.Size, Sha256 = digest.Substring(7),
                };
            }
            return newest;
        }

        public static async Task<DxupRelease> Check(DxupVersion installed, bool betas)
        {
            ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
            using (var client = NewClient(TimeSpan.FromSeconds(20)))
                return Newest(await client.GetStringAsync(Api).ConfigureAwait(false), installed, betas);
        }

        // The release's setup in a new temporary folder, checked against the
        // size and hash GitHub names.
        public static async Task<string> DownloadSetup(DxupRelease release, IProgress<int> percent, CancellationToken cancel)
        {
            string folder = Path.Combine(Path.GetTempPath(), "dxup_update_" + Guid.NewGuid().ToString("N").Substring(0, 8));
            Directory.CreateDirectory(folder);
            string file = Path.Combine(folder, release.SetupName);
            try
            {
                ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
                using (var client = NewClient(TimeSpan.FromMinutes(20)))
                using (var response = await client.GetAsync(release.SetupUrl, HttpCompletionOption.ResponseHeadersRead, cancel).ConfigureAwait(false))
                using (var sha = SHA256.Create())
                {
                    response.EnsureSuccessStatusCode();
                    long done = 0;
                    using (var input = await response.Content.ReadAsStreamAsync().ConfigureAwait(false))
                    using (var output = File.Create(file))
                    {
                        var buffer = new byte[1 << 16];
                        int read;
                        while (done <= release.Size && (read = await input.ReadAsync(buffer, 0, buffer.Length, cancel).ConfigureAwait(false)) > 0)
                        {
                            await output.WriteAsync(buffer, 0, read, cancel).ConfigureAwait(false);
                            sha.TransformBlock(buffer, 0, read, null, 0);
                            done += read;
                            percent?.Report((int)(Math.Min(done, release.Size) * 100 / release.Size));
                        }
                    }
                    sha.TransformFinalBlock(new byte[0], 0, 0);
                    if (done != release.Size || !BitConverter.ToString(sha.Hash).Replace("-", "").Equals(release.Sha256, StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException(release.SetupName + ": not the file GitHub lists");
                }
                return file;
            }
            catch (Exception)
            {
                try { Directory.Delete(folder, true); } catch (Exception) { }
                throw;
            }
        }

        static HttpClient NewClient(TimeSpan timeout)
        {
            var client = new HttpClient { Timeout = timeout };
            client.DefaultRequestHeaders.UserAgent.ParseAdd("DXUP-Manager");
            return client;
        }

        // ---- What the user chose (HKCU\Software\DXUP) ----

        const string SettingsKey = @"Software\DXUP";

        static object Read(string name)
        {
            try
            {
                using (var key = Registry.CurrentUser.OpenSubKey(SettingsKey))
                    return key?.GetValue(name);
            }
            catch (Exception) { return null; }
        }

        static void Write(string name, object value)
        {
            try
            {
                using (var key = Registry.CurrentUser.CreateSubKey(SettingsKey))
                    key.SetValue(name, value);
            }
            catch (Exception) { }
        }

        public static bool Enabled
        {
            get => !(Read("UpdateCheck") is int value) || value != 0;
            set => Write("UpdateCheck", value ? 1 : 0);
        }

        // Betas too: whoever runs one gets the next, until they choose.
        public static bool Betas
        {
            get => Read("UpdateBetas") is int value ? value != 0 : DxupVersion.Own?.Beta > 0;
            set => Write("UpdateBetas", value ? 1 : 0);
        }

        // "Later": nothing about updates for a day.
        public static bool Postponed(DateTime utcNow)
        {
            long since = Read("UpdateLater") is string text && long.TryParse(text, out long ticks) ? ticks : 0;
            return utcNow.Ticks >= since && utcNow.Ticks - since < TimeSpan.TicksPerDay;
        }

        public static void Postpone(DateTime utcNow) => Write("UpdateLater", utcNow.Ticks.ToString());
    }
}
