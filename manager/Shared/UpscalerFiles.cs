using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;

namespace Dxup.Shared
{
    // A file of an upscaler's maker at a fixed version, the one DXUP is
    // tested with: its hash says that exactly this file arrived.
    public sealed class RuntimeFile
    {
        public string Name;
        public string Url;
        public long Size;
        public string Sha256;
    }

    public sealed class RuntimeGroup
    {
        public string Id;
        public string Title;
        public string License;   // the maker's terms (a web page)
        public RuntimeFile[] Files;
        public long Size => Files.Sum(file => file.Size);
    }

    // The makers' DLLs that DXUP's upscalers and frame generation run
    // (d3d11.upscaler = fsr, xess, dlss; dxgi.frameGeneration). They are not
    // in DXUP's setup: the manager loads them from the makers' own GitHub
    // repositories into the installation, where DXUP's 64-bit DLLs look for
    // them (upscalerRuntimeDir in d3d11_main.cpp).
    public static class UpscalerFiles
    {
        const string Ffx = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/";
        const string Dlss = "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/";

        static readonly RuntimeFile s_ffxLoader = new RuntimeFile
        {
            Name = "amd_fidelityfx_loader_dx12.dll", Url = Ffx + "amd_fidelityfx_loader_dx12.dll", Size = 39184,
            Sha256 = "e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb",
        };
        static readonly RuntimeFile s_ffxUpscaler = new RuntimeFile
        {
            Name = "amd_fidelityfx_upscaler_dx12.dll", Url = Ffx + "amd_fidelityfx_upscaler_dx12.dll", Size = 57664272,
            Sha256 = "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace",
        };
        static readonly RuntimeFile s_ffxFrameGeneration = new RuntimeFile
        {
            Name = "amd_fidelityfx_framegeneration_dx12.dll", Url = Ffx + "amd_fidelityfx_framegeneration_dx12.dll", Size = 29679376,
            Sha256 = "e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6",
        };
        static readonly RuntimeFile s_xess = new RuntimeFile
        {
            Name = "libxess.dll", Url = "https://raw.githubusercontent.com/intel/xess/v3.0.2/bin/libxess.dll", Size = 77795704,
            Sha256 = "251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7",
        };
        static readonly RuntimeFile s_dlss = new RuntimeFile
        {
            Name = "nvngx_dlss.dll", Url = Dlss + "nvngx_dlss.dll", Size = 58956912,
            Sha256 = "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e",
        };
        static readonly RuntimeFile s_dlssFrameGeneration = new RuntimeFile
        {
            Name = "nvngx_dlssg.dll", Url = Dlss + "nvngx_dlssg.dll", Size = 7506544,
            Sha256 = "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7",
        };

        public static readonly RuntimeGroup[] Groups =
        {
            new RuntimeGroup
            {
                Id = "fsr", Title = "AMD FSR", License = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/Kits/FidelityFX/docs/license.md",
                Files = new[] { s_ffxLoader, s_ffxUpscaler, s_ffxFrameGeneration },
            },
            new RuntimeGroup
            {
                Id = "xess", Title = "Intel XeSS", License = "https://github.com/intel/xess/blob/v3.0.2/LICENSE.txt",
                Files = new[] { s_xess },
            },
            new RuntimeGroup
            {
                Id = "dlss", Title = "NVIDIA DLSS", License = "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt",
                Files = new[] { s_dlss, s_dlssFrameGeneration },
            },
        };

        public static RuntimeGroup Group(string id) => Groups.FirstOrDefault(group => group.Id == id);

        public static string SharedFolder(DxupInstall install) => Path.Combine(install.Dir, "bin", "upscalers");

        // Where DXUP's DLLs in the game's folder look for the files: the
        // first of these that exists, and only there.
        static string FolderFor(DxupInstall install, string gameDir)
        {
            string local = Path.Combine(gameDir, "dxup_upscalers");
            if (Directory.Exists(local))
                return local;
            string shared = SharedFolder(install);
            return Directory.Exists(shared) ? shared : gameDir;
        }

        // The group whose files the settings need and DXUP would not find for
        // this game, or null. NVIDIA's upscaler is never missing: without a
        // file DXUP gets the one of the graphics driver.
        public static RuntimeGroup Missing(DxupInstall install, string gameDir, GameSettings settings)
        {
            if (settings.Upscaler == "off" || string.IsNullOrEmpty(gameDir))
                return null;
            string folder = FolderFor(install, gameDir);
            bool optiScaler = File.Exists(Path.Combine(gameDir, "OptiScaler.dll"));
            bool Has(RuntimeFile file) => File.Exists(Path.Combine(folder, file.Name))
                || (optiScaler && File.Exists(Path.Combine(gameDir, file.Name)));
            if (settings.Upscaler == "fsr" && !(Has(s_ffxLoader) && Has(s_ffxUpscaler)))
                return Group("fsr");
            if (settings.Upscaler == "xess" && !Has(s_xess))
                return Group("xess");
            if (settings.FrameGeneration == "fsr" && !(Has(s_ffxLoader) && Has(s_ffxFrameGeneration)))
                return Group("fsr");
            if (settings.FrameGeneration == "dlss" && !Has(s_dlssFrameGeneration))
                return Group("dlss");
            return null;
        }

        public static bool Installed(string folder, RuntimeGroup group) =>
            group.Files.All(file => File.Exists(Path.Combine(folder, file.Name)));

        // Loads the group's files that are not there yet in this version into
        // the folder. A file counts only once its size and hash are right;
        // until then it has another name, so that a broken download leaves
        // what was there.
        public static async Task Load(RuntimeGroup group, string folder, IProgress<double> progress, CancellationToken cancel)
        {
            Directory.CreateDirectory(folder);
            ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
            using (var client = new HttpClient { Timeout = TimeSpan.FromMinutes(30) })
            {
                client.DefaultRequestHeaders.UserAgent.ParseAdd("DXUP-Manager");
                long done = 0;
                foreach (RuntimeFile file in group.Files)
                {
                    string target = Path.Combine(folder, file.Name);
                    long before = done;
                    if (!await Task.Run(() => IsFile(target, file), cancel).ConfigureAwait(false))
                        await LoadFile(client, file, target, read => progress?.Report((double)(before + read) / group.Size), cancel).ConfigureAwait(false);
                    done += file.Size;
                    progress?.Report((double)done / group.Size);
                }
            }
        }

        static async Task LoadFile(HttpClient client, RuntimeFile file, string target, Action<long> report, CancellationToken cancel)
        {
            string part = target + ".part";
            try
            {
                using (var response = await client.GetAsync(file.Url, HttpCompletionOption.ResponseHeadersRead, cancel).ConfigureAwait(false))
                {
                    response.EnsureSuccessStatusCode();
                    using (var input = await response.Content.ReadAsStreamAsync().ConfigureAwait(false))
                    using (var output = File.Create(part))
                    {
                        var buffer = new byte[1 << 17];
                        long done = 0;
                        int read;
                        while ((read = await input.ReadAsync(buffer, 0, buffer.Length, cancel).ConfigureAwait(false)) > 0)
                        {
                            await output.WriteAsync(buffer, 0, read, cancel).ConfigureAwait(false);
                            done += read;
                            if (done > file.Size)
                                break;
                            report(done);
                        }
                    }
                }
                if (!IsFile(part, file))
                    throw new InvalidDataException(file.Name + ": not the file DXUP expects");
                // A game may be running with the old one.
                if (File.Exists(target))
                    GameDeployer.MoveAside(target);
                File.Move(part, target);
            }
            finally
            {
                try { File.Delete(part); } catch (Exception) { }
            }
        }

        static bool IsFile(string path, RuntimeFile file)
        {
            var info = new FileInfo(path);
            return info.Exists && info.Length == file.Size
                && DxupInstall.Hash(path).Replace("-", "").Equals(file.Sha256, StringComparison.OrdinalIgnoreCase);
        }
    }
}
