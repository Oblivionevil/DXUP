using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;
using Dxup.Manager;
using Dxup.Setup;
using Dxup.Shared;

namespace Dxup.Tests
{
    static class Program
    {
        static int s_failed;

        static void Check(bool condition, string what)
        {
            Console.WriteLine((condition ? "[PASS] " : "[FAIL] ") + what);
            if (!condition)
                s_failed++;
        }

        // Files the code under test would have Windows delete at the next
        // restart: recorded instead, as that writes the registry.
        static readonly List<string> s_restartDeletes = new List<string>();

        static int Main(string[] args)
        {
            // By hand: "--load dlss FOLDER" loads a maker's files for real.
            if (args.Length == 3 && args[0] == "--load")
            {
                UpscalerFiles.Load(UpscalerFiles.Group(args[1]), args[2], null, System.Threading.CancellationToken.None).GetAwaiter().GetResult();
                foreach (string file in Directory.GetFiles(args[2]))
                    Console.WriteLine(new FileInfo(file).Length + " " + Path.GetFileName(file));
                return UpscalerFiles.Installed(args[2], UpscalerFiles.Group(args[1])) ? 0 : 1;
            }
            GameDeployer.DeleteAtRestart = path => s_restartDeletes.Add(path);
            GamesConfigRoundTrip();
            GamesConfigKeepsOtherLines();
            GamesConfigImport();
            SteamFiles();
            BattleNet();
            PeHeaders();
            LargeAddress();
            LargeAddressReadOnly();
            Deployer();
            DeployerFolders();
            ForeignBackups();
            NamesInFile();
            SettingOptions();
            InstallFolders();
            UninstallFiles();
            ReplaceInUse();
            DiagnosticsChecks();
            CrashReports();
            OptiScalerFiles();
            OptiScalerIniEdit();
            MenuSettings();
            Versions();
            UpscalerRuntimes();
            StartGuardFile();
            ReShadeBesideDxup();
            Console.WriteLine(s_failed == 0 ? "All passed" : s_failed + " failed");
            return s_failed == 0 ? 0 : 1;
        }

        static void GamesConfigRoundTrip()
        {
            var game = new GameEntry
            {
                Name = "Foo [GOTY] #1 Über",
                Dir = @"D:\Games\Foo [GOTY] #1 Über\Binaries\Win64",
                Exe = "Foo-Win64-Shipping.exe",
                AppId = "123",
                Enabled = true,
            };
            game.Settings.Anisotropy = 16;
            game.Settings.LodBias = -0.5f;
            game.Settings.MsaaSamples = 8;
            game.Settings.MsaaForce = true;
            game.Settings.Sgssaa = "alpha";
            game.Settings.MaxFrameLatency = 1;
            game.Settings.LowLatency = false;
            game.Settings.MaxFrameRate = 224.5f;
            game.Settings.FrameLimiter = "latency";
            game.Settings.Reflex = "boost";
            game.Settings.Hdr = true;
            game.Settings.HdrPaperWhite = 250;
            game.Settings.HdrPeak = 1000;
            game.Settings.StartGuardOff = true;
            game.Settings.AsyncShaders = true;
            game.Settings.ShaderPrecompile = false;
            game.Settings.AlwaysOnTop = true;
            game.Settings.AlwaysOnTopFocus = true;
            game.Settings.DisableWinKey = true;
            game.Settings.DisableAltTab = true;
            game.Settings.HighPriority = true;
            game.Settings.AlwaysOnTopHotkey = GameSettings.NormalizeHotkey("Shift + Strg + F12");
            game.Settings.Upscaler = "xess";
            game.Settings.UpscalerAuto = true;
            game.Settings.UpscalerInject = true;
            game.Settings.SpatialUpscale = true;
            game.Settings.RenderScale = 75;
            game.Settings.SdrGamma = 2.2f;
            game.Settings.Adapter = "intel(r) uhd graphics 770";
            game.Settings.SpoofVendor = "amd";
            game.Settings.SpatialSharpness = 0.5f;
            game.Settings.Sharpen = 0.65f;
            game.Settings.FrameGeneration = "dlss";
            game.Settings.FrameGenerationFrames = "4";
            game.Settings.UpscalerQuality = "performance";
            game.Settings.CustomVendorId = GameSettings.ParseHex(" 0x10DE ");
            game.Settings.CustomDeviceId = "2684";
            game.Settings.CustomDeviceDesc = "NVIDIA GeForce RTX 4090";
            game.Settings.DirectBackBuffer = false;
            game.Settings.FloatEmulation = "strict";
            game.Settings.NanDepth = "zero";
            game.Settings.FxcCompiler = true;
            game.Settings.D3d9WorkerThread = true;
            game.Settings.D3d9Direct = false;
            game.Settings.D3d8Direct = false;
            game.Settings.DdrawDirect = false;
            game.Settings.SubmitThread = true;
            game.Settings.RecordThread = true;
            game.Settings.PixelOutputMasks = false;
            game.Settings.BarrierHoisting = false;
            game.Settings.RelaxedUavBarriers = false;
            game.Settings.LazyTargets = true;
            game.Settings.FastAnisotropy = false;
            game.Extra.Add(new KeyValuePair<string, string>("d3d11.future", "x"));
            string text = GamesConfig.Format(new[] { game, new GameEntry { Name = "Bar", Dir = @"C:\Bar", Exe = "bar.exe" } });
            var parsed = GamesConfig.Parse(text);
            Check(parsed.Count == 2, "games.cfg keeps two games");
            var back = parsed[0];
            Check(back.Name == game.Name && back.Dir == game.Dir && back.Exe == game.Exe && back.AppId == "123" && back.Enabled,
                "games.cfg keeps names and paths with [ ] # and umlauts");
            Check(back.Settings.Anisotropy == 16 && back.Settings.LodBias == -0.5f && back.Settings.MsaaSamples == 8
               && back.Settings.MsaaForce && back.Settings.Sgssaa == "alpha" && back.Settings.MaxFrameLatency == 1
               && !back.Settings.LowLatency && back.Settings.MaxFrameRate == 224.5f && back.Settings.FrameLimiter == "latency"
               && back.Settings.AsyncShaders && !back.Settings.ShaderPrecompile && back.Settings.Upscaler == "xess"
               && back.Settings.UpscalerAuto && back.Settings.UpscalerInject && back.Settings.SpatialUpscale
               && back.Settings.RenderScale == 75 && back.Settings.SdrGamma == 2.2f && back.Settings.Adapter == "intel(r) uhd graphics 770"
               && back.Settings.SpoofVendor == "amd" && !back.Settings.SyncInterval.HasValue && !back.Settings.MsaaScopeAll,
                "games.cfg keeps the settings");
            var more = back.Settings;
            Check(more.Sharpen == 0.65f && text.Contains("dxgi.sharpen = 0.65"), "games.cfg keeps the RCAS sharpening");
            Check(more.FrameGeneration == "dlss" && more.FrameGenerationFrames == "4" && text.Contains("dxgi.frameGeneration = dlss")
               && text.Contains("dxgi.frameGenerationFrames = 4"), "games.cfg keeps frame generation");
            Check(more.Reflex == "boost" && more.Hdr && more.HdrPaperWhite == 250 && more.HdrPeak == 1000 && more.StartGuardOff
               && text.Contains("dxgi.reflex = boost") && text.Contains("dxgi.hdr = true") && text.Contains("dxgi.startGuard = false"),
                "games.cfg keeps Reflex, HDR and the start guard");
            var odd = GamesConfig.Parse("[game]\ndir = C:\\X\ndxgi.hdrPeak = 99999\ndxgi.hdrPaperWhite = auto\ndxgi.frameGenerationFrames = 9\ndxgi.frameLimiter = x\ndxgi.reflex = x\n")[0].Settings;
            Check(odd.HdrPeak == 10000 && odd.HdrPaperWhite == null && odd.FrameGenerationFrames == "2" && odd.FrameLimiter == "auto" && odd.Reflex == "off",
                "values beyond DXUP's limits read as DXUP reads them");
            Check(more.UpscalerQuality == "performance" && text.Contains("d3d11.upscalerQuality = performance"), "games.cfg keeps the upscaler's render size");
            Check(GamesConfig.Parse("[game]\ndir = C:\\X\ndxgi.sharpen = 0\n")[0].Settings.Sharpen == null, "dxgi.sharpen 0 is off");
            Check(more.SpatialSharpness == 0.5f && more.CustomVendorId == "10de" && more.CustomDeviceId == "2684"
               && more.CustomDeviceDesc == "NVIDIA GeForce RTX 4090" && !more.DirectBackBuffer && more.FloatEmulation == "strict"
               && more.NanDepth == "zero" && more.FxcCompiler && more.D3d9WorkerThread == true && !more.D3d9Direct && !more.D3d8Direct && !more.DdrawDirect && more.SubmitThread && more.RecordThread && !more.PixelOutputMasks
               && !more.BarrierHoisting && more.RelaxedUavBarriers == false && more.LazyTargets == true && more.FastAnisotropy == false,
                "games.cfg keeps the advanced and Direct3D 7-9 settings");
            Check(more.HighPriority && text.Contains("dxgi.highPriority = true"), "games.cfg keeps the high priority switch");
            Check(more.DisableWinKey && more.DisableAltTab && text.Contains("dxgi.disableWinKey = true") && text.Contains("dxgi.disableAltTab = true"),
                "games.cfg keeps the key locks");
            Check(more.AlwaysOnTop && more.AlwaysOnTopFocus && text.Contains("dxgi.alwaysOnTopFocus = true")
               && more.AlwaysOnTopHotkey == "ctrl+shift+f12" && text.Contains("dxgi.alwaysOnTop = true")
               && text.Contains("dxgi.alwaysOnTopHotkey = ctrl+shift+f12"), "games.cfg keeps always on top and its hotkey");
            Check(GameSettings.NormalizeHotkey("CTRL+ALT+T") == null && GameSettings.NormalizeHotkey("ctrl+alt") == null
               && GameSettings.NormalizeHotkey("ctrl+f25") == null && GameSettings.NormalizeHotkey("off") == "off"
               && GameSettings.NormalizeHotkey("win+pause") == "win+pause", "hotkeys are read as DXUP reads them");
            Check(back.Extra.Count == 1 && back.Extra[0].Key == "d3d11.future", "games.cfg keeps unknown settings");
            Check(!parsed[1].Enabled && parsed[1].Settings.Entries().Count() == 0 && parsed[1].Settings.ShaderPrecompile,
                "a game without settings writes none and precompiles");
            Check(text.Contains("d3d11.sgssaa = alpha") && text.Contains("dxgi.maxFrameLatency = 1") && text.Contains("d3d11.asyncShaders = true")
               && text.Contains("dxgi.lowLatency = false") && text.Contains("dxgi.maxFrameRate = 224.5") && text.Contains("dxgi.frameLimiter = latency")
               && text.Contains("d3d11.upscaler = xess") && !text.Contains("d3d11.upscalerAuto")
               && text.Contains("dxgi.upscale = spatial") && text.Contains("dxgi.renderScale = 0.75") && text.Contains("dxgi.sdrGamma = 2.2")
               && text.Contains("dxgi.spoofVendor = amd") && text.Contains("dxgi.upscaleSharpness = 0.5")
               && text.Contains("dxgi.customVendorId = 10de") && text.Contains("dxgi.customDeviceDesc = NVIDIA GeForce RTX 4090")
               && text.Contains("dxgi.directBackBuffer = false") && text.Contains("d3d9.floatEmulation = strict")
               && text.Contains("d3d9.nanDepth = zero") && text.Contains("d3d9.shaderCompiler = fxc")
               && text.Contains("d3d9.workerThread = true")
               && text.Contains("d3d9.backend = d3d11") && text.Contains("d3d8.backend = d3d11") && text.Contains("ddraw.backend = d3d11")
               && text.Contains("d3d12.submitThread = true") && text.Contains("d3d12.recordThread = true")
               && text.Contains("d3d12.pixelOutputMasks = false") && text.Contains("d3d12.barrierHoisting = false")
               && text.Contains("d3d11.relaxedUavBarriers = false") && text.Contains("d3d12.lazyTargets = true") && text.Contains("d3d12.fastAnisotropy = false"),
                "settings use DXUP's keys");
            Check(GameSettings.ParseHex("xyz") == null && GameSettings.ParseHex("0") == null && GameSettings.ParseHex("0x10000") == null
               && GameSettings.ParseHex("0x8086") == "8086" && GameSettings.ParseHex("0x000010DE") == "10de"
               && GameSettings.ParseHex("12345") == "2345" && GameSettings.ParseHex("123456789abcdef01") == "ffff",
                "GPU ids as DXUP reads them (low 16 bits)");
            var lazy = new GameSettings();
            lazy.Set("d3d12.lazyTargets", "yes");
            lazy.Set("d3d12.fastAnisotropy", "fast");
            Check(!lazy.LazyTargets.HasValue && !lazy.FastAnisotropy.HasValue, "d3d12.lazyTargets = yes is DXUP's automatic choice");
            var worker = GamesConfig.Parse("[game]\ndir = C:\\A\nd3d9.workerThread = false\n\n[game]\ndir = C:\\B\nd3d9.workerThread = auto\n");
            Check(worker[0].Settings.D3d9WorkerThread == false && GamesConfig.Format(worker).Contains("d3d9.workerThread = false")
               && !worker[1].Settings.D3d9WorkerThread.HasValue && !new GameSettings().D3d9WorkerThread.HasValue, "d3d9.workerThread off, on and automatic");
            var commented = GamesConfig.Parse("[game]\ndir = C:\\Games\\#1\nname = Foo #1\nenabled = true # on\n"
                + "d3d11.samplerAnisotropy = 16 # max\ndxgi.customVendorId = 10de # nvidia\n"
                + "dxgi.customDeviceDesc = Radeon RX 7900 #2\nd3d11.future = x # kept\n");
            Check(commented.Count == 1 && commented[0].Dir == @"C:\Games\#1" && commented[0].Name == "Foo #1" && commented[0].Enabled
               && commented[0].Settings.Anisotropy == 16 && commented[0].Settings.CustomVendorId == "10de"
               && commented[0].Settings.CustomDeviceDesc == "Radeon RX 7900" && commented[0].Extra.Count == 1
               && commented[0].Extra[0].Value == "x # kept", "games.cfg settings end at '#' as DXUP reads them");

            string path = Path.Combine(Path.GetTempPath(), "dxup_test_games.cfg");
            GamesConfig.Save(path, parsed);
            GamesConfig.Save(path, parsed);
            byte[] bytes = File.ReadAllBytes(path);
            Check(bytes.Length > 3 && !(bytes[0] == 0xEF && bytes[1] == 0xBB), "games.cfg has no byte order mark");
            Check(GamesConfig.Load(path).Count == 2, "games.cfg saves and loads");
            File.Delete(path);
        }

        static void GamesConfigImport()
        {
            var game = new GameEntry { Dir = @"C:\X", Exe = "x.exe" };
            GamesConfig.Import(game, "d3d11.msaaSamples = 4  # comment\r\nd3d11.msaaForce = yes\r\ndxgi.syncInterval=0\r\nfoo.bar = 1\r\n");
            Check(game.Settings.MsaaSamples == 4 && game.Settings.MsaaForce && game.Settings.SyncInterval == 0 && game.Extra.Count == 1,
                "dxup.conf imports");
            var legacy = new GameEntry { Dir = @"C:\Y", Exe = "y.exe" };
            GamesConfig.Import(legacy, "d3d9.nanDepth = discard\nd3d9.floatEmulation = off\nd3d12.lazyTargets = auto\nd3d12.fastAnisotropy = on\nd3d11.relaxedUavBarriers = on\n");
            Check(legacy.Settings.NanDepth == "discard" && legacy.Settings.FloatEmulation == "off" && !legacy.Settings.LazyTargets.HasValue
               && legacy.Settings.RelaxedUavBarriers == true && legacy.Settings.FastAnisotropy == true && legacy.Extra.Count == 0, "dxup.conf imports the advanced settings");
        }

        static void SteamFiles()
        {
            string modern = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\SteamLibrary\"\n\t\t\"label\"\t\t\"\"\n\t}\n}";
            var paths = SteamLibrary.Pairs(modern).Where(p => p.Key == "path").Select(p => p.Value).ToList();
            Check(paths.Count == 2 && paths[1] == @"D:\SteamLibrary", "libraryfolders.vdf (new format)");
            string old = "\"LibraryFolders\"\n{\n\t\"TimeNextStatsReport\"\t\t\"1\"\n\t\"1\"\t\t\"D:\\\\Steam\"\n}";
            var pairs = SteamLibrary.Pairs(old).ToList();
            Check(pairs.Any(p => p.Key == "1" && p.Value == @"D:\Steam"), "libraryfolders.vdf (old format)");
            string acf = "\"AppState\"\n{\n\t\"appid\"\t\t\"225540\"\n\t\"name\"\t\t\"Just Cause 3\"\n\t\"installdir\"\t\t\"Just Cause 3\"\n}";
            var app = SteamLibrary.Pairs(acf).ToDictionary(p => p.Key, p => p.Value);
            Check(app["appid"] == "225540" && app["name"] == "Just Cause 3" && app["installdir"] == "Just Cause 3", "appmanifest");
        }

        static void BattleNet()
        {
            const string uninstall = @"""C:\ProgramData\Battle.net\Agent\Blizzard Uninstaller.exe"" --lang=enUS --uid=heroes --displayname=""Heroes of the Storm""";
            Check(BattleNetLibrary.Uid(uninstall) == "heroes", "Battle.net game id from the uninstall command");
            Check(BattleNetLibrary.Uid(@"""C:\Program Files\Foo\unins000.exe"" --uid=foo") == null, "other programs are no Battle.net games");

            // A game folder like Heroes of the Storm's: the executable
            // Battle.net names comes first.
            string root = Path.Combine(Path.GetTempPath(), "dxup_battlenet_test");
            if (Directory.Exists(root))
                Directory.Delete(root, true);
            string system = Environment.GetFolderPath(Environment.SpecialFolder.System);
            string start = Path.Combine(root, "Support64", "Switcher_x64.exe");
            string game = Path.Combine(root, "Versions", "Base1", "Game_x64.exe");
            string launcher = Path.Combine(root, "Game Launcher.exe");
            foreach (string exe in new[] { start, game, launcher })
                Directory.CreateDirectory(Path.GetDirectoryName(exe));
            File.Copy(Path.Combine(system, "notepad.exe"), start);
            File.Copy(Path.Combine(system, "dxdiag.exe"), game);
            File.Copy(Path.Combine(system, "notepad.exe"), launcher);
            var found = BattleNetLibrary.Game(uninstall, "Heroes of the Storm", root + "\\", "\"" + start + "\",0");
            Check(found != null && found.Id == "battlenet:heroes" && found.Store == "Battle.net" && found.Dir == root
                  && found.Executables.Count == 3 && found.Executables[0] == start,
                "Battle.net game, the executable Battle.net starts first");
            found = BattleNetLibrary.Game(uninstall, "Heroes of the Storm", root, launcher);
            Check(found != null && found.Executables.Count == 3 && found.Executables[2] == launcher, "a launcher Battle.net starts is not preferred");
            Check(BattleNetLibrary.Game(uninstall.Replace("--uid=heroes", "--uid=battle.net"), "Battle.net", root, start) == null,
                "Battle.net itself is no game");
            Check(BattleNetLibrary.Game(uninstall, "Gone", Path.Combine(root, "missing"), null) == null, "uninstalled leftovers are skipped");
            Check(GameFinder.IsInside(root + @"\Support64", root) && !GameFinder.IsInside(root + @" PTR\Support64", root),
                "a game folder is not a prefix of another");
            Directory.Delete(root, true);
        }

        static void PeHeaders()
        {
            string system = Environment.GetFolderPath(Environment.SpecialFolder.System);
            var notepad64 = PeFile.Read(Path.Combine(system, "notepad.exe"));
            Check(notepad64 != null && notepad64.Is64Bit, "64-bit executable");
            string wow = Environment.GetFolderPath(Environment.SpecialFolder.SystemX86);
            var x86 = PeFile.Read(Path.Combine(wow, "cmd.exe"));
            Check(x86 != null && x86.Machine == PeFile.MachineX86, "32-bit executable");
            var dxdiag = PeFile.Read(Path.Combine(system, "dxdiag.exe"));
            Check(dxdiag != null && dxdiag.Imports.Count > 3, "imports are read");
            Check(PeFile.Read(Path.Combine(system, "drivers", "etc", "hosts")) == null, "a text file is no executable");

            // DXUP builds from before the version resource: by their log marker.
            string dir = Path.Combine(Path.GetTempPath(), "dxup_manager_test_" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(dir);
            try
            {
                string old = Path.Combine(dir, "d3d11.dll");
                File.WriteAllBytes(old, System.Text.Encoding.ASCII.GetBytes("MZ....dxup_info_log.txt...."));
                Check(DxupInstall.IsDxupFile(old), "an old DXUP build is recognised by its log marker");
                Check(!DxupInstall.IsDxupFile(Path.Combine(system, "d3d11.dll")), "Windows' d3d11.dll is not DXUP's");
            }
            finally
            {
                Directory.Delete(dir, true);
            }
        }

        [System.Runtime.InteropServices.DllImport("imagehlp.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
        static extern uint MapFileAndCheckSumW(string file, out uint headerSum, out uint checkSum);

        // The large address aware bit: set with the checksum Windows computes,
        // cleared to the original bytes; a game's own bit stays.
        static void LargeAddress()
        {
            string dir = Path.Combine(Path.GetTempPath(), "dxup_laa_test_" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(dir);
            try
            {
                string wow = Environment.GetFolderPath(Environment.SpecialFolder.SystemX86);
                string original = Path.Combine(wow, "cmd.exe");
                string exe = Path.Combine(dir, "game.exe");
                File.Copy(original, exe);
                Check(LargeAddressAware.Get(exe) == false && !LargeAddressAware.SetByDxup(exe), "a 32-bit executable without the bit");
                Check(LargeAddressAware.Get(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "notepad.exe")) == null,
                    "64-bit executables have no choice");
                LargeAddressAware.Enable(exe);
                Check(LargeAddressAware.Get(exe) == true && LargeAddressAware.SetByDxup(exe)
                    && LargeAddressAware.SameContent(exe + LargeAddressAware.BackupSuffix, original), "the bit is set, the original kept");
                Check(MapFileAndCheckSumW(exe, out uint headerSum, out uint checkSum) == 0 && headerSum == checkSum && checkSum != 0,
                    "the header checksum is Windows' sum");
                LargeAddressAware.Enable(exe);
                Check(LargeAddressAware.SameContent(exe + LargeAddressAware.BackupSuffix, original), "setting it again keeps the original");
                LargeAddressAware.Disable(exe);
                Check(LargeAddressAware.Get(exe) == false && !LargeAddressAware.SetByDxup(exe) && LargeAddressAware.SameContent(exe, original),
                    "clearing it gives the original back");

                // A checksum that was wrong (signed after linking, as Just Cause 2's)
                // stays as it was; clearing in place (an update replaced the
                // executable) gives the original bytes as well.
                byte[] stale = File.ReadAllBytes(original);
                int peStale = BitConverter.ToInt32(stale, 0x3c);
                BitConverter.GetBytes(0x12345678u).CopyTo(stale, peStale + 24 + 64);
                string staleExe = Path.Combine(dir, "stale.exe");
                string staleOriginal = Path.Combine(dir, "stale_original.bin");
                File.WriteAllBytes(staleExe, stale);
                File.WriteAllBytes(staleOriginal, stale);
                LargeAddressAware.Enable(staleExe);
                bool kept = BitConverter.ToUInt32(File.ReadAllBytes(staleExe), peStale + 24 + 64) == 0x12345678u;
                LargeAddressAware.Disable(staleExe);
                bool exact = LargeAddressAware.SameContent(staleExe, staleOriginal);
                Check(kept && exact, "a wrong checksum stays; the original comes back exactly");
                // The backup is of an older version: an update brought an
                // executable with the bit of its own, which stays.
                LargeAddressAware.Enable(staleExe);
                byte[] updated = File.ReadAllBytes(staleExe).Concat(new byte[] { 1 }).ToArray();
                File.WriteAllBytes(staleExe, updated);
                LargeAddressAware.Disable(staleExe);
                Check(LargeAddressAware.Get(staleExe) == true && !LargeAddressAware.SetByDxup(staleExe)
                    && File.ReadAllBytes(staleExe).SequenceEqual(updated), "an update's own bit stays");

                // The game has the bit itself: no backup, and it stays.
                LargeAddressAware.Enable(exe);
                File.Delete(exe + LargeAddressAware.BackupSuffix);
                LargeAddressAware.Enable(exe);
                LargeAddressAware.Disable(exe);
                Check(LargeAddressAware.Get(exe) == true && !LargeAddressAware.SetByDxup(exe), "a game's own bit stays");

                // games.cfg keeps the choice; the deployer sets and clears the bit.
                var game = new GameEntry { Name = "Game", Dir = dir, Exe = "laa.exe", Enabled = true, LargeAddressAware = true };
                var parsed = GamesConfig.Parse(GamesConfig.Format(new[] { game }));
                Check(parsed.Count == 1 && parsed[0].LargeAddressAware, "games.cfg keeps largeAddressAware");
                File.Copy(original, game.ExePath);
                var deployer = new GameDeployer(new DxupInstall(Path.Combine(dir, "install")));
                Check(deployer.Install(game, out string error) && LargeAddressAware.Get(game.ExePath) == true,
                    "activating sets the bit " + error);
                Check(deployer.Remove(game, new[] { game }, out error) && LargeAddressAware.SameContent(game.ExePath, original)
                    && !LargeAddressAware.SetByDxup(game.ExePath), "removing DXUP restores the executable " + error);
                // The executable cannot change (the game runs): nothing does.
                foreach (string bin in new[] { "bin", "bin32" })
                {
                    Directory.CreateDirectory(Path.Combine(dir, "install", bin));
                    // Recognised as DXUP's by the marker name it holds.
                    File.WriteAllBytes(Path.Combine(dir, "install", bin, "d3d11.dll"), System.Text.Encoding.ASCII.GetBytes("dxup_info_log.txt"));
                }
                using (new FileStream(game.ExePath, FileMode.Open, FileAccess.Read, FileShare.Read))
                    Check(!deployer.Install(game, out error) && !File.Exists(Path.Combine(dir, "d3d11.dll"))
                        && !LargeAddressAware.SetByDxup(game.ExePath), "a locked executable: nothing is installed");
                Check(deployer.Install(game, out error) && File.Exists(Path.Combine(dir, "d3d11.dll"))
                    && LargeAddressAware.Get(game.ExePath) == true, "then it installs " + error);
                // Removing while the game runs: refused; uninstalling takes the
                // DLLs and leaves the executable with its backup.
                using (new FileStream(game.ExePath, FileMode.Open, FileAccess.Read, FileShare.Read))
                {
                    Check(!deployer.Remove(game, new[] { game }, out error) && File.Exists(Path.Combine(dir, "d3d11.dll")),
                        "a locked executable: DXUP stays");
                    Check(!deployer.Remove(game, new[] { game }, out error, uninstalling: true) && error != null
                        && !File.Exists(Path.Combine(dir, "d3d11.dll")) && LargeAddressAware.SetByDxup(game.ExePath),
                        "uninstalling with a locked executable: the DLLs go");
                }
                deployer.Remove(game, new[] { game }, out error);

                // Steam's DRM wrapper (a .bind section): the executable stays as it is.
                byte[] bytes = File.ReadAllBytes(original);
                int pe = BitConverter.ToInt32(bytes, 0x3c);
                int sections = pe + 24 + BitConverter.ToUInt16(bytes, pe + 20);
                int count = BitConverter.ToUInt16(bytes, pe + 6);
                System.Text.Encoding.ASCII.GetBytes(".bind\0\0\0").CopyTo(bytes, sections + 40 * (count - 1));
                string drm = Path.Combine(dir, "drm.exe");
                File.WriteAllBytes(drm, bytes);
                bool refused = false;
                try { LargeAddressAware.Enable(drm); } catch (InvalidOperationException) { refused = true; }
                var drmGame = new GameEntry { Name = "Drm", Dir = dir, Exe = "drm.exe", Enabled = true, LargeAddressAware = true };
                Check(LargeAddressAware.SteamDrm(drm) && refused && !LargeAddressAware.Wanted(drmGame) && deployer.Install(drmGame, out error)
                    && LargeAddressAware.Get(drm) == false && !LargeAddressAware.SetByDxup(drm), "Steam DRM: the executable stays " + error);
            }
            finally
            {
                Directory.Delete(dir, true);
            }
        }

        static void Deployer()
        {
            string root = Path.Combine(Path.GetTempPath(), "dxup_deployer_test");
            if (Directory.Exists(root))
                Directory.Delete(root, true);
            string bin = Path.Combine(root, "install", "bin");
            string gameDir = Path.Combine(root, "Game [GOTY] #1");
            Directory.CreateDirectory(bin);
            Directory.CreateDirectory(gameDir);
            // DXUP's DLLs from the build, or skip.
            string build = Path.GetFullPath(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, @"..\..\..\..\..\build_rel\src\d3d11"));
            if (!File.Exists(Path.Combine(build, "d3d11.dll")))
            {
                Console.WriteLine("[SKIP] deployer (no build_rel)");
                return;
            }
            foreach (string dll in DxupInstall.Dlls)
                File.Copy(Path.Combine(build, dll), Path.Combine(bin, dll));
            File.WriteAllText(Path.Combine(gameDir, "d3d11.dll"), "foreign");
            var install = new DxupInstall(Path.Combine(root, "install"));
            var deployer = new GameDeployer(install);
            var game = new GameEntry { Name = "Game", Dir = gameDir, Exe = "game.exe", Enabled = true };
            Check(deployer.State(game) == GameState.Missing, "state before install");
            Check(deployer.Install(game, out string error), "install " + error);
            Check(deployer.State(game) == GameState.Active, "state after install");
            Check(File.ReadAllText(Path.Combine(gameDir, "d3d11.dll" + GameDeployer.BackupSuffix)) == "foreign", "a foreign DLL is backed up");
            var other = new GameEntry { Name = "Other", Dir = gameDir, Exe = "other.exe", Enabled = true };
            Check(deployer.Remove(game, new[] { game, other }, out error) && deployer.State(other) == GameState.Active,
                "a shared folder keeps DXUP while another game uses it");
            DiagnosticMarkers.Set(gameDir, DiagnosticMarkers.Log, true);
            Check(deployer.Remove(game, new[] { game }, out error), "remove " + error);
            Check(!DiagnosticMarkers.AnyOn(gameDir), "remove turns the diagnostics off");
            Check(File.ReadAllText(Path.Combine(gameDir, "d3d11.dll")) == "foreign" && !File.Exists(Path.Combine(gameDir, "dxgi.dll")),
                "remove restores the foreign DLL");

            // A 32-bit game gets the DLLs of bin32.
            string build32 = Path.GetFullPath(Path.Combine(build, @"..\..\..\build_rel32\src\d3d11"));
            if (File.Exists(Path.Combine(build32, "d3d11.dll")))
            {
                string bin32 = Path.Combine(root, "install", "bin32");
                string game32Dir = Path.Combine(root, "Game32");
                Directory.CreateDirectory(bin32);
                Directory.CreateDirectory(game32Dir);
                foreach (string dll in DxupInstall.Dlls)
                    File.Copy(Path.Combine(build32, dll), Path.Combine(bin32, dll));
                string wow = Environment.GetFolderPath(Environment.SpecialFolder.SystemX86);
                File.Copy(Path.Combine(wow, "cmd.exe"), Path.Combine(game32Dir, "game32.exe"));
                var game32 = new GameEntry { Name = "Game32", Dir = game32Dir, Exe = "game32.exe", Enabled = true };
                Check(deployer.SourceDir(game32) == install.BinDir32 && deployer.Install(game32, out error)
                    && deployer.State(game32) == GameState.Active
                    && PeFile.Read(Path.Combine(game32Dir, "d3d11.dll"))?.Is32Bit == true,
                    "a 32-bit game gets the 32-bit DLLs " + error);
                Check(!GameDeployer.DllsFor(game32).Contains("ddraw.dll"), "a Direct3D 11 game gets no legacy DLLs");

                // A Direct3D 7 game (it imports ddraw.dll) gets DXUP's ddraw.dll too.
                string ddraw32 = Path.GetFullPath(Path.Combine(build32, @"..\ddraw\ddraw.dll"));
                string dx7Test = Path.GetFullPath(Path.Combine(build32, @"..\tests\dx7_test_app.exe"));
                if (File.Exists(ddraw32) && File.Exists(dx7Test))
                {
                    File.Copy(ddraw32, Path.Combine(bin32, "ddraw.dll"));
                    string dx7Dir = Path.Combine(root, "Game7");
                    Directory.CreateDirectory(dx7Dir);
                    File.Copy(dx7Test, Path.Combine(dx7Dir, "game7.exe"));
                    File.WriteAllText(Path.Combine(dx7Dir, "ddraw.dll"), "foreign");
                    var game7 = new GameEntry { Name = "Game7", Dir = dx7Dir, Exe = "game7.exe", Enabled = true };
                    Check(GameDeployer.DllsFor(game7).Contains("ddraw.dll") && deployer.Install(game7, out error)
                        && deployer.State(game7) == GameState.Active && DxupInstall.IsDxupFile(Path.Combine(dx7Dir, "ddraw.dll")),
                        "a Direct3D 7 game gets ddraw.dll " + error);
                    Check(deployer.Remove(game7, new[] { game7 }, out error)
                        && File.ReadAllText(Path.Combine(dx7Dir, "ddraw.dll")) == "foreign",
                        "removing restores the game's own ddraw.dll " + error);

                    // An engine DLL next to the executable imports ddraw.dll
                    // (Risen's Engine.dll imports d3d9.dll).
                    File.Copy(dx7Test, Path.Combine(game32Dir, "engine.dll"));
                    Check(GameDeployer.DllsFor(game32).Contains("ddraw.dll"), "a game whose engine DLL imports ddraw.dll gets it");
                    File.Delete(Path.Combine(game32Dir, "engine.dll"));

                    // DXUP's legacy DLL already in the folder is kept up to date.
                    File.Copy(ddraw32, Path.Combine(game32Dir, "ddraw.dll"));
                    Check(GameDeployer.DllsFor(game32).Contains("ddraw.dll"), "DXUP's ddraw.dll in the folder stays up to date");
                    File.Delete(Path.Combine(game32Dir, "ddraw.dll"));
                }
            }
            else
            {
                Console.WriteLine("[SKIP] 32-bit deployer (no build_rel32)");
            }
            Directory.Delete(root, true);
        }

        static void DiagnosticsChecks()
        {
            // Names of the user and the computer never leave in a package.
            string profile = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            string text = Diagnostics.Anonymize(profile + @"\Documents\a.txt; C:\Users\Someone Else\x.log; C:\Users\Public\y; d:/users/bob/z; "
                + Environment.UserName + " on " + Environment.MachineName);
            Check(text.Contains(@"%USERPROFILE%\Documents\a.txt") && text.Contains(@"C:\Users\<user>\x.log") && text.Contains(@"C:\Users\Public\y")
               && text.Contains("d:/users/<user>/z") && text.IndexOf(Environment.UserName, StringComparison.OrdinalIgnoreCase) < 0
               && text.IndexOf(Environment.MachineName, StringComparison.OrdinalIgnoreCase) < 0, "anonymized paths and names: " + text);

            string dir = Path.Combine(Path.GetTempPath(), "dxup_diag_test");
            if (Directory.Exists(dir))
                Directory.Delete(dir, true);
            Directory.CreateDirectory(dir);
            DiagnosticMarkers.Set(dir, DiagnosticMarkers.DebugLayer, true);
            DiagnosticMarkers.Set(dir, DiagnosticMarkers.FrameDump, true);
            Check(DiagnosticMarkers.IsOn(dir, DiagnosticMarkers.DebugLayer) && File.Exists(Path.Combine(dir, "dxup_debug.txt"))
               && DiagnosticMarkers.AnyOn(dir) && !DiagnosticMarkers.IsOn(dir, DiagnosticMarkers.Log), "diagnostic switches are files next to the DLLs");

            // A package with the log (anonymized), a frame as PNG, settings and system information.
            File.WriteAllText(Path.Combine(dir, "logdxup.log"), "[INFO] loaded from " + profile + @"\Games\x\d3d11.dll" + "\r\n");
            using (var bitmap = new System.Drawing.Bitmap(8, 8))
                bitmap.Save(Path.Combine(dir, "dxup_frame_60.bmp"), System.Drawing.Imaging.ImageFormat.Bmp);
            var game = new GameEntry { Name = "Test Game", Dir = dir, Exe = "test.exe", Enabled = true };
            game.Settings.MsaaSamples = 4;
            string zipPath = Path.Combine(Path.GetTempPath(), "dxup_diag_test.zip");
            string error = Diagnostics.CreatePackage(game, GamesConfig.Format(new[] { game }), "1.2.3", zipPath);
            Check(error == null, "diagnostic package " + error);
            if (error == null)
            {
                using (var zip = ZipFile.OpenRead(zipPath))
                {
                    var names = zip.Entries.Select(entry => entry.FullName).ToList();
                    string Read(string name)
                    {
                        using (var reader = new StreamReader(zip.GetEntry(name).Open()))
                            return reader.ReadToEnd();
                    }
                    Check(names.Contains("README.txt") && names.Contains("system.txt") && names.Contains("settings.txt") && names.Contains("crashes.txt")
                       && names.Contains("logs/logdxup.log") && names.Contains("frames/dxup_frame_60.png"), "package contents: " + string.Join(", ", names));
                    string log = names.Contains("logs/logdxup.log") ? Read("logs/logdxup.log") : "";
                    Check(log.Contains(@"%USERPROFILE%\Games\x\d3d11.dll"), "the log in the package is anonymized: " + log.Trim());
                    string system = Read("system.txt");
                    Check(system.Contains("DXUP 1.2.3") && system.Contains("GPU: ") && system.Contains("Diagnostics on: dxup_debug.txt, dxup_frame_dump.txt"),
                        "system.txt names DXUP, the GPU and the switches");
                    Check(Read("settings.txt").Contains("d3d11.msaaSamples = 4"), "settings.txt holds the game's settings");
                }
                File.Delete(zipPath);
            }
            DiagnosticMarkers.ClearAll(dir);
            Check(!DiagnosticMarkers.AnyOn(dir), "all switches off");
            Directory.Delete(dir, true);
        }

        static string TempDir(string name)
        {
            string dir = Path.Combine(Path.GetTempPath(), name + "_" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(dir);
            return dir;
        }

        // Deletes a test folder, read-only files too.
        static void DeleteTree(string dir)
        {
            if (!Directory.Exists(dir))
                return;
            foreach (string file in Directory.GetFiles(dir, "*", SearchOption.AllDirectories))
                File.SetAttributes(file, FileAttributes.Normal);
            Directory.Delete(dir, true);
        }

        // Comments, other sections, lines without '=' and [game] blocks
        // without a dir survive a save, and a second save changes nothing.
        static void GamesConfigKeepsOtherLines()
        {
            string hand = "# my games\n\n[game]\n# Trine 4, patched\nname = Trine\ndir = C:\\Games\\Trine\nexe = trine.exe\n"
                + "a line without equals\nd3d11.msaaSamples = 16\n\n[othertool]\nkey = value\n# tool comment\n\n"
                + "[game]\nname = No dir yet\nd3d11.msaaSamples = 4\n";
            var document = GamesConfig.ParseDocument(hand);
            Check(document.Games.Count == 1 && document.Games[0].Settings.MsaaSamples == 16, "games.cfg with other lines: one game");
            string saved = GamesConfig.Format(document.Games, document);
            Check(saved.Contains("# my games\n") && saved.Contains("# Trine 4, patched\n") && saved.Contains("a line without equals\n")
               && saved.Contains("[othertool]\nkey = value\n# tool comment\n") && saved.Contains("[game]\nname = No dir yet\nd3d11.msaaSamples = 4\n"),
                "games.cfg keeps comments, other sections and blocks without dir: " + saved);
            var again = GamesConfig.ParseDocument(saved);
            Check(GamesConfig.Format(again.Games, again) == saved && again.Games.Count == 1 && again.Games[0].Lines.Count == 2,
                "games.cfg with other lines saves the same twice");
            Check(saved.Split('\n').Count(line => line.StartsWith("# DXUP settings per game")) == 1, "the manager's header is written once");
            // The game's block still ends where DXUP's DLLs see it end.
            int game = saved.IndexOf("dir = C:\\Games\\Trine", StringComparison.Ordinal);
            int other = saved.IndexOf("[othertool]", StringComparison.Ordinal);
            Check(game >= 0 && other > game && saved.IndexOf("d3d11.msaaSamples = 16", StringComparison.Ordinal) < other,
                "other sections come after the games");
            string path = Path.Combine(Path.GetTempPath(), "dxup_test_keep_" + Guid.NewGuid().ToString("N") + ".cfg");
            File.WriteAllText(path, hand);
            var loaded = GamesConfig.LoadDocument(path);
            loaded.Games[0].Settings.MsaaSamples = 8;
            GamesConfig.Save(path, loaded.Games, loaded);
            string written = File.ReadAllText(path);
            Check(written.Contains("[othertool]") && written.Contains("# my games") && written.Contains("d3d11.msaaSamples = 8"),
                "saving a changed setting keeps the other lines");
            File.Delete(path);

            // Values beyond the manager's lists stay as written.
            var odd = GamesConfig.Parse("[game]\ndir = C:\\X\nd3d11.msaaSamples = 16\ndxgi.maxFrameLatency = 8\ndxgi.syncInterval = 2\n"
                + "d3d11.samplerAnisotropy = 1\ndxgi.renderScale = 0.875\nd3d11.samplerLodBias = -0.333\n");
            string oddText = GamesConfig.Format(odd);
            Check(oddText.Contains("d3d11.msaaSamples = 16") && oddText.Contains("dxgi.maxFrameLatency = 8") && oddText.Contains("dxgi.syncInterval = 2")
               && oddText.Contains("d3d11.samplerAnisotropy = 1") && oddText.Contains("dxgi.renderScale = 0.875")
               && oddText.Contains("d3d11.samplerLodBias = -0.333"), "values beyond the lists are written as read: " + oddText);
            var scale = GamesConfig.Parse("[game]\ndir = C:\\X\ndxgi.renderScale = 0.8\n")[0].Settings;
            Check(scale.RenderScale == 80.0, "render scale 0.8 is 80 %");
            Check(GamesConfig.Parse("[game]\ndir = C:\\X\ndxgi.sdrGamma = srgb\n")[0].Settings.SdrGamma == null
               && GamesConfig.Parse("[game]\ndir = C:\\X\ndxgi.sdrGamma = 2.4\n")[0].Settings.SdrGamma == 2.4f, "sdrGamma srgb is Windows' curve, 2.4 is 2.4");

            // [global]: what every game runs with below its own settings.
            foreach (var entry in GameSettings.Defaults)
            {
                var fresh = new GameSettings();
                Check(fresh.Set(entry.Key, entry.Value) && !fresh.Entries().Any(e => e.Key == entry.Key),
                    entry.Key + " = " + entry.Value + " reads back as the default");
            }
            var doc = GamesConfig.ParseDocument("[game]\ndir = C:\\A\nexe = a.exe\nenabled = true\ndxgi.lowLatency = true\n"
                + "[global]\ndxgi.sdrGamma = 2.2\ndxgi.lowLatency = false\nd3d11.asyncShaders = true\n"
                + "[game]\ndir = C:\\B\nexe = b.exe\nenabled = true\nd3d11.asyncShaders = false\ndxgi.sdrGamma = 2.4\n");
            var a = doc.Games[0].Settings;
            var b = doc.Games[1].Settings;
            Check(a.SdrGamma == 2.2f && a.LowLatency && a.AsyncShaders, "a game takes [global] below its own settings");
            Check(b.SdrGamma == 2.4f && !b.LowLatency && !b.AsyncShaders, "a game's own settings win over [global]");
            string globalText = GamesConfig.Format(doc.Games, doc);
            var blocks = globalText.Split(new[] { "\n[" }, StringSplitOptions.None);
            Check(blocks.Length == 4 && blocks[1].StartsWith("global]") && blocks[1].Contains("dxgi.sdrGamma = 2.2")
               && blocks[1].Contains("dxgi.lowLatency = false") && blocks[1].Contains("d3d11.asyncShaders = true"),
                "[global] is written first: " + globalText);
            Check(blocks[2].Contains("dxgi.lowLatency = true") && !blocks[2].Contains("sdrGamma") && !blocks[2].Contains("asyncShaders"),
                "a game's block holds what differs from [global], defaults too: " + blocks[2]);
            Check(blocks[3].Contains("d3d11.asyncShaders = false") && blocks[3].Contains("dxgi.sdrGamma = 2.4") && !blocks[3].Contains("lowLatency"),
                "and nothing it has as [global]: " + blocks[3]);
            var reread = GamesConfig.ParseDocument(globalText);
            Check(GamesConfig.Format(reread.Games, reread) == globalText, "[global] and the games read back as written");
            // A global change: the games that had the global value follow it.
            var before = doc.Global.Settings.Clone();
            doc.Global.Settings.SdrGamma = 2.6f;
            doc.Global.Settings.LowLatency = true;
            GameSettings.FollowGlobal(before, doc.Global.Settings, doc.Games.Select(g => g.Settings));
            Check(a.SdrGamma == 2.6f && b.SdrGamma == 2.4f && a.LowLatency && b.LowLatency,
                "games follow a global change unless they set it themselves");

            // Characters paths cannot hold: the entry stays, flagged.
            var bad = GamesConfig.Parse("[game]\ndir = C:\\Games\\\"Bad|<Name>\nexe = game.exe\nenabled = true\n");
            Check(bad.Count == 1 && !bad[0].ValidPath && GamesConfig.Format(bad).Contains("Bad|<Name>"),
                "a dir with \" | < > is kept and flagged");
        }

        static void SettingOptions()
        {
            var presets = new[] { new Option("game", null), new Option("2x", 2), new Option("4x", 4), new Option("8x", 8) };
            Func<object, string> text = value => value + "x";
            var (options, selected) = Option.Including(presets, 4, text);
            Check(options == presets && selected == presets[2], "a preset value selects its choice");
            (options, selected) = Option.Including(presets, null, text);
            Check(options == presets && selected == presets[0], "no value selects the game's choice");
            (options, selected) = Option.Including(presets, 16, text);
            Check(options.Length == 5 && selected == options[4] && Equals(selected.Value, 16) && selected.Text == "16x",
                "a value beyond the presets is one more choice and keeps its value");
            (options, selected) = Option.Including(new[] { new Option("off", null), new Option("75 %", 75.0) }, 87.5, value => value + " %");
            Check(options.Length == 3 && Equals(selected.Value, 87.5), "a render scale beyond the presets is kept");
        }

        // A 32-bit executable that is read-only: the bit is set and cleared,
        // the executable stays read-only, the backup is never read-only.
        static void LargeAddressReadOnly()
        {
            string dir = TempDir("dxup_laa_ro_test");
            try
            {
                string original = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.SystemX86), "cmd.exe");
                string exe = Path.Combine(dir, "game.exe");
                string backup = exe + LargeAddressAware.BackupSuffix;
                File.Copy(original, exe);
                File.SetAttributes(exe, FileAttributes.ReadOnly);
                bool enabled = false;
                try { LargeAddressAware.Enable(exe); enabled = true; } catch (Exception) { }
                Check(enabled && LargeAddressAware.Get(exe) == true && (File.GetAttributes(exe) & FileAttributes.ReadOnly) != 0
                    && (File.GetAttributes(backup) & FileAttributes.ReadOnly) == 0, "a read-only executable gets the bit and stays read-only");
                bool disabled = false;
                try { LargeAddressAware.Disable(exe); disabled = true; } catch (Exception) { }
                Check(disabled && LargeAddressAware.SameContent(exe, original) && !File.Exists(backup)
                    && (File.GetAttributes(exe) & FileAttributes.ReadOnly) != 0, "clearing it restores the read-only original");

                // A read-only backup left by an older manager: replaced, and
                // removed again.
                File.Copy(original, backup);
                File.SetAttributes(backup, FileAttributes.ReadOnly);
                enabled = disabled = false;
                try { LargeAddressAware.Enable(exe); enabled = true; } catch (Exception) { }
                try { LargeAddressAware.Disable(exe); disabled = true; } catch (Exception) { }
                Check(enabled && disabled && !File.Exists(backup) && LargeAddressAware.SameContent(exe, original),
                    "a read-only backup does not block setting and clearing the bit");

                // Writing fails (the game runs): no backup stays behind.
                using (new FileStream(exe, FileMode.Open, FileAccess.Read, FileShare.Read))
                {
                    try { LargeAddressAware.Enable(exe); } catch (Exception) { }
                }
                Check(!File.Exists(backup) && LargeAddressAware.Get(exe) == false, "a failed write leaves no backup");
            }
            finally
            {
                DeleteTree(dir);
            }
        }

        // Folders that are gone and paths a hand-edited games.cfg cannot use.
        static void DeployerFolders()
        {
            string root = TempDir("dxup_folders_test");
            try
            {
                var deployer = new GameDeployer(new DxupInstall(Path.Combine(root, "install")));
                var gone = new GameEntry { Name = "Gone", Dir = Path.Combine(root, "gone"), Exe = "game.exe", Enabled = true, LargeAddressAware = true };
                Check(deployer.State(gone) == GameState.FolderMissing, "a game whose folder is gone");
                Check(deployer.Remove(gone, new[] { gone }, out string error) && error == null, "a game whose folder is gone can be removed " + error);
                Check(!deployer.Install(gone, out error) && error != null, "a game whose folder is gone cannot be activated");

                var bad = new GameEntry { Name = "Bad", Dir = @"C:\Games\""Bad|<Name>", Exe = "ga|me.exe", Enabled = true };
                bool threw = false;
                GameState state = GameState.Active;
                try
                {
                    state = deployer.State(bad);
                    GameDeployer.DllsFor(bad);
                    GameDeployer.HasLocalConfig(bad);
                    GameDeployer.AntiCheat(bad);
                    deployer.SourceDir(bad);
                    Check(!deployer.Install(bad, out error) && deployer.Remove(bad, new[] { bad }, out error), "a bad path: install refused, remove allowed");
                }
                catch (Exception) { threw = true; }
                Check(!threw && state == GameState.FolderMissing, "a path with \" | < > throws nowhere");
            }
            finally
            {
                DeleteTree(root);
            }
        }

        // Another program's DLL updated over DXUP's (ReShade's dxgi.dll):
        // repairing keeps it as the newest backup, the older one under a
        // name of its own; removing DXUP brings back the newest.
        static void ForeignBackups()
        {
            string root = TempDir("dxup_backup_test");
            try
            {
                string bin = Path.Combine(root, "install", "bin");
                string gameDir = Path.Combine(root, "game");
                Directory.CreateDirectory(bin);
                Directory.CreateDirectory(gameDir);
                foreach (string dll in DxupInstall.Dlls)
                    File.WriteAllText(Path.Combine(bin, dll), "dxup_info_log.txt " + dll);
                string target = Path.Combine(gameDir, "dxgi.dll");
                string backup = target + GameDeployer.BackupSuffix;
                File.WriteAllText(target, "reshade 1");
                var deployer = new GameDeployer(new DxupInstall(Path.Combine(root, "install")));
                var game = new GameEntry { Name = "Game", Dir = gameDir, Exe = "game.exe", Enabled = true };
                Check(deployer.Install(game, out string error) && File.ReadAllText(backup) == "reshade 1", "the foreign DLL is backed up " + error);
                File.WriteAllText(target, "reshade 2");
                Check(deployer.State(game) == GameState.Outdated, "a foreign DLL over DXUP's: outdated");
                Check(deployer.Install(game, out error) && File.ReadAllText(backup) == "reshade 2"
                    && File.ReadAllText(backup + ".1") == "reshade 1" && DxupInstall.IsDxupFile(target),
                    "repairing keeps the newer foreign DLL and the older one " + error);
                // The same file again: it is a copy of the backup, nothing new.
                File.WriteAllText(target, "reshade 2");
                Check(deployer.Install(game, out error) && File.ReadAllText(backup) == "reshade 2" && !File.Exists(backup + ".2"),
                    "a copy of the backup is not backed up twice " + error);
                Check(deployer.Remove(game, new[] { game }, out error) && File.ReadAllText(target) == "reshade 2"
                    && !File.Exists(backup + ".1") && !File.Exists(backup), "removing restores the newest foreign DLL, the older ones go " + error);
            }
            finally
            {
                DeleteTree(root);
            }
        }

        // Names of DLLs in an executable, as ASCII or UTF-16 string literals.
        static void NamesInFile()
        {
            string dir = TempDir("dxup_names_test");
            try
            {
                string wide = Path.Combine(dir, "wide.exe");
                File.WriteAllBytes(wide, new byte[] { 1, 2, 3 }.Concat(System.Text.Encoding.Unicode.GetBytes("xx D3D9.DLL yy")).ToArray());
                string ascii = Path.Combine(dir, "ascii.exe");
                File.WriteAllBytes(ascii, System.Text.Encoding.ASCII.GetBytes("..DDraw.dll.."));
                string neither = Path.Combine(dir, "neither.exe");
                File.WriteAllBytes(neither, System.Text.Encoding.ASCII.GetBytes("d3d9_dll d\u00003d8 dd raw.dll d3d9.dl"));
                var names = DxupInstall.LegacyDlls.ToList();
                Check(GameDeployer.NamesIn(wide, names).SequenceEqual(new[] { "d3d9.dll" }), "a UTF-16 DLL name is found");
                Check(GameDeployer.NamesIn(ascii, names).SequenceEqual(new[] { "ddraw.dll" }), "an ASCII DLL name is found in any case");
                Check(!GameDeployer.NamesIn(neither, names).Any(), "other text is no DLL name");
            }
            finally
            {
                DeleteTree(dir);
            }
        }

        // Which folder the setup installs into, and which it uninstalls.
        static void InstallFolders()
        {
            Check(DxupInstall.TrimFolder(@"D:\") == @"D:\" && DxupInstall.TrimFolder(@"D:\Games\") == @"D:\Games"
               && new DxupInstall(@"D:\").GamesConfigPath == @"D:\games.cfg", "a drive's root keeps its separator");
            string root = TempDir("dxup_folder_test");
            try
            {
                string empty = Path.Combine(root, "empty");
                Directory.CreateDirectory(empty);
                Check(Installer.InstallFolder(empty, null) == empty, "an empty folder is used");
                Check(Installer.InstallFolder(Path.Combine(root, "new"), null) == Path.Combine(root, "new"), "a new folder is used");
                string games = Path.Combine(root, "Games");
                Directory.CreateDirectory(Path.Combine(games, "Some Game"));
                File.WriteAllText(Path.Combine(games, "notes.txt"), "mine");
                Check(Installer.InstallFolder(games + "\\", null) == Path.Combine(games, "DXUP"), "a folder with other files gets a DXUP folder");
                Check(Installer.InstallFolder(games, games) == games, "the registered folder is used");
                Directory.CreateDirectory(Path.Combine(games, "DXUP"));
                File.WriteAllText(Path.Combine(games, "DXUP", "other.txt"), "not DXUP");
                Check(Installer.InstallFolder(games, null) == null, "a DXUP folder with other files is refused");
                File.WriteAllText(Path.Combine(games, "DXUP", Installer.FileList), "README.txt\r\n");
                Check(Installer.InstallFolder(games, null) == null, "a file list without its header is not DXUP's");
                File.WriteAllText(Path.Combine(games, "DXUP", Installer.FileList), Installer.FileListHeader + "\r\nREADME.txt\r\n");
                Check(Installer.InstallFolder(games, null) == Path.Combine(games, "DXUP"), "an installation is upgraded");

                Check(!Installer.MayUninstall(games, null), "a folder that is no installation is not uninstalled");
                Check(Installer.MayUninstall(games, games + "\\"), "the registered installation is uninstalled");
                Check(Installer.MayUninstall(Path.Combine(games, "DXUP"), null), "a folder with the file list is an installation");
                string manager = Path.Combine(root, "manager");
                Directory.CreateDirectory(manager);
                File.Copy(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "notepad.exe"), Path.Combine(manager, DxupInstall.ManagerExe));
                Check(!Installer.MayUninstall(manager, null), "another program named DXUP Manager.exe is no installation");
                File.Copy(typeof(Program).Assembly.Location, Path.Combine(manager, DxupInstall.ManagerExe), true);
                Check(Installer.MayUninstall(manager, null), "DXUP's manager marks an installation");
            }
            finally
            {
                DeleteTree(root);
            }
        }

        // The uninstaller deletes DXUP's files and empty folders only.
        static void Versions()
        {
            string[] order = { "v1.1.2", "1.2.0-beta.1", "1.2.0-beta.9", "v1.2.0-beta.10", "1.2.0", "1.2.1-beta.1", "2.0.0" };
            for (int i = 1; i < order.Length; i++)
                Check(DxupVersion.Parse(order[i - 1]).CompareTo(DxupVersion.Parse(order[i])) < 0, order[i - 1] + " comes before " + order[i]);
            Check(DxupVersion.Parse("nightly") == null && DxupVersion.Parse("") == null && DxupVersion.Parse("1.2") == null
               && DxupVersion.Parse("1.2.0-beta.9+abc").Display == "1.2.0 Beta 9", "versions are read as releases are named");
            string Asset(string name, string digest) => "{\"name\":\"" + name + "\",\"size\":17,\"digest\":" + (digest == null ? "null" : "\"" + digest + "\"")
                + ",\"browser_download_url\":\"https://github.com/Oblivionevil/DXUP/releases/download/x/" + name + "\",\"uploader\":{\"login\":\"x\"}}";
            string Release(string tag, bool draft, params string[] assets) => "{\"url\":\"u\",\"tag_name\":\"" + tag + "\",\"draft\":" + (draft ? "true" : "false")
                + ",\"html_url\":\"h\",\"assets\":[" + string.Join(",", assets) + "]}";
            string hash = "sha256:" + new string('a', 64);
            string json = "[" + string.Join(",", Release("v1.3.0", true, Asset("DXUP-Setup-1.3.0.exe", hash)),
                Release("v1.2.0-beta.11", false, Asset("DXUP-Setup-1.2.0-beta.11.exe", null)),
                Release("v1.2.0-beta.10", false, Asset("DXUP-1.2.0-beta.10-portable.zip", hash), Asset("DXUP-Setup-1.2.0-beta.10.exe", hash)),
                Release("v1.1.3", false, Asset("DXUP-Setup-1.1.3-Upscalers.exe", hash), Asset("DXUP-Setup-1.1.3.exe", hash)),
                Release("nightly", false, Asset("DXUP-Setup-9.9.9.exe", hash))) + "]";
            var beta = Updates.Newest(json, DxupVersion.Parse("1.2.0-beta.9"), true);
            Check(beta != null && beta.Version.Beta == 10 && beta.SetupName == "DXUP-Setup-1.2.0-beta.10.exe" && beta.Size == 17 && beta.Sha256.Length == 64,
                "a beta gets the next one that has a setup with a hash (no draft)");
            var stable = Updates.Newest(json, DxupVersion.Parse("1.1.2"), false);
            Check(stable != null && stable.Version.ToString() == "1.1.3" && stable.SetupName == "DXUP-Setup-1.1.3.exe", "without betas the next full release");
            Check(Updates.Newest(json, DxupVersion.Parse("1.2.0"), true) == null && Updates.Newest("[]", DxupVersion.Parse("1.0.0"), true) == null,
                "nothing older than what is installed");
            Check(Updates.Newest(json.Replace("github.com/Oblivionevil", "example.com/x"), DxupVersion.Parse("1.1.2"), true) == null, "only DXUP's own downloads");
        }

        static void UpscalerRuntimes()
        {
            string root = TempDir("dxup_runtime_test");
            try
            {
                string game = Path.Combine(root, "game");
                Directory.CreateDirectory(game);
                var install = new DxupInstall(Path.Combine(root, "DXUP"));
                string Missing(string upscaler, string frames) =>
                    UpscalerFiles.Missing(install, game, new GameSettings { Upscaler = upscaler, FrameGeneration = frames })?.Id;
                Check(Missing("fsr", "off") == "fsr" && Missing("xess", "off") == "xess" && Missing("dlss", "off") == null && Missing("dxup", "off") == null
                   && Missing("off", "fsr") == null && Missing("dxup", "fsr") == "fsr" && Missing("dlss", "dlss") == "dlss", "missing upscaler files are seen");
                // OptiScaler brings AMD's.
                File.WriteAllText(Path.Combine(game, "OptiScaler.dll"), "x");
                foreach (string name in new[] { "loader", "upscaler", "framegeneration" })
                    File.WriteAllText(Path.Combine(game, "amd_fidelityfx_" + name + "_dx12.dll"), "x");
                Directory.CreateDirectory(UpscalerFiles.SharedFolder(install));
                Check(Missing("fsr", "fsr") == null, "OptiScaler's AMD files count");

                // A download from a server of this test: the right file, a
                // wrong one, one that is there already.
                byte[] data = Encoding.ASCII.GetBytes(new string('d', 300000));
                string sha;
                using (var hash = System.Security.Cryptography.SHA256.Create())
                    sha = BitConverter.ToString(hash.ComputeHash(data)).Replace("-", "").ToLowerInvariant();
                using (var server = new System.Net.HttpListener())
                {
                    int port = new Random().Next(20000, 60000), served = 0;
                    server.Prefixes.Add("http://localhost:" + port + "/");
                    server.Start();
                    var loop = System.Threading.Tasks.Task.Run(() =>
                    {
                        try
                        {
                            while (true)
                            {
                                var context = server.GetContext();
                                served++;
                                byte[] body = context.Request.Url.AbsolutePath == "/bad" ? Encoding.ASCII.GetBytes("nonsense") : data;
                                context.Response.OutputStream.Write(body, 0, body.Length);
                                context.Response.Close();
                            }
                        }
                        catch (Exception) { }
                    });
                    RuntimeGroup Group(string page) => new RuntimeGroup { Id = "t", Files = new[] { new RuntimeFile
                        { Name = "maker.dll", Url = "http://localhost:" + port + page, Size = data.Length, Sha256 = sha } } };
                    string folder = Path.Combine(root, "files"), target = Path.Combine(folder, "maker.dll");
                    UpscalerFiles.Load(Group("/good"), folder, null, System.Threading.CancellationToken.None).GetAwaiter().GetResult();
                    Check(File.ReadAllBytes(target).SequenceEqual(data) && !File.Exists(target + ".part"), "a maker's file is loaded");
                    UpscalerFiles.Load(Group("/good"), folder, null, System.Threading.CancellationToken.None).GetAwaiter().GetResult();
                    Check(served == 1, "a file that is there is not loaded again");
                    File.WriteAllText(target, "older version");
                    string error = null;
                    try { UpscalerFiles.Load(Group("/bad"), folder, null, System.Threading.CancellationToken.None).GetAwaiter().GetResult(); }
                    catch (Exception e) { error = e.Message; }
                    Check(error != null && File.ReadAllText(target) == "older version" && !File.Exists(target + ".part"), "a wrong file never takes the place of one");
                }
            }
            finally { Directory.Delete(root, true); }
        }

        static void StartGuardFile()
        {
            string root = TempDir("dxup_starts_test");
            try
            {
                string file = Path.Combine(root, "starts.cfg");
                Check(!StartGuard.IsNative(file, @"C:\A\a.exe"), "no file, no notice");
                File.WriteAllText(file, "[game]\nexe = C:\\A\\a.exe\nfailed = 2\nnative = true\nbuild = 1.2.0 ab\n\n[game]\nexe = C:\\Ä\\b.exe\nfailed = 1\n");
                Check(StartGuard.IsNative(file, @"c:\a\A.exe") && !StartGuard.IsNative(file, @"C:\Ä\b.exe"), "a game DXUP stays out of is seen");
                Check(StartGuard.Describe(file, @"C:\A\a.exe").Contains("failed = 2"), "its block goes into the diagnostic package");
                StartGuard.Forget(file, @"C:\A\a.exe");
                Check(!StartGuard.IsNative(file, @"C:\A\a.exe") && File.ReadAllText(file).Contains(@"exe = C:\Ä\b.exe"), "turned on again, other games stay");
            }
            finally { Directory.Delete(root, true); }
        }

        // A copy of a system DLL whose version resource says ReShade.
        static void WriteReShade(string path, bool is32Bit)
        {
            string system = Environment.GetFolderPath(is32Bit ? Environment.SpecialFolder.SystemX86 : Environment.SpecialFolder.System);
            byte[] data = File.ReadAllBytes(Path.Combine(system, "version.dll"));
            byte[] key = Encoding.Unicode.GetBytes("ProductName\0");
            int at = 0;
            while (!data.Skip(at).Take(key.Length).SequenceEqual(key))
                at++;
            at += key.Length;
            while (data[at] == 0)
                at++;
            byte[] name = Encoding.Unicode.GetBytes("ReShade\0");
            Buffer.BlockCopy(name, 0, data, at, name.Length);
            File.WriteAllBytes(path, data);
        }

        static void ReShadeBesideDxup()
        {
            string root = TempDir("dxup_reshade_test");
            try
            {
                var install = new DxupInstall(Path.Combine(root, "DXUP"));
                Directory.CreateDirectory(install.BinDir);
                foreach (string dll in DxupInstall.Dlls)
                    File.WriteAllText(Path.Combine(install.BinDir, dll), "dxup_info_log.txt " + dll);
                string dir = Path.Combine(root, "game"), shade = Path.Combine(dir, "ReShade64.dll"), proxy = Path.Combine(dir, "dxgi.dll");
                Directory.CreateDirectory(dir);
                WriteReShade(proxy, false);
                Check(GameDeployer.IsReShade(proxy) && !GameDeployer.IsReShade(Path.Combine(Environment.SystemDirectory, "version.dll")), "ReShade's DLL is known by its version info");
                byte[] original = File.ReadAllBytes(proxy);
                var game = new GameEntry { Name = "x", Dir = dir, Exe = "x.exe", Enabled = true };
                var deployer = new GameDeployer(install);
                Check(deployer.Install(game, out string error) && DxupInstall.IsDxupFile(proxy) && File.Exists(shade)
                   && File.ReadAllBytes(shade).SequenceEqual(original) && GameDeployer.HasReShade(dir), "ReShade stays beside DXUP " + error);
                Check(deployer.Remove(game, new[] { game }, out error) && File.ReadAllBytes(proxy).SequenceEqual(original) && !File.Exists(shade),
                    "without DXUP ReShade has its old name " + error);
                string shade32 = Path.Combine(dir, "ReShade32.dll");
                File.Delete(proxy);
                WriteReShade(proxy, true);
                Check(deployer.Install(game, out error) && File.Exists(shade32) && !File.Exists(shade), "a 32-bit ReShade too " + error);
            }
            finally { Directory.Delete(root, true); }
        }

        static void UninstallFiles()
        {
            string root = TempDir("dxup_uninstall_test");
            try
            {
                string dir = Path.Combine(root, "DXUP");
                string[] own =
                {
                    DxupInstall.ManagerExe, DxupInstall.ManagerExe + ".config", "README.txt", "LICENSE.txt", @"bin\d3d11.dll", @"bin\dxgi.dll",
                    @"bin32\d3d9.dll", @"bin\upscalers\libxess.dll", @"bin\upscalers\licenses\Intel-XeSS-LICENSE.txt", "games.cfg",
                    DxupInstall.UninstallExe, @"bin\listed.dll", @"bin\future.dll", @"bin\d3d11.dll.dxup-old123", "games.cfg.new",
                };
                string[] mine = { "notes.txt", @"bin\user.dll", @"Saves\save1.dat" };
                foreach (string name in own.Concat(mine))
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(Path.Combine(dir, name)));
                    File.WriteAllText(Path.Combine(dir, name), name);
                }
                File.SetAttributes(Path.Combine(dir, "README.txt"), FileAttributes.ReadOnly);
                File.WriteAllText(Path.Combine(root, "outside.txt"), "outside");
                File.WriteAllText(Path.Combine(root, "outside2.txt"), "outside");
                File.WriteAllLines(Path.Combine(dir, Installer.FileList), new[] { Installer.FileListHeader,
                    @"bin\listed.dll", @"..\outside.txt", Path.Combine(root, "outside2.txt"), "notes.txt\\..\\..\\outside.txt" });
                // Another program's list of the same name lists nothing of DXUP's.
                string foreign = Path.Combine(root, "Foreign");
                Directory.CreateDirectory(foreign);
                File.WriteAllText(Path.Combine(foreign, "mine.txt"), "mine");
                File.WriteAllText(Path.Combine(foreign, Installer.FileList), "mine.txt\r\n");
                Check(!Installer.MayUninstall(foreign, null) && Installer.ReadFileList(foreign).Count == 0
                    && Installer.OwnFiles(foreign, Enumerable.Empty<string>(), false).Count == 0, "a list without DXUP's header is ignored");

                var failed = Installer.RemoveFiles(dir, new[] { @"bin\future.dll" }, false, null);
                Check(failed.Count == 0 && own.All(name => !File.Exists(Path.Combine(dir, name))) && !File.Exists(Path.Combine(dir, Installer.FileList)),
                    "uninstalling deletes DXUP's files: " + string.Join(", ", own.Where(name => File.Exists(Path.Combine(dir, name)))));
                Check(mine.All(name => File.Exists(Path.Combine(dir, name))) && File.Exists(Path.Combine(root, "outside.txt"))
                    && File.Exists(Path.Combine(root, "outside2.txt")), "uninstalling keeps the user's files and everything outside");
                Check(!Directory.Exists(Path.Combine(dir, "bin32")) && !Directory.Exists(Path.Combine(dir, @"bin\upscalers"))
                    && Directory.Exists(Path.Combine(dir, "bin")) && Directory.Exists(dir), "empty DXUP folders go, others stay");

                // Settings kept: games.cfg and the list stay, the folder too.
                string kept = Path.Combine(root, "Kept");
                foreach (string name in new[] { "README.txt", "games.cfg", DxupInstall.UninstallExe, @"bin\d3d11.dll" })
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(Path.Combine(kept, name)));
                    File.WriteAllText(Path.Combine(kept, name), name);
                }
                File.WriteAllText(Path.Combine(kept, Installer.FileList), Installer.FileListHeader + "\r\nREADME.txt\r\n");
                string self = Path.Combine(kept, DxupInstall.UninstallExe);
                Installer.RemoveFiles(kept, Enumerable.Empty<string>(), true, self);
                Check(File.Exists(Path.Combine(kept, "games.cfg")) && File.Exists(Path.Combine(kept, Installer.FileList)) && File.Exists(self)
                    && !File.Exists(Path.Combine(kept, "README.txt")) && !Directory.Exists(Path.Combine(kept, "bin"))
                    && Installer.InstallFolder(kept, null) == kept, "kept settings stay for the next installation; the running uninstaller stays");

                // Only DXUP in the folder: it goes as a whole.
                string only = Path.Combine(root, "Only");
                Directory.CreateDirectory(Path.Combine(only, "bin"));
                File.WriteAllText(Path.Combine(only, "bin", "d3d11.dll"), "x");
                File.WriteAllText(Path.Combine(only, DxupInstall.UninstallExe), "x");
                Installer.RemoveFiles(only, Enumerable.Empty<string>(), false, null);
                Check(!Directory.Exists(only), "an installation folder with nothing else goes");

                string command = Installer.SelfDeleteCommand(@"C:\DXUP\uninstall.exe.dxup-old1", @"C:\DXUP");
                Check(command.Contains("for /l") && command.Contains("del /f /q \"C:\\DXUP\\uninstall.exe.dxup-old1\"")
                    && command.Contains("rmdir \"C:\\DXUP\"") && !command.Contains("/s"), "the uninstaller deletes itself after it exited, the folder only when empty");
            }
            finally
            {
                DeleteTree(root);
            }
        }

        [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
        static extern IntPtr LoadLibraryEx(string file, IntPtr reserved, int flags);

        [System.Runtime.InteropServices.DllImport("kernel32.dll")]
        static extern bool FreeLibrary(IntPtr module);

        // A DLL a game loaded from the installation (an upscaler runtime):
        // an upgrade replaces it and an uninstall removes it, the old file
        // renamed and deleted at the next restart.
        static void ReplaceInUse()
        {
            string dir = TempDir("dxup_in_use_test");
            IntPtr module = IntPtr.Zero;
            try
            {
                string system = Environment.GetFolderPath(Environment.SpecialFolder.System);
                string target = Path.Combine(dir, "libxess.dll");
                File.Copy(Path.Combine(system, "version.dll"), target);
                module = LoadLibraryEx(target, IntPtr.Zero, 0x20);   // LOAD_LIBRARY_AS_IMAGE_RESOURCE: mapped as an image
                bool locked = false;
                try { File.Delete(target); } catch (Exception) { locked = true; }
                if (!locked)
                {
                    Console.WriteLine("[SKIP] a DLL in use (could be deleted)");
                    return;
                }
                File.WriteAllText(target + ".new", "new version");
                s_restartDeletes.Clear();
                bool replaced = false;
                try { Installer.ReplaceFile(target + ".new", target); replaced = true; } catch (Exception) { }
                Check(replaced && File.ReadAllText(target) == "new version" && s_restartDeletes.Count == 1
                    && s_restartDeletes[0].StartsWith(target + GameDeployer.OldSuffix, StringComparison.OrdinalIgnoreCase) && File.Exists(s_restartDeletes[0]),
                    "a DLL in use is replaced, the old one goes at the next restart");
                FreeLibrary(module);
                module = IntPtr.Zero;

                // Uninstalling with the DLL in use.
                string inUse = Path.Combine(dir, "bin", "upscalers", "libxess.dll");
                Directory.CreateDirectory(Path.GetDirectoryName(inUse));
                File.Copy(Path.Combine(system, "version.dll"), inUse);
                module = LoadLibraryEx(inUse, IntPtr.Zero, 0x20);
                s_restartDeletes.Clear();
                var failed = Installer.RemoveFiles(dir, Enumerable.Empty<string>(), false, null);
                Check(failed.Count == 0 && !File.Exists(inUse) && s_restartDeletes.Count == 2
                    && s_restartDeletes[1] == Path.Combine(dir, "bin", "upscalers"), "uninstalling: a DLL in use goes at the next restart, its folder after it");
            }
            finally
            {
                if (module != IntPtr.Zero)
                    FreeLibrary(module);
                DeleteTree(dir);
            }
        }

        // OptiScaler from a release archive (a folder in it holds OptiScaler.dll):
        // the game's own file of the same name is kept as *.dxup-backup, the
        // scripts and notes stay out, an update keeps the user's ini and does
        // not back up OptiScaler's own files; removal puts the game's file
        // back and takes the folders it made. Once from a .zip, once from a
        // .7z (Windows' tar, where it can write 7z).
        // OptiScaler.ini edited in place: by section (keys of the same name in
        // several sections), comments and spacing kept, missing keys and
        // sections added, "auto" for keys not set.
        // dxgi.menu / dxgi.menuKey in games.cfg, and what the in-game menu
        // saved (games.user.cfg) taken over into the game of the same folder.
        static void MenuSettings()
        {
            var game = new GameEntry { Name = "Game", Dir = @"C:\Games\Game", Exe = "game.exe" };
            var other = new GameEntry { Name = "Other", Dir = @"C:\Games\Other", Exe = "other.exe" };
            game.Settings.MenuOff = true;
            game.Settings.MenuKey = GameSettings.NormalizeKeys("Strg + F10");
            var lines = game.Settings.Entries().Select(e => e.Key + " = " + e.Value).ToList();
            Check(lines.Contains("dxgi.menu = false") && lines.Contains("dxgi.menuKey = ctrl+f10"), "games.cfg keeps the in-game menu settings");
            var back = new GameSettings();
            back.Set("dxgi.menu", "false");
            back.Set("dxgi.menuKey", "home");
            Check(back.MenuOff && back.MenuKey == null, "the menu's default key is left out");
            string saved = "# saved\r\n[game]\r\ndir = C:\\Games\\Game\\\r\nexe = GAME.exe\r\nd3d11.upscaler = xess\r\ndxgi.maxFrameRate = 90\r\nd3d11.unknownKey = 1\r\n";
            int changed = GamesConfig.TakeOverUserSaves(saved, new[] { game, other }, out string left);
            Check(changed == 1 && game.Settings.Upscaler == "xess" && game.Settings.MaxFrameRate == 90
               && game.Extra.Exists(e => e.Key == "d3d11.unknownKey") && other.Settings.Upscaler != "xess",
                "the in-game menu's saves go to the game of the same folder");
            Check(left == null, "nothing of them stays");
            string strangers = "# saved\n\n[game]\ndir = C:\\Games\\Unknown\nexe = unknown.exe\nd3d11.upscaler = dlss\n\n[game]\ndir = C:\\Games\\Other\nexe = other.exe\ndxgi.sharpen = 0.5\n";
            changed = GamesConfig.TakeOverUserSaves(strangers, new[] { game, other }, out left);
            Check(changed == 1 && left == "# saved\n\n[game]\ndir = C:\\Games\\Unknown\nexe = unknown.exe\nd3d11.upscaler = dlss\n",
                "the saves of a game that is not in the list stay in their file");
            Check(GamesConfig.TakeOverUserSaves(left, new GameEntry[0], out string again) == 0 && again == left, "and stay there");
        }

        static void OptiScalerIniEdit()
        {
            string text = "[FrameGen]\r\n; Enabled\r\nEnabled = auto\r\nFGInput=auto ; comment\r\n\r\n[CAS]\r\nEnabled = false\r\n\r\n[Menu]\r\nShortcutKey = 0x2D\r\n";
            var ini = OptiScalerIni.Parse(text);
            Check(ini.Get("FrameGen", "Enabled") == "auto" && ini.Get("CAS", "Enabled") == "false" && ini.Get("FrameGen", "FGInput") == "auto",
                "OptiScaler.ini: values by section");
            Check(ini.Get("XeFG", "InterpolationCount") == "auto", "OptiScaler.ini: a missing key reads as auto");
            ini.Set("FrameGen", "Enabled", "true");
            ini.Set("FrameGen", "FGInput", "fsrfg");
            ini.Set("CAS", "Enabled", "true");
            ini.Set("Menu", "Scale", "1.5");
            ini.Set("XeFG", "InterpolationCount", "2");
            string saved = ini.ToString();
            Check(saved.Contains("; Enabled\r\nEnabled = true\r\nFGInput=fsrfg\r\n") && saved.Contains("[CAS]\r\nEnabled = true\r\n"),
                "OptiScaler.ini: values set in place, comments and spacing kept");
            Check(saved.Contains("ShortcutKey = 0x2D\r\nScale = 1.5\r\n") && saved.EndsWith("[XeFG]\r\nInterpolationCount = 2\r\n"),
                "OptiScaler.ini: missing keys and sections added");
            var again = OptiScalerIni.Parse(saved);
            Check(again.Get("FrameGen", "Enabled") == "true" && again.Get("CAS", "Enabled") == "true" && again.Get("XeFG", "InterpolationCount") == "2",
                "OptiScaler.ini: read back");
            string dir = Path.Combine(Path.GetTempPath(), "dxup_ini_" + Guid.NewGuid().ToString("N").Substring(0, 8));
            Directory.CreateDirectory(dir);
            try
            {
                again.Save(dir);
                again.Set("Menu", "ShowFps", "true");
                again.Save(dir);
                Check(OptiScalerIni.Load(dir).Get("Menu", "ShowFps") == "true" && !File.Exists(Path.Combine(dir, "OptiScaler.ini.dxup-tmp")),
                    "OptiScaler.ini: saved and replaced");
            }
            finally { Directory.Delete(dir, true); }
        }

        static void OptiScalerFiles()
        {
            string root = Path.Combine(Path.GetTempPath(), "dxup_opti_test");
            if (Directory.Exists(root))
                Directory.Delete(root, true);
            string pack = Path.Combine(root, "pack", "Optiscaler_9.9");
            Directory.CreateDirectory(Path.Combine(pack, "D3D12_Optiscaler"));
            File.WriteAllText(Path.Combine(pack, "OptiScaler.dll"), "opti");
            File.WriteAllText(Path.Combine(pack, "OptiScaler.ini"), "[Upscalers]");
            File.WriteAllText(Path.Combine(pack, "libxess.dll"), "opti xess");
            File.WriteAllText(Path.Combine(pack, "D3D12_Optiscaler", "D3D12Core.dll"), "core");
            File.WriteAllText(Path.Combine(pack, "setup_windows.bat"), "rem");
            File.WriteAllText(Path.Combine(pack, "!! README_EXTRACT ALL FILES TO GAME FOLDER !!.txt"), "readme");
            string zip = Path.Combine(root, "opti.zip");
            ZipFile.CreateFromDirectory(Path.Combine(root, "pack"), zip);
            string sevenZip = Path.Combine(root, "opti.7z");
            var tar = System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(
                Path.Combine(Environment.SystemDirectory, "tar.exe"), "--format 7zip -cf \"" + sevenZip + "\" -C \"" + Path.Combine(root, "pack") + "\" .")
                { UseShellExecute = false, CreateNoWindow = true });
            tar.WaitForExit();
            var archives = new List<string> { zip };
            if (tar.ExitCode == 0 && File.Exists(sevenZip))
                archives.Add(sevenZip);
            else
                Console.WriteLine("[SKIP] OptiScaler .7z: this tar cannot write 7z");
            foreach (string archive in archives)
            {
                string kind = Path.GetExtension(archive);
                string game = Path.Combine(root, "game" + kind);
                Directory.CreateDirectory(game);
                File.WriteAllText(Path.Combine(game, "libxess.dll"), "game xess");
                File.WriteAllText(Path.Combine(game, "dxgi.dll"), "dxup");
                string source = OptiScalerInstaller.Extract(archive, Path.Combine(root, "x" + kind));
                Check(Path.GetFileName(source) == "Optiscaler_9.9", "OptiScaler " + kind + ": the folder with OptiScaler.dll is found");
                int count = OptiScalerInstaller.Install(source, game);
                Check(count == 4 && File.ReadAllText(Path.Combine(game, "OptiScaler.dll")) == "opti"
                   && File.Exists(Path.Combine(game, "D3D12_Optiscaler", "D3D12Core.dll"))
                   && !File.Exists(Path.Combine(game, "setup_windows.bat")) && !Directory.EnumerateFiles(game, "!!*").Any()
                   && File.ReadAllText(Path.Combine(game, "dxgi.dll")) == "dxup",
                    "OptiScaler " + kind + ": its files in, scripts and notes out, DXUP's dxgi.dll untouched");
                Check(File.ReadAllText(Path.Combine(game, "libxess.dll")) == "opti xess"
                   && File.ReadAllText(Path.Combine(game, "libxess.dll" + GameDeployer.BackupSuffix)) == "game xess",
                    "OptiScaler " + kind + ": the game's file of the same name is backed up");
                // The user changes the ini; an update keeps it and the backup.
                File.WriteAllText(Path.Combine(game, "OptiScaler.ini"), "user");
                OptiScalerInstaller.Install(source, game);
                Check(File.ReadAllText(Path.Combine(game, "OptiScaler.ini")) == "user"
                   && File.ReadAllText(Path.Combine(game, "libxess.dll" + GameDeployer.BackupSuffix)) == "game xess",
                    "OptiScaler " + kind + ": an update keeps the user's ini and the game's backup");
                Check(OptiScalerInstaller.IsInstalled(game) && OptiScalerInstaller.InstalledVersion(game) != null,
                    "OptiScaler " + kind + ": seen as installed");
                OptiScalerInstaller.Remove(game);
                Check(!File.Exists(Path.Combine(game, "OptiScaler.dll")) && !File.Exists(Path.Combine(game, "OptiScaler.ini"))
                   && !Directory.Exists(Path.Combine(game, "D3D12_Optiscaler")) && !File.Exists(Path.Combine(game, OptiScalerInstaller.Manifest))
                   && File.ReadAllText(Path.Combine(game, "libxess.dll")) == "game xess"
                   && !File.Exists(Path.Combine(game, "libxess.dll" + GameDeployer.BackupSuffix))
                   && File.ReadAllText(Path.Combine(game, "dxgi.dll")) == "dxup",
                    "OptiScaler " + kind + ": removal puts the game's file back and leaves DXUP");
            }
            Directory.Delete(root, true);
        }

        static void CrashReports()
        {
            string exe = @"D:\Games\Foo\game.exe";
            string own = "Faulting application name: game.exe, version: 1.0.0.0\r\nFaulting application path: D:\\Games\\Foo\\game.exe\r\n";
            string other = "Faulting application name: game.exe, version: 1.0.0.0\r\nFaulting application path: E:\\Other\\game.exe\r\n";
            Check(Diagnostics.IsAbout(own, exe, "game.exe"), "a crash report of the game's program");
            Check(!Diagnostics.IsAbout(other, exe, "game.exe"), "a program of the same name in another folder is left out");
            Check(Diagnostics.IsAbout("Problem signature:\r\nP1: game.exe\r\nP2: 1.0.0.0", exe, "game.exe"), "a report naming the program only");
            Check(!Diagnostics.IsAbout("Faulting application name: mygame.exe, version 1", exe, "game.exe")
               && !Diagnostics.IsAbout("game.exe.config could not be read", exe, "game.exe"), "the name as a whole word only");
            Check(!Diagnostics.IsAbout(own, @"D:\Games\Foo\", ""), "no program, no reports");
        }
    }
}
