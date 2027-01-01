using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;

namespace Dxup.Shared
{
    // Settings DXUP applies to one game; null means "as the game asks".
    public sealed class GameSettings
    {
        public int? Anisotropy;          // 0 = off, 1-16
        public float? LodBias;
        public int? MsaaSamples;         // 2, 4, 8, 16
        public bool MsaaForce;
        public bool MsaaScopeAll;        // false = geometry
        public string Sgssaa = "off";    // off, true, alpha
        public int? SyncInterval;        // 0 = VSync off, 1-4 on
        public int? MaxFrameLatency;     // 1-16
        public bool LowLatency = true;   // one pre-rendered frame, the next held back until the GPU needs it
        public float? MaxFrameRate;      // frames per second at most; null = no limit
        // How MaxFrameRate holds back: auto (least input lag, even frame times while the game's frames come
        // unevenly), latency (the next frame waits), smooth (the real Present waits).
        public string FrameLimiter = "auto";
        public string Reflex = "off";    // dxgi.reflex: NVIDIA Reflex off, on, boost
        public bool AsyncShaders;        // pipelines compile in the background
        public bool ShaderPrecompile = true; // pipelines of earlier runs compile at load
        public string Upscaler = "off";  // off, dlss, fsr, xess, dxup (DXUP's own): in place of the game's TAA
        // Diagnostics keys without controls: d3d11.upscaler alone finds the game's
        // TAA pass or uses DXUP's own (upscalerAuto false turns both off,
        // upscalerInject true starts DXUP's own at once).
        public bool UpscalerAuto = true;
        public bool UpscalerInject;
        public string FrameGeneration = "off";   // off, fsr, dlss: frames generated from the upscaler's inputs
        public string FrameGenerationFrames = "2"; // dxgi.frameGenerationFrames: frames shown per rendered one (2-6), auto; DLSS only
        public string UpscalerQuality = "native";  // d3d11.upscalerQuality: native, quality, balanced, performance, ultra
        public bool SpatialUpscale;      // scale a back buffer smaller than the window up at Present
        public double? RenderScale;      // percent of the asked back buffer size (33-99.99), null = all
        public float? SdrGamma;          // gamma of an SDR picture while Windows runs the monitor in HDR; null = Windows' sRGB curve
        public bool Hdr;                 // dxgi.hdr: SDR games in HDR while Windows runs the monitor in HDR
        public int? HdrPaperWhite;       // nits of the picture's white (80-500); null = Windows' SDR brightness
        public int? HdrPeak;             // nits of the brightest highlights (400-10000); null = the monitor's
        public bool StartGuardOff;       // dxgi.startGuard = false: DXUP also runs after starts that crashed
        public bool AlwaysOnTop;         // the game's window stays above other windows
        public string AlwaysOnTopHotkey; // the global key that turns it off and on ("ctrl+alt+t" form); null = DXUP's ctrl+alt+t
        public bool AlwaysOnTopFocus;    // with AlwaysOnTop: the game takes the keyboard focus back from other programs
        public bool DisableWinKey;       // the Windows key does nothing while the game is in the foreground
        public bool DisableAltTab;       // Alt+Tab does nothing while the game is in the foreground
        public bool HighPriority;        // high CPU priority for the process, high GPU priority for its rendering
        public bool MenuOff;             // dxgi.menu = false: no in-game menu
        public string MenuKey;           // dxgi.menuKey ("home" form); null = DXUP's Home
        public string Adapter;           // part of the GPU's name in lower case, "warp"; null = the game's choice
        public string SpoofVendor;       // nvidia, amd, intel: the GPU the game sees; null = the real one
        public float? SpatialSharpness;  // sharpening of DXUP's upscale at Present (0-1); null = DXUP's 0.2
        public float? Sharpen;           // AMD RCAS sharpening of every frame at Present (0-1); null = off
        public string CustomVendorId;    // hex ids and name the game sees, over SpoofVendor's; null = none
        public string CustomDeviceId;
        public string CustomDeviceDesc;
        public bool DirectBackBuffer = true; // flip model games draw into the real swap chain buffers
        public string FloatEmulation;    // Direct3D 7-9 shaders' 0 * inf: strict, off; null = auto
        public string NanDepth;          // Direct3D 7-9 vertices with NaN depth: discard, zero; null = auto
        public bool FxcCompiler;         // Direct3D 7-9 shaders through Microsoft's compiler instead of DXUP's
        public bool? D3d9WorkerThread;   // Direct3D 8/9 calls translated on a thread of their own; null = once a game's draws take long
        public bool D3d9Direct = true;   // Direct3D 9 on the D3D12 backend itself, without d3d11.dll
        public bool D3d8Direct = true;   // Direct3D 8 the same way
        public bool DdrawDirect = true;  // DirectDraw and Direct3D 7 the same way
        public bool SubmitThread;        // command lists go to the GPU on a thread of their own
        public bool RecordThread;        // command lists are recorded on a second thread
        public bool PixelOutputMasks = true; // pixel shader outputs no target takes leave the shader
        public bool BarrierHoisting = true;  // barriers that wait for nothing move earlier
        public bool? RelaxedUavBarriers; // no barriers between draws of a pipeline into its UAVs; null = DXUP's choice
        public bool? LazyTargets;        // render targets get memory when first written; null = on NVIDIA
        public bool? FastAnisotropy;     // AMD: anisotropic filtering as its Direct3D 11 driver does it; null = Direct3D 10/11, true also 7-9

        public GameSettings Clone() => (GameSettings)MemberwiseClone();

        // Reads one setting as DXUP names it, its value without a comment
        // (GamesConfig.Parse, Import); false for keys it does not know.
        public bool Set(string key, string value)
        {
            switch (key.ToLowerInvariant())
            {
                case "d3d11.sampleranisotropy":
                    // As DXUP reads it: below 0 is the game's own filtering.
                    int? anisotropy = ParseInt(value);
                    Anisotropy = anisotropy >= 0 ? anisotropy : null;
                    return true;
                case "d3d11.samplerlodbias": LodBias = ParseFloat(value); return true;
                case "d3d11.msaasamples":
                    // 0 and 1 leave targets as the game makes them.
                    int? samples = ParseInt(value);
                    MsaaSamples = samples > 1 ? samples : null;
                    return true;
                case "d3d11.msaaforce": MsaaForce = ParseBool(value) ?? false; return true;
                case "d3d11.msaascope": MsaaScopeAll = value.Trim().Equals("all", StringComparison.OrdinalIgnoreCase); return true;
                case "d3d11.sgssaa":
                    if (value.Trim().Equals("alpha", StringComparison.OrdinalIgnoreCase))
                        Sgssaa = "alpha";
                    else
                        Sgssaa = ParseBool(value) == true ? "true" : "off";
                    return true;
                case "dxgi.syncinterval":
                    int? interval = ParseInt(value);
                    SyncInterval = interval >= 0 ? interval : null;
                    return true;
                case "dxgi.maxframelatency":
                    int? latency = ParseInt(value);
                    MaxFrameLatency = latency >= 1 ? latency : null;
                    return true;
                case "dxgi.lowlatency": LowLatency = ParseBool(value) ?? true; return true;
                case "dxgi.maxframerate":
                    float? rate = ParseFloat(value);
                    MaxFrameRate = rate >= 1.0f ? rate : null;
                    return true;
                case "dxgi.framelimiter":
                    string limiter = value.Trim().ToLowerInvariant();
                    FrameLimiter = limiter == "latency" || limiter == "smooth" ? limiter : "auto";
                    return true;
                case "dxgi.reflex":
                    string reflex = value.Trim().ToLowerInvariant();
                    Reflex = reflex == "boost" ? "boost" : ParseBool(value) == true ? "on" : "off";
                    return true;
                case "d3d11.asyncshaders": AsyncShaders = ParseBool(value) ?? false; return true;
                case "d3d11.shaderprecompile": ShaderPrecompile = ParseBool(value) ?? true; return true;
                case "d3d11.upscaler":
                    string kind = value.Trim().ToLowerInvariant();
                    Upscaler = kind == "dlss" || kind == "fsr" || kind == "xess" || kind == "dxup" ? kind : "off";
                    return true;
                case "d3d11.upscalerauto": UpscalerAuto = ParseBool(value) ?? true; return true;
                case "d3d11.upscalerinject": UpscalerInject = ParseBool(value) ?? false; return true;
                case "dxgi.framegeneration":
                    string frameGeneration = value.Trim().ToLowerInvariant();
                    FrameGeneration = frameGeneration == "fsr" || frameGeneration == "dlss" ? frameGeneration : "off";
                    return true;
                case "dxgi.framegenerationframes":
                    int? frames = ParseInt(value);
                    FrameGenerationFrames = value.Trim().Equals("auto", StringComparison.OrdinalIgnoreCase) ? "auto"
                        : frames >= 2 && frames <= 6 ? frames.Value.ToString(CultureInfo.InvariantCulture) : "2";
                    return true;
                case "dxgi.hdr": Hdr = ParseBool(value) ?? false; return true;
                case "dxgi.hdrpaperwhite": HdrPaperWhite = ParseNits(value, 80, 500); return true;
                case "dxgi.hdrpeak": HdrPeak = ParseNits(value, 400, 10000); return true;
                case "dxgi.startguard": StartGuardOff = ParseBool(value) == false; return true;
                case "d3d11.upscalerquality":
                    string quality = value.Trim().ToLowerInvariant();
                    UpscalerQuality = quality == "quality" || quality == "balanced" || quality == "performance" || quality == "ultra" ? quality : "native";
                    return true;
                case "dxgi.upscale": SpatialUpscale = value.Trim().Equals("spatial", StringComparison.OrdinalIgnoreCase); return true;
                case "dxgi.adapter":
                    string adapter = value.Trim().ToLowerInvariant();
                    Adapter = adapter.Length > 0 ? adapter : null;
                    return true;
                case "dxgi.spoofvendor":
                    string vendor = value.Trim().ToLowerInvariant();
                    SpoofVendor = vendor == "nvidia" || vendor == "amd" || vendor == "intel" ? vendor : null;
                    return true;
                case "dxgi.upscalesharpness":
                    float? sharpness = ParseFloat(value);
                    // DXUP's own 0.2 reads as not set, as the manager writes it.
                    SpatialSharpness = sharpness.HasValue && Math.Abs(sharpness.Value - 0.2f) > 0.0005f
                        ? (float?)Math.Min(Math.Max(sharpness.Value, 0.0f), 1.0f) : null;
                    return true;
                case "dxgi.sharpen":
                    float? sharpen = ParseFloat(value);
                    Sharpen = sharpen.HasValue && sharpen.Value > 0.0005f ? (float?)Math.Min(sharpen.Value, 1.0f) : null;
                    return true;
                case "dxgi.customvendorid": CustomVendorId = ParseHex(value); return true;
                case "dxgi.customdeviceid": CustomDeviceId = ParseHex(value); return true;
                case "dxgi.customdevicedesc":
                    CustomDeviceDesc = value.Trim().Length > 0 ? value.Trim() : null;
                    return true;
                case "dxgi.directbackbuffer": DirectBackBuffer = ParseBool(value) ?? true; return true;
                case "d3d9.floatemulation":
                    switch (value.Trim().ToLowerInvariant())
                    {
                        case "strict": case "true": case "on": case "1": FloatEmulation = "strict"; break;
                        case "false": case "off": case "0": FloatEmulation = "off"; break;
                        default: FloatEmulation = null; break;
                    }
                    return true;
                case "d3d9.nandepth":
                    switch (value.Trim().ToLowerInvariant())
                    {
                        case "zero": case "true": case "1": NanDepth = "zero"; break;
                        case "discard": case "false": case "0": NanDepth = "discard"; break;
                        default: NanDepth = null; break;
                    }
                    return true;
                case "d3d9.shadercompiler": FxcCompiler = value.Trim().Equals("fxc", StringComparison.OrdinalIgnoreCase); return true;
                case "d3d9.workerthread": D3d9WorkerThread = ParseChoice(value); return true;
                case "d3d9.backend": D3d9Direct = value.Trim().StartsWith("d3d12", StringComparison.OrdinalIgnoreCase); return true;
                case "d3d8.backend": D3d8Direct = value.Trim().StartsWith("d3d12", StringComparison.OrdinalIgnoreCase); return true;
                case "ddraw.backend": DdrawDirect = value.Trim().StartsWith("d3d12", StringComparison.OrdinalIgnoreCase); return true;
                case "d3d12.submitthread": SubmitThread = ParseBool(value) ?? false; return true;
                case "d3d12.recordthread": RecordThread = ParseBool(value) ?? false; return true;
                case "d3d12.pixeloutputmasks": PixelOutputMasks = ParseBool(value) ?? true; return true;
                case "d3d12.barrierhoisting": BarrierHoisting = ParseBool(value) ?? true; return true;
                case "d3d11.relaxeduavbarriers": RelaxedUavBarriers = ParseBool(value); return true;
                case "d3d12.lazytargets": LazyTargets = ParseChoice(value); return true;
                case "d3d12.fastanisotropy": FastAnisotropy = ParseChoice(value); return true;
                case "dxgi.alwaysontop": AlwaysOnTop = ParseBool(value) ?? false; return true;
                case "dxgi.alwaysontophotkey": AlwaysOnTopHotkey = NormalizeHotkey(value); return true;
                case "dxgi.alwaysontopfocus": AlwaysOnTopFocus = ParseBool(value) ?? false; return true;
                case "dxgi.disablewinkey": DisableWinKey = ParseBool(value) ?? false; return true;
                case "dxgi.disablealttab": DisableAltTab = ParseBool(value) ?? false; return true;
                case "dxgi.highpriority": HighPriority = ParseBool(value) ?? false; return true;
                case "dxgi.menu": MenuOff = ParseBool(value) == false; return true;
                case "dxgi.menukey":
                    string menuKey = NormalizeKeys(value);
                    MenuKey = menuKey == DefaultMenuKey ? null : menuKey;
                    return true;
                case "dxgi.sdrgamma":
                    float? gamma = ParseFloat(value);
                    // As DXUP reads it: 1-3, anything else (srgb, off) is Windows' curve.
                    SdrGamma = gamma.HasValue && gamma.Value >= 1.0f ? (float?)Math.Min(gamma.Value, 3.0f) : null;
                    return true;
                case "dxgi.renderscale":
                    float? scale = ParseFloat(value);
                    // As DXUP reads it (at least 0.33), to a hundredth of a percent.
                    RenderScale = scale.HasValue && scale.Value < 1.0f ? (double?)Math.Max(33.0, Math.Round(scale.Value * 100.0, 2)) : null;
                    return true;
                default: return false;
            }
        }

        // The settings that differ from the game's own behaviour, as DXUP reads them.
        public IEnumerable<KeyValuePair<string, string>> Entries()
        {
            if (Anisotropy.HasValue) yield return Entry("d3d11.samplerAnisotropy", Anisotropy.Value.ToString(CultureInfo.InvariantCulture));
            // Floats with the digits they were written with (-0.333 stays so).
            if (LodBias.HasValue && LodBias.Value != 0.0f) yield return Entry("d3d11.samplerLodBias", LodBias.Value.ToString("0.#####", CultureInfo.InvariantCulture));
            if (MsaaSamples.HasValue) yield return Entry("d3d11.msaaSamples", MsaaSamples.Value.ToString(CultureInfo.InvariantCulture));
            if (MsaaForce) yield return Entry("d3d11.msaaForce", "true");
            if (MsaaScopeAll) yield return Entry("d3d11.msaaScope", "all");
            if (Sgssaa != "off") yield return Entry("d3d11.sgssaa", Sgssaa);
            if (SyncInterval.HasValue) yield return Entry("dxgi.syncInterval", SyncInterval.Value.ToString(CultureInfo.InvariantCulture));
            if (MaxFrameLatency.HasValue) yield return Entry("dxgi.maxFrameLatency", MaxFrameLatency.Value.ToString(CultureInfo.InvariantCulture));
            if (!LowLatency) yield return Entry("dxgi.lowLatency", "false");
            if (MaxFrameRate.HasValue) yield return Entry("dxgi.maxFrameRate", MaxFrameRate.Value.ToString("0.#####", CultureInfo.InvariantCulture));
            if (FrameLimiter != "auto") yield return Entry("dxgi.frameLimiter", FrameLimiter);
            if (Reflex != "off") yield return Entry("dxgi.reflex", Reflex);
            if (AsyncShaders) yield return Entry("d3d11.asyncShaders", "true");
            if (!ShaderPrecompile) yield return Entry("d3d11.shaderPrecompile", "false");
            if (Upscaler != "off") yield return Entry("d3d11.upscaler", Upscaler);
            if (!UpscalerAuto) yield return Entry("d3d11.upscalerAuto", "false");
            if (UpscalerInject) yield return Entry("d3d11.upscalerInject", "true");
            if (FrameGeneration != "off") yield return Entry("dxgi.frameGeneration", FrameGeneration);
            if (FrameGenerationFrames != "2") yield return Entry("dxgi.frameGenerationFrames", FrameGenerationFrames);
            if (UpscalerQuality != "native") yield return Entry("d3d11.upscalerQuality", UpscalerQuality);
            if (SpatialUpscale) yield return Entry("dxgi.upscale", "spatial");
            if (RenderScale.HasValue && RenderScale.Value < 100)
                yield return Entry("dxgi.renderScale", (RenderScale.Value / 100.0).ToString("0.######", CultureInfo.InvariantCulture));
            if (SdrGamma.HasValue) yield return Entry("dxgi.sdrGamma", SdrGamma.Value.ToString("0.0#", CultureInfo.InvariantCulture));
            if (Hdr) yield return Entry("dxgi.hdr", "true");
            if (HdrPaperWhite.HasValue) yield return Entry("dxgi.hdrPaperWhite", HdrPaperWhite.Value.ToString(CultureInfo.InvariantCulture));
            if (HdrPeak.HasValue) yield return Entry("dxgi.hdrPeak", HdrPeak.Value.ToString(CultureInfo.InvariantCulture));
            if (StartGuardOff) yield return Entry("dxgi.startGuard", "false");
            if (AlwaysOnTop) yield return Entry("dxgi.alwaysOnTop", "true");
            if (AlwaysOnTopHotkey != null) yield return Entry("dxgi.alwaysOnTopHotkey", AlwaysOnTopHotkey);
            if (AlwaysOnTopFocus) yield return Entry("dxgi.alwaysOnTopFocus", "true");
            if (DisableWinKey) yield return Entry("dxgi.disableWinKey", "true");
            if (DisableAltTab) yield return Entry("dxgi.disableAltTab", "true");
            if (HighPriority) yield return Entry("dxgi.highPriority", "true");
            if (MenuOff) yield return Entry("dxgi.menu", "false");
            if (MenuKey != null) yield return Entry("dxgi.menuKey", MenuKey);
            if (!string.IsNullOrEmpty(Adapter)) yield return Entry("dxgi.adapter", Adapter);
            if (!string.IsNullOrEmpty(SpoofVendor)) yield return Entry("dxgi.spoofVendor", SpoofVendor);
            if (SpatialSharpness.HasValue)
                yield return Entry("dxgi.upscaleSharpness", SpatialSharpness.Value.ToString("0.#####", CultureInfo.InvariantCulture));
            if (Sharpen.HasValue)
                yield return Entry("dxgi.sharpen", Sharpen.Value.ToString("0.#####", CultureInfo.InvariantCulture));
            if (!string.IsNullOrEmpty(CustomVendorId)) yield return Entry("dxgi.customVendorId", CustomVendorId);
            if (!string.IsNullOrEmpty(CustomDeviceId)) yield return Entry("dxgi.customDeviceId", CustomDeviceId);
            if (!string.IsNullOrEmpty(CustomDeviceDesc)) yield return Entry("dxgi.customDeviceDesc", CustomDeviceDesc);
            if (!DirectBackBuffer) yield return Entry("dxgi.directBackBuffer", "false");
            if (!string.IsNullOrEmpty(FloatEmulation)) yield return Entry("d3d9.floatEmulation", FloatEmulation);
            if (!string.IsNullOrEmpty(NanDepth)) yield return Entry("d3d9.nanDepth", NanDepth);
            if (FxcCompiler) yield return Entry("d3d9.shaderCompiler", "fxc");
            if (D3d9WorkerThread.HasValue) yield return Entry("d3d9.workerThread", D3d9WorkerThread.Value ? "true" : "false");
            if (!D3d9Direct) yield return Entry("d3d9.backend", "d3d11");
            if (!D3d8Direct) yield return Entry("d3d8.backend", "d3d11");
            if (!DdrawDirect) yield return Entry("ddraw.backend", "d3d11");
            if (SubmitThread) yield return Entry("d3d12.submitThread", "true");
            if (RecordThread) yield return Entry("d3d12.recordThread", "true");
            if (!PixelOutputMasks) yield return Entry("d3d12.pixelOutputMasks", "false");
            if (!BarrierHoisting) yield return Entry("d3d12.barrierHoisting", "false");
            if (RelaxedUavBarriers.HasValue) yield return Entry("d3d11.relaxedUavBarriers", RelaxedUavBarriers.Value ? "true" : "false");
            if (LazyTargets.HasValue) yield return Entry("d3d12.lazyTargets", LazyTargets.Value ? "true" : "false");
            if (FastAnisotropy.HasValue) yield return Entry("d3d12.fastAnisotropy", FastAnisotropy.Value ? "true" : "false");
        }

        // On, off or DXUP's automatic choice, as DXUP reads them: anything
        // else is automatic.
        static bool? ParseChoice(string value)
        {
            switch (value.Trim().ToLowerInvariant())
            {
                case "true": case "on": case "1": return true;
                case "false": case "off": case "0": return false;
                default: return null;
            }
        }

        // A brightness in nits within DXUP's limits; null for auto (and what
        // DXUP would not understand).
        static int? ParseNits(string value, int lowest, int highest)
        {
            float? nits = ParseFloat(value);
            return nits.HasValue && nits.Value > 0.0f ? (int?)Math.Min(Math.Max((int)Math.Round(nits.Value), lowest), highest) : null;
        }

        static KeyValuePair<string, string> Entry(string key, string value) => new KeyValuePair<string, string>(key, value);

        public const string DefaultHotkey = "ctrl+alt+t";

        // A hotkey as DXUP reads it (util_topmost.cpp parseHotkey): ctrl, alt,
        // shift, win and one key (a letter, a digit, f1-f24, space, pause,
        // insert, delete, home, end, pageup, pagedown, scrolllock), in lower
        // case and that order; "off" for none. Null for DXUP's default and
        // for a text DXUP would not understand.
        public static string NormalizeHotkey(string text)
        {
            string result = NormalizeKeys(text);
            return result == DefaultHotkey ? null : result;
        }

        // The key that opens DXUP's in-game menu (dxgi.menuKey).
        public const string DefaultMenuKey = "home";

        // A key with modifiers as DXUP reads it (see NormalizeHotkey); null
        // for none and for a text DXUP would not understand.
        public static string NormalizeKeys(string text)
        {
            if (text == null)
                return null;
            string trimmed = text.Trim().ToLowerInvariant();
            if (trimmed == "off" || trimmed == "")
                return trimmed == "off" ? "off" : null;
            bool ctrl = false, alt = false, shift = false, win = false;
            string key = null;
            foreach (string part in trimmed.Split('+'))
            {
                string token = part.Trim();
                if (token == "ctrl" || token == "control" || token == "strg") ctrl = true;
                else if (token == "alt") alt = true;
                else if (token == "shift" || token == "umschalt") shift = true;
                else if (token == "win" || token == "windows") win = true;
                else if (key == null && IsHotkeyKey(token)) key = token;
                else return null;
            }
            if (key == null)
                return null;
            return (ctrl ? "ctrl+" : "") + (alt ? "alt+" : "") + (shift ? "shift+" : "") + (win ? "win+" : "") + key;
        }

        static bool IsHotkeyKey(string token)
        {
            if (token.Length == 1)
                return char.IsLetterOrDigit(token[0]) && token[0] < 128;
            if (token.Length >= 2 && token.Length <= 3 && token[0] == 'f' && int.TryParse(token.Substring(1), out int number))
                return number >= 1 && number <= 24;
            return Array.IndexOf(new[] { "space", "pause", "insert", "delete", "home", "end", "pageup", "pagedown", "scrolllock" }, token) >= 0;
        }

        // Every setting of Entries with the value that gives DXUP's default,
        // which Set reads back as the default: a game's block names it when
        // the game keeps the default against another value in [global]. The
        // GPU a game runs on and the one it sees (adapter, spoofed ids) are
        // each game's own, never global.
        public static readonly KeyValuePair<string, string>[] Defaults =
        {
            Entry("d3d11.samplerAnisotropy", "-1"), Entry("d3d11.samplerLodBias", "0"), Entry("d3d11.msaaSamples", "0"),
            Entry("d3d11.msaaForce", "false"), Entry("d3d11.msaaScope", "geometry"), Entry("d3d11.sgssaa", "off"),
            Entry("dxgi.syncInterval", "-1"), Entry("dxgi.maxFrameLatency", "-1"), Entry("dxgi.lowLatency", "true"),
            Entry("dxgi.maxFrameRate", "0"), Entry("dxgi.frameLimiter", "auto"), Entry("dxgi.reflex", "off"), Entry("d3d11.asyncShaders", "false"),
            Entry("d3d11.shaderPrecompile", "true"), Entry("d3d11.upscaler", "off"), Entry("d3d11.upscalerAuto", "true"),
            Entry("d3d11.upscalerInject", "false"), Entry("dxgi.frameGeneration", "off"), Entry("dxgi.frameGenerationFrames", "2"), Entry("d3d11.upscalerQuality", "native"), Entry("dxgi.upscale", "off"), Entry("dxgi.renderScale", "1"),
            Entry("dxgi.sdrGamma", "srgb"), Entry("dxgi.hdr", "false"), Entry("dxgi.hdrPaperWhite", "auto"), Entry("dxgi.hdrPeak", "auto"),
            Entry("dxgi.startGuard", "true"), Entry("dxgi.alwaysOnTop", "false"), Entry("dxgi.alwaysOnTopHotkey", DefaultHotkey), Entry("dxgi.alwaysOnTopFocus", "false"),
            Entry("dxgi.disableWinKey", "false"), Entry("dxgi.disableAltTab", "false"), Entry("dxgi.highPriority", "false"),
            Entry("dxgi.menu", "true"), Entry("dxgi.menuKey", DefaultMenuKey),
            Entry("dxgi.upscaleSharpness", "0.2"), Entry("dxgi.sharpen", "0"), Entry("dxgi.directBackBuffer", "true"),
            Entry("d3d9.floatEmulation", "auto"), Entry("d3d9.nanDepth", "auto"), Entry("d3d9.shaderCompiler", "dxup"),
            Entry("d3d9.workerThread", "auto"), Entry("d3d9.backend", "d3d12"), Entry("d3d8.backend", "d3d12"),
            Entry("ddraw.backend", "d3d12"), Entry("d3d12.submitThread", "false"), Entry("d3d12.recordThread", "false"),
            Entry("d3d12.pixelOutputMasks", "true"), Entry("d3d12.barrierHoisting", "true"),
            Entry("d3d11.relaxedUavBarriers", "auto"), Entry("d3d12.lazyTargets", "auto"), Entry("d3d12.fastAnisotropy", "auto"),
        };

        // The value of every setting of Defaults, as written.
        public Dictionary<string, string> AllEntries()
        {
            var all = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (var entry in Defaults)
                all[entry.Key] = entry.Value;
            foreach (var entry in Entries())
                all[entry.Key] = entry.Value;
            return all;
        }

        static bool IsGlobalKey(string key) => Defaults.Any(entry => entry.Key.Equals(key, StringComparison.OrdinalIgnoreCase));

        // A game's block below [global]: the settings in which the game
        // differs from the global ones (DXUP reads [global] first, then the
        // game's block over it).
        public IEnumerable<KeyValuePair<string, string>> EntriesOver(GameSettings global)
        {
            if (global == null)
            {
                foreach (var entry in Entries())
                    yield return entry;
                yield break;
            }
            var mine = AllEntries();
            var theirs = global.AllEntries();
            var written = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (var entry in Entries())
            {
                if (IsGlobalKey(entry.Key) && theirs[entry.Key] == entry.Value)
                    continue;
                written.Add(entry.Key);
                yield return entry;
            }
            foreach (var entry in Defaults)
                if (!written.Contains(entry.Key) && mine[entry.Key] != theirs[entry.Key])
                    yield return Entry(entry.Key, mine[entry.Key]);
        }

        // [global] changed from before to now: the games that had a setting
        // as it was globally (did not set it themselves) follow it.
        public static void FollowGlobal(GameSettings before, GameSettings now, IEnumerable<GameSettings> games)
        {
            var old = before.AllEntries();
            var changed = now.AllEntries().Where(entry => old[entry.Key] != entry.Value).ToList();
            if (changed.Count == 0)
                return;
            foreach (var game in games)
            {
                var mine = game.AllEntries();
                foreach (var entry in changed)
                    if (mine[entry.Key] == old[entry.Key])
                        game.Set(entry.Key, entry.Value);
            }
        }

        // DXUP reads a value up to a '#' (a comment): what a game sees.
        public static string BeforeComment(string value)
        {
            int comment = value.IndexOf('#');
            return (comment >= 0 ? value.Substring(0, comment) : value).Trim();
        }

        static int? ParseInt(string value) =>
            int.TryParse(value.Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out int parsed) ? parsed : (int?)null;

        static float? ParseFloat(string value) =>
            float.TryParse(value.Trim(), NumberStyles.Float, CultureInfo.InvariantCulture, out float parsed) ? parsed : (float?)null;

        // A GPU id as DXUP reads it: hex digits (0x allowed), the low 16 bits
        // (strtoul: too many digits give all ones), in lower case; null for
        // none or 0.
        public static string ParseHex(string value)
        {
            string hex = value.Trim().ToLowerInvariant();
            if (hex.StartsWith("0x", StringComparison.Ordinal))
                hex = hex.Substring(2);
            if (hex.Length == 0 || !hex.All(Uri.IsHexDigit))
                return null;
            ulong id = ulong.TryParse(hex, NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out ulong parsed)
                && parsed <= uint.MaxValue ? parsed : uint.MaxValue;
            id &= 0xffff;
            return id != 0 ? id.ToString("x", CultureInfo.InvariantCulture) : null;
        }

        static bool? ParseBool(string value)
        {
            switch (value.Trim().ToLowerInvariant())
            {
                case "true": case "yes": case "on": case "1": return true;
                case "false": case "no": case "off": case "0": return false;
                default: return null;
            }
        }
    }

    // A game DXUP is set up for: its executable, whether DXUP's DLLs are in
    // its folder, and its settings.
    public sealed class GameEntry
    {
        public string Name = "";
        public string Dir = "";
        public string Exe = "";
        public string AppId = "";
        public bool Enabled;
        // 32-bit games: the executable large address aware (4 GB) while DXUP
        // is in the folder (see LargeAddressAware).
        public bool LargeAddressAware;
        public GameSettings Settings = new GameSettings();
        // Lines DXUP or a newer manager knows, kept as they are.
        public List<KeyValuePair<string, string>> Extra = new List<KeyValuePair<string, string>>();
        // Comments and other lines of the block without a setting, as written.
        public List<string> Lines = new List<string>();

        // Hand-edited files may hold characters paths cannot.
        public string ExePath => Dir.TrimEnd('\\', '/') + "\\" + Exe;

        // Whether dir and exe can be used as paths: a hand-edited games.cfg
        // may hold characters they cannot (" < > | and control characters),
        // which the file functions refuse with an exception.
        public bool ValidPath =>
            Dir.Length != 0 && Dir.IndexOfAny(Path.GetInvalidPathChars()) < 0
            && Exe.IndexOfAny(Path.GetInvalidFileNameChars()) < 0;
    }

    // What games.cfg holds besides the games' blocks, kept as written when
    // DXUP Manager saves it: lines before the first section (the user's
    // comments), other sections and [game] blocks without a dir.
    public sealed class GamesDocument
    {
        public List<GameEntry> Games = new List<GameEntry>();
        // [global]: settings for every game, below each game's own. Its
        // settings, unknown lines and comments (Name, Dir and so on unused).
        public GameEntry Global = new GameEntry();
        public List<string> Head = new List<string>();
        public List<string> Tail = new List<string>();
    }

    // games.cfg in the DXUP installation: one [game] block per game, read
    // by DXUP's DLLs (the block whose dir is the folder they are in). UTF-8
    // without a byte order mark; '#' starts a comment only at the start of
    // a line, so paths may contain it.
    public static class GamesConfig
    {
        public const string FileName = "games.cfg";

        // The comment Format starts the file with (not kept as the user's).
        static readonly string[] s_header =
        {
            "# DXUP settings per game, written by DXUP Manager.",
            "# DXUP's DLLs use the block whose dir is the folder they were copied to.",
            "# [global] holds settings for every game; a game's block overrides them.",
        };

        public static List<GameEntry> Parse(string text) => ParseDocument(text).Games;

        public static GamesDocument ParseDocument(string text)
        {
            var document = new GamesDocument();
            GameEntry current = null;
            List<string> block = null;     // the [game] block as written
            bool section = false;          // past the first section header
            bool inGlobal = false;
            // Each game's settings as written, applied over [global] at the end.
            var ownSettings = new Dictionary<GameEntry, List<KeyValuePair<string, string>>>();
            foreach (string raw in text.Replace("\r\n", "\n").Split('\n'))
            {
                string written = raw.TrimEnd('\r').TrimStart((char)0xFEFF);
                string line = raw.Trim().TrimStart((char)0xFEFF).Trim();
                if (line.Length != 0 && line[0] == '[')
                {
                    if (!inGlobal)
                        EndBlock(document, current, block);
                    current = null;
                    block = null;
                    section = true;
                    inGlobal = false;
                    if (line.Equals("[game]", StringComparison.OrdinalIgnoreCase))
                    {
                        current = new GameEntry();
                        block = new List<string> { written };
                    }
                    else if (line.Equals("[global]", StringComparison.OrdinalIgnoreCase))
                    {
                        // Several [global] blocks read as one, as DXUP does.
                        current = document.Global;
                        block = new List<string>();
                        inGlobal = true;
                    }
                    else
                    {
                        // Another program's section: DXUP's DLLs skip it.
                        document.Tail.Add(written);
                    }
                    continue;
                }
                if (!section)
                {
                    if (!s_header.Contains(line))
                        document.Head.Add(written);
                    continue;
                }
                if (current == null)
                {
                    document.Tail.Add(written);
                    continue;
                }
                block.Add(written);
                if (line.Length == 0)
                    continue;
                int equals = line.IndexOf('=');
                if (line[0] == '#' || equals < 0)
                {
                    current.Lines.Add(line);
                    continue;
                }
                string key = line.Substring(0, equals).Trim();
                string value = line.Substring(equals + 1).Trim();
                switch (key.ToLowerInvariant())
                {
                    case "name": current.Name = value; break;
                    case "dir": current.Dir = value; break;
                    case "exe": current.Exe = value; break;
                    case "appid": current.AppId = value; break;
                    case "enabled": current.Enabled = IsTrue(GameSettings.BeforeComment(value)); break;
                    case "largeaddressaware": current.LargeAddressAware = IsTrue(GameSettings.BeforeComment(value)); break;
                    default:
                        // DXUP reads the settings up to a '#' (name, dir and
                        // exe are taken whole). Unknown lines stay as written.
                        if (!current.Settings.Set(key, GameSettings.BeforeComment(value)))
                            current.Extra.Add(new KeyValuePair<string, string>(key, value));
                        else if (!inGlobal)
                        {
                            if (!ownSettings.TryGetValue(current, out var list))
                                ownSettings[current] = list = new List<KeyValuePair<string, string>>();
                            list.Add(new KeyValuePair<string, string>(key, GameSettings.BeforeComment(value)));
                        }
                        break;
                }
            }
            if (!inGlobal)
                EndBlock(document, current, block);
            // What a game runs with: [global], then its own settings.
            foreach (var game in document.Games)
            {
                game.Settings = document.Global.Settings.Clone();
                if (ownSettings.TryGetValue(game, out var list))
                    foreach (var entry in list)
                        game.Settings.Set(entry.Key, entry.Value);
            }
            Trim(document.Head, true);
            Trim(document.Tail, false);
            return document;
        }

        // A block with a dir is a game; one without stays as written.
        static void EndBlock(GamesDocument document, GameEntry game, List<string> block)
        {
            if (game == null)
                return;
            if (game.Dir.Length != 0)
                document.Games.Add(game);
            else
                document.Tail.AddRange(block);
        }

        // Without the blank lines Format puts between blocks.
        static void Trim(List<string> lines, bool start)
        {
            while (lines.Count != 0 && lines[lines.Count - 1].Trim().Length == 0)
                lines.RemoveAt(lines.Count - 1);
            while (start && lines.Count != 0 && lines[0].Trim().Length == 0)
                lines.RemoveAt(0);
        }

        static bool IsTrue(string value) => value.Equals("true", StringComparison.OrdinalIgnoreCase) || value == "1";

        // The games and, from the document they were read with, the lines
        // the manager does not know.
        public static string Format(IEnumerable<GameEntry> games, GamesDocument kept = null)
        {
            var text = new StringBuilder();
            foreach (string line in s_header)
                text.Append(line).Append('\n');
            foreach (string line in kept?.Head ?? Enumerable.Empty<string>())
                text.Append(line).Append('\n');
            var global = kept?.Global;
            if (global != null && (global.Settings.Entries().Any() || global.Extra.Count != 0 || global.Lines.Count != 0))
            {
                text.Append("\n[global]\n");
                foreach (var entry in global.Settings.Entries())
                    Line(text, entry.Key, entry.Value);
                foreach (var entry in global.Extra)
                    Line(text, entry.Key, entry.Value);
                foreach (string line in global.Lines)
                    text.Append(line.Replace("\r", "").Replace("\n", " ")).Append('\n');
            }
            foreach (var game in games)
            {
                text.Append("\n[game]\n");
                Line(text, "name", game.Name);
                Line(text, "dir", game.Dir);
                Line(text, "exe", game.Exe);
                if (game.AppId.Length != 0)
                    Line(text, "appid", game.AppId);
                Line(text, "enabled", game.Enabled ? "true" : "false");
                if (game.LargeAddressAware)
                    Line(text, "largeAddressAware", "true");
                foreach (var entry in game.Settings.EntriesOver(global?.Settings))
                    Line(text, entry.Key, entry.Value);
                foreach (var entry in game.Extra)
                    Line(text, entry.Key, entry.Value);
                foreach (string line in game.Lines)
                    text.Append(line.Replace("\r", "").Replace("\n", " ")).Append('\n');
            }
            if (kept != null && kept.Tail.Count != 0)
            {
                text.Append('\n');
                foreach (string line in kept.Tail)
                    text.Append(line).Append('\n');
            }
            return text.ToString();
        }

        static void Line(StringBuilder text, string key, string value)
        {
            // Values are single lines.
            text.Append(key).Append(" = ").Append(value.Replace("\r", "").Replace("\n", " ")).Append('\n');
        }

        public static List<GameEntry> Load(string path) => LoadDocument(path).Games;

        // What DXUP's in-game menu saved (%LOCALAPPDATA%\DXUP\games.user.cfg:
        // [game] blocks with dir, exe and settings): taken over into the games
        // of the same folder and executable. The number of games changed; left:
        // what stays in the file, the blocks of games that are not in the list
        // (null: nothing). (DXUP_USER_GAMES_FILE: another file, as for DXUP.)
        public static string UserSavesPath
        {
            get
            {
                string other = Environment.GetEnvironmentVariable("DXUP_USER_GAMES_FILE");
                return !string.IsNullOrEmpty(other) ? other
                    : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "DXUP", "games.user.cfg");
            }
        }

        public static int TakeOverUserSaves(string text, IEnumerable<GameEntry> games, out string left)
        {
            int changed = 0;
            string dir = null, exe = null;
            var settings = new List<KeyValuePair<string, string>>();
            var head = new StringBuilder();
            var block = new StringBuilder();
            var kept = new StringBuilder();
            void Apply()
            {
                if (dir == null || settings.Count == 0)
                    return;
                int before = changed;
                foreach (var game in games)
                {
                    if (!string.Equals(game.Dir.TrimEnd('\\', '/'), dir.TrimEnd('\\', '/'), StringComparison.OrdinalIgnoreCase)
                     || (exe != null && exe.Length != 0 && !string.Equals(game.Exe, exe, StringComparison.OrdinalIgnoreCase)))
                        continue;
                    foreach (var setting in settings)
                    {
                        if (!game.Settings.Set(setting.Key, setting.Value))
                        {
                            game.Extra.RemoveAll(e => string.Equals(e.Key, setting.Key, StringComparison.OrdinalIgnoreCase));
                            game.Extra.Add(setting);
                        }
                    }
                    changed++;
                }
                if (changed == before)
                    kept.Append(kept.Length == 0 ? "" : "\n").Append(block.ToString().TrimEnd()).Append('\n');
            }
            foreach (string raw in text.Replace("\r\n", "\n").Split('\n'))
            {
                string line = raw.Trim();
                if (line.StartsWith("["))
                {
                    Apply();
                    block.Clear();
                }
                (line.StartsWith("[") || block.Length != 0 ? block : head).Append(raw).Append('\n');
                if (line.Length == 0 || line[0] == '#')
                    continue;
                if (line.StartsWith("["))
                {
                    dir = exe = null;
                    settings.Clear();
                    if (line.Equals("[game]", StringComparison.OrdinalIgnoreCase))
                        dir = "";
                    continue;
                }
                int equals = line.IndexOf('=');
                if (dir == null || equals <= 0)
                    continue;
                string key = line.Substring(0, equals).Trim(), value = line.Substring(equals + 1).Trim();
                if (key.Equals("dir", StringComparison.OrdinalIgnoreCase))
                    dir = value;
                else if (key.Equals("exe", StringComparison.OrdinalIgnoreCase))
                    exe = value;
                else
                    settings.Add(new KeyValuePair<string, string>(key, value));
            }
            Apply();
            left = kept.Length == 0 ? null : head.ToString() + kept;
            return changed;
        }

        public static GamesDocument LoadDocument(string path)
        {
            if (!File.Exists(path))
                return new GamesDocument();
            return ParseDocument(File.ReadAllText(path, Encoding.UTF8));
        }

        // Written to a temporary file and swapped in, so a game starting
        // meanwhile reads either the old or the new file. kept: the
        // document the games were loaded with, whose other lines stay.
        public static void Save(string path, IEnumerable<GameEntry> games, GamesDocument kept = null)
        {
            string temp = path + ".new";
            File.WriteAllText(temp, Format(games, kept), new UTF8Encoding(false));
            if (File.Exists(path))
                File.Replace(temp, path, null);
            else
                File.Move(temp, path);
        }

        // A dxup.conf of the game's folder (it would take precedence over
        // games.cfg): its settings and lines DXUP knows otherwise.
        public static void Import(GameEntry game, string confText)
        {
            foreach (string raw in confText.Replace("\r\n", "\n").Split('\n'))
            {
                string line = raw;
                int comment = line.IndexOf('#');
                if (comment >= 0)
                    line = line.Substring(0, comment);
                int equals = line.IndexOf('=');
                if (equals < 0)
                    continue;
                string key = line.Substring(0, equals).Trim();
                string value = line.Substring(equals + 1).Trim();
                if (key.Length == 0 || value.Length == 0)
                    continue;
                if (!game.Settings.Set(key, value))
                    game.Extra.Add(new KeyValuePair<string, string>(key, value));
            }
        }
    }
}
