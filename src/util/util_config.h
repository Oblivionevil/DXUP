#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace dxup {

  // User settings from dxup.conf next to the DLL, read once. One setting per
  // line as "key = value"; '#' starts a comment; keys ignore case. Settings
  // that are missing or do not parse keep the application's behaviour.
  //
  //   d3d11.samplerAnisotropy = 16   force anisotropic filtering (0 turns it off)
  //   d3d11.samplerLodBias = -0.5    add to every sampler's mip LOD bias
  //   d3d11.msaaSamples = 8          render multisampled targets with this many
  //                                  samples (raises, never lowers)
  //   d3d11.msaaForce = true         also multisample render targets and depth
  //                                  buffers of the swap chain's size that the
  //                                  application draws without (experimental)
  //   d3d11.msaaScope = geometry     which draws msaaForce multisamples: those
  //                                  with a depth buffer bound, and those onto
  //                                  multisampled contents (geometry, default),
  //                                  or every draw onto such a target (all)
  //   d3d11.sgssaa = true            supersample where targets are multisampled
  //                                  (pixel shaders run per sample); alpha
  //                                  only supersamples shaders that discard
  //                                  pixels (alpha-tested foliage, fences)
  //   d3d11.asyncShaders = true      compile shaders (pipelines) on background
  //                                  threads; draws skip while theirs compile
  //   d3d11.upscaler = dlss          temporal upscaling and anti-aliasing with
  //                                  DLSS, FSR, XeSS or dxup (DXUP's own, which
  //                                  needs no runtime and runs in 32-bit games):
  //                                  the game's TAA pass replaced where DXUP
  //                                  finds one, DXUP's own TAA (jitter, motion
  //                                  vectors, masks) where not; nothing else to
  //                                  set (off: none)
  //   d3d11.upscalerSharpness = 0.3  FSR's sharpening (0 turns it off)
  //   d3d11.upscalerShader = <hash>  another Unreal Engine 4 TAA shader to
  //                                  replace (hash as the dispatch trace shows)
  //   d3d11.upscalerAuto = false     diagnostics: no search for the game's
  //                                  TAA pass and no injected TAA (only
  //                                  passes DXUP knows; default true)
  //   d3d11.upscalerQuality = quality  the scene is drawn smaller (quality
  //                                  1.5x, balanced 1.7x, performance 2x,
  //                                  ultra 3x per side) inside the game's own
  //                                  targets, and the upscaler writes the
  //                                  whole picture; native (default): the
  //                                  game's own size, anti-aliasing only
  //   d3d11.upscalerInject = true    DXUP's own TAA from the start (without
  //                                  waiting 600 frames for a TAA pass of the
  //                                  game's; the camera, once measured, is
  //                                  kept in dxup_upscaler.txt, which
  //                                  starts it at once too)
  //   dxgi.upscale = spatial         a back buffer smaller than the window is
  //                                  scaled up at Present by DXUP (Catmull-Rom
  //                                  and AMD's RCAS sharpening) instead of by
  //                                  the system's bilinear stretch
  //   dxgi.upscaleSharpness = 0.2    its sharpening (0 turns it off)
  //   dxgi.frameGeneration = dlss    NVIDIA DLSS frame generation (GeForce RTX
  //                                  40 and newer, 64 bit, Windows' hardware-
  //                                  accelerated GPU scheduling on)
  //   dxgi.frameGenerationFrames = 2 with dlss: frames shown for each one the
  //                                  game draws (2-6, RTX 50: more than 2;
  //                                  auto: as many as the display takes)
  //   dxgi.frameGeneration = fsr     AMD FSR frame generation (FidelityFX
  //                                  API): a frame generated between every
  //                                  two, from the inputs DXUP gives the
  //                                  upscaler (d3d11.upscaler with a profile,
  //                                  upscalerAuto or upscalerInject); with
  //                                  OptiScaler.dll next to the game, it
  //                                  takes these calls (its FG output)
  //   dxgi.sharpen = 0.5             AMD FidelityFX RCAS sharpening of every
  //                                  frame at Present, at the game's own size
  //                                  (0-1, 0 off: default); not for HDR
  //                                  buffers; with dxgi.upscale its
  //                                  upscaleSharpness applies instead
  //   dxgi.renderScale = 0.75        the application gets back buffers of this
  //                                  share of the size it asks for (0.33-1)
  //                                  and renders at that size; DXUP scales
  //                                  them up at Present (as dxgi.upscale)
  //   dxgi.syncInterval = 0          force VSync off (0) or on (1-4)
  //   dxgi.sdrGamma = 2.2            with Windows HDR on, the picture of an SDR
  //                                  game shows with this gamma instead of
  //                                  the sRGB curve Windows assumes (darker
  //                                  shadows, as on an SDR monitor); "srgb"
  //                                  (default) leaves it to Windows
  //   dxgi.reflex = on               NVIDIA Reflex on GeForce GPUs in place of
  //                                  dxgi.lowLatency's wait (default off: as good
  //                                  in DXUP's measurements; boost also keeps the
  //                                  GPU's clock up)
  //   dxgi.hdr = true                with Windows HDR on, SDR games show in HDR:
  //                                  highlights brighter than the rest of the
  //                                  picture, which stays as it is (HDR10 output;
  //                                  games with HDR of their own are left alone)
  //   dxgi.hdrPaperWhite = 200       nits of its white (80-500; default auto:
  //                                  Windows' SDR brightness of the monitor)
  //   dxgi.hdrPeak = 1000            nits of the brightest highlights (400-10000;
  //                                  default auto: the monitor's, at most two and
  //                                  a half times the white)
  //   dxgi.alwaysOnTop = true        the game's window stays above all other
  //                                  windows (windowed and borderless games)
  //   dxgi.alwaysOnTopHotkey = ctrl+alt+t  turns that off and on again from any
  //                                  program (ctrl, alt, shift, win plus a
  //                                  letter, digit or f1-f24; "off": no key)
  //   dxgi.alwaysOnTopFocus = true   with alwaysOnTop: the game takes the
  //                                  keyboard focus back whenever another
  //                                  program gets it (the hotkey turns both off)
  //   dxgi.disableWinKey = true      the Windows key (and Ctrl+Esc) does nothing
  //                                  while the game is in the foreground
  //   dxgi.disableAltTab = true      Alt+Tab and Alt+Esc do nothing while the
  //                                  game is in the foreground (the always on
  //                                  top hotkey turns both off and on, too)
  //   dxgi.highPriority = true       the game's process at high CPU priority
  //                                  and its GPU work at high GPU priority
  //                                  (process scheduling class and DXUP's
  //                                  D3D12 command queue)
  //   dxgi.directBackBuffer = false  the application draws into a copy of
  //                                  the back buffer that DXUP copies at
  //                                  Present (default: into the real buffer)
  //   dxgi.maxFrameLatency = 1       force the number of pre-rendered frames (1-16)
  //   dxgi.lowLatency = false        default true: less input lag, one
  //                                  pre-rendered frame, and a GPU-bound
  //                                  game's next frame is held back until
  //                                  shortly before the GPU needs it (see
  //                                  LatencyPacer); false: the application's
  //                                  frame latency (3 unless it sets one)
  //   dxgi.maxFrameRate = 225        frames per second at most (0: no limit)
  //   dxgi.frameLimiter = auto       how: auto (default) is latency, and smooth
  //                                  while the game's frames come unevenly
  //                                  (AutoLimiter); smooth holds the real Present
  //                                  back: the application runs a frame ahead,
  //                                  which evens out its long frames and costs
  //                                  a frame of latency; latency holds the start
  //                                  of the application's next frame back: as
  //                                  little input lag as possible, with its
  //                                  long frames showing in the frame times
  //   dxgi.startGuard = false        DXUP also runs when the last two starts of
  //                                  the game with it crashed (default: the next
  //                                  one is left to Windows' own Direct3D, see
  //                                  util_start_guard.h)
  //   dxgi.spoofVendor = nvidia      the application sees a GPU of this maker
  //                                  (nvidia, amd, intel): its name, ids and
  //                                  a driver version of that maker; DXUP
  //                                  still renders on the real one
  //   dxgi.customVendorId = 10de     the ids (hex) and name the application
  //   dxgi.customDeviceId = 2503     sees, over those of spoofVendor
  //   dxgi.customDeviceDesc = ...
  //   d3d12.recordThread = true      experimental: a second worker thread
  //                                  makes the calls on the Direct3D 12
  //                                  command list that the first prepares
  //                                  (about 4% slower on NVIDIA in DXUP's
  //                                  benchmarks, see CommandListRecorder)
  //   d3d12.submitThread = true      command lists reach the GPU queue on a
  //                                  thread of their own while DXUP's worker
  //                                  records the next (for games DXUP's
  //                                  worker thread limits; see SubmitQueue)
  //   d3d9.workerThread = false      Direct3D 8/9 draws are always translated
  //                                  on the game's render thread (true:
  //                                  always on a thread of their own, that
  //                                  one only records them; default: auto,
  //                                  so once its draws take long, see
  //                                  d3d9::Worker)
  //   d3d9.backend = d3d12           Direct3D 9 straight on DXUP's D3D12
  //                                  backend, without its d3d11.dll (see
  //                                  legacy_direct.h; default, back to
  //                                  d3d11.dll without a D3D12 device);
  //                                  d3d11: on its d3d11.dll; d3d12only: no
  //                                  way back (tests)
  //   d3d8.backend = d3d12           the same for Direct3D 8
  //   ddraw.backend = d3d12          the same for DirectDraw and Direct3D 7
  class Config {
  public:
    static const Config& get();

    // Parses the text of a configuration file.
    explicit Config(const std::string& text);

    // The value of key, or fallback when unset or not of that type.
    int32_t getInt(const char* key, int32_t fallback) const;
    float   getFloat(const char* key, float fallback) const;
    // true/false, yes/no, on/off or 1/0.
    bool    getBool(const char* key, bool fallback) const;
    // The value in lower case.
    std::string getString(const char* key, const char* fallback) const;
    // The value as written.
    std::string getText(const char* key, const char* fallback) const;

  private:
    const std::string* find(const char* key) const;

    std::vector<std::pair<std::string, std::string>> m_entries;
  };

  // Where DXUP is installed (DXUP_INSTALL_DIR, else the setup's registry
  // entry); empty when it is not.
  std::wstring dxupInstallFolder();

  // Draws that forced multisampling (msaaForce) renders multisampled.
  enum class MsaaScope : uint8_t { Geometry, All };

  // What the legacy core renders on: DXUP's d3d11.dll, or its D3D12 backend
  // directly (with or without the way back to d3d11.dll when there is no D3D12
  // device).
  enum class LegacyBackend : uint8_t { D3D11, D3D12, D3D12Only };

  // Where dxgi.maxFrameRate holds frames back.
  enum class FrameLimiterMode : uint8_t { Smooth, Latency, Auto };

  // dxgi.reflex: NVIDIA Reflex on the start of the application's frames.
  enum class ReflexMode : uint8_t { Off, On, Boost };

  // Pixel shaders that run per sample on multisampled targets.
  enum class SgssaaMode : uint8_t { Off, Full, Alpha };

  // The settings DXUP applies, with -1 meaning "as the application asks".
  struct UserOverrides {
    int32_t samplerAnisotropy = -1;
    int32_t syncInterval      = -1;
    int32_t maxFrameLatency   = -1;
    bool    lowLatency        = true;
    float   maxFrameRate      = 0.0f;
    FrameLimiterMode frameLimiter = FrameLimiterMode::Auto;
    // 0 when unset.
    int32_t msaaSamples       = 0;
    bool    msaaForce         = false;
    MsaaScope  msaaScope      = MsaaScope::Geometry;
    SgssaaMode sgssaa         = SgssaaMode::Off;
    // Pipelines compile on background threads; draws whose pipeline still compiles are skipped.
    bool    asyncShaders      = false;
    // Pipelines of earlier runs compile in the background once their shaders exist.
    bool    shaderPrecompile  = true;
    // Added to every sampler's LOD bias.
    float   samplerLodBias    = 0.0f;
    // The upscaler in place of the game's TAA: 0 off, 1 DLSS, 2 FSR, 3 XeSS
    // (upscale::Kind), its sharpening, and a further UE4 TAA shader hash.
    uint32_t upscaler         = 0;
    float    upscalerSharpness = 0.0f;
    uint64_t upscalerShader   = 0;
    // Multiplies the game's jitter, or DXUP's own with upscalerInject (diagnostics:
    // -1 flips an axis, 0 turns DXUP's jitter off).
    float    upscalerJitterScale[2] = { 1.0f, 1.0f };
    // The game's TAA pass found by its feedback (d3d11.upscalerAuto).
    bool     upscalerAuto     = false;
    // DXUP's own temporal anti-aliasing for games without (d3d11.upscalerInject).
    bool     upscalerInject   = false;
    // d3d11.upscalerQuality: 0 native (anti-aliasing at the game's size), 1-4
    // FidelityFX's quality, balanced, performance, ultra performance: the
    // scene is drawn smaller (d3d11_scene_scale.h; with the old key
    // d3d11.upscalerInject the swap chain's buffers, scaled up at Present).
    uint32_t upscalerQuality  = 0;
    // The profiles DXUP brings (Kena); false lets upscalerAuto find the pass
    // there too (diagnostics: d3d11.upscalerBuiltin).
    bool     upscalerBuiltin  = false;
    // Present scales a smaller back buffer up to the window (dxgi.upscale).
    bool     spatialUpscale   = false;
    float    spatialSharpness = 0.2f;
    // The share of the asked size the application's back buffers get (1: all).
    float    renderScale      = 1.0f;
    // dxgi.sharpen: RCAS at Present at the game's size (0: off).
    float    sharpen          = 0.0f;
    // dxgi.frameGeneration = fsr: FidelityFX frame generation from the
    // upscaler's inputs (framegen.h).
    bool     frameGeneration  = false;
    // = dlss: NVIDIA's DLSS frame generation (Streamline) instead, with this
    // many frames shown for each one drawn (2-6; 0: as many as the display
    // takes).
    bool     frameGenerationDlss = false;
    uint32_t frameGenerationFrames = 2;
    // dxgi.sdrGamma: the gamma an SDR game's picture is shown with while the
    // monitor runs in HDR (0: the sRGB curve, as Windows maps it).
    float    sdrGamma         = 0.0f;
    // Draws and dispatches of the same pipeline in a row write the same
    // unordered access views without barriers between them, as in NVIDIA's
    // and AMD's UAV overlap extensions that games use natively (d3d11.
    // relaxedUavBarriers; on by default for God of War).
    bool     relaxedUavBarriers = false;
    // Barrier batches that wait for nothing move to an earlier batch
    // (d3d12.barrierHoisting, see D3D12BackendContext).
    bool     barrierHoisting  = true;
    // The CS worker's calls on the command list are made by a thread of
    // their own (d3d12.recordThread, see CommandListRecorder).
    bool     recordThread     = false;
    // Command lists (and the other calls on the GPU queue) reach the queue
    // on a thread of their own; Present stays on the CS worker
    // (d3d12.submitThread, see SubmitQueue).
    bool     submitThread     = false;
    // Pixel shader writes no render target takes leave the shader, as
    // Direct3D 11 drivers compile it for the bound targets
    // (d3d12.pixelOutputMasks).
    bool     pixelOutputMasks = true;
    // Render targets get their memory when first written, as Direct3D 11
    // drivers do (d3d12.lazyTargets): -1 NVIDIA only, 0 off, 1 on.
    int32_t  lazyTargets      = -1;
    // Anisotropic filtering on AMD as its Direct3D 11 driver does it, with
    // fewer samples where they hardly show (d3d12.fastAnisotropy, see
    // d3d12_amd_sampler.h): -1 Direct3D 10 and 11 on RDNA 4, 0 off, 1 also
    // Direct3D 7-9 (whose driver filters fully) and older GPUs.
    int32_t  fastAnisotropy   = -1;
    // 0 times infinity or NaN in Direct3D 9 shaders (d3d9.floatEmulation;
    // Mirror's Edge has NaN in its data): -1 auto, 0 in the dot products
    // (as NVIDIA's and Intel's drivers; in pixel shaders only for draws whose
    // shaders read a NaN or infinite constant, see Shader::variant), mul and
    // mad IEEE (as Intel's; DXVK
    // too where the GPU has no such multiply: emulating it in mul and mad
    // nearly doubles what shaders cost to compile, see d3d9_shader_test
    // --compile-records), and rcp, rsq, log of 0 finite, so the shader makes
    // no infinities itself; 1 "strict", 0 also in mul and mad (as NVIDIA's
    // driver); 0 IEEE (NaN) everywhere.
    int32_t  d3d9FloatEmulation = -1;
    // A vertex with NaN depth (d3d9.nanDepth): -1 auto, as NVIDIA's driver
    // its primitive is not drawn, as Intel's it is drawn at depth 0; 0 not
    // drawn; 1 drawn at depth 0.
    int32_t  d3d9NanDepth = -1;
    // Direct3D 7-9 shaders straight to DXBC by DXUP (d3d9.shaderCompiler =
    // dxup, default), a fraction of a millisecond per shader, or as HLSL
    // through Microsoft's compiler (fxc: 20-120 ms per large shader, cached
    // on disk). Shaders DXUP's compiler does not handle take fxc either way.
    bool     d3d9DxupCompiler = true;
    // Direct3D 8/9 calls reach the legacy core on a thread of their own
    // (d3d9.workerThread, see d3d9::Worker).
    // -1: once a game draws so much that it pays (Device::considerWorker).
    int32_t  d3d9WorkerThread = -1;
    // What Direct3D 9, 8 and 7 run on (d3d9.backend, d3d8.backend, ddraw.backend).
    LegacyBackend d3d9Backend = LegacyBackend::D3D12;
    LegacyBackend d3d8Backend = LegacyBackend::D3D12;
    LegacyBackend ddrawBackend = LegacyBackend::D3D12;
    // Flip model applications draw into the real swap chain buffers, no
    // proxy copied at Present (dxgi.directBackBuffer).
    bool     directBackBuffer = true;
    // dxgi.alwaysOnTop: DXUP keeps the window of each swap chain the game
    // creates in windowed mode above the other windows; the global hotkey
    // dxgi.alwaysOnTopHotkey turns that off and on (util_topmost.h).
    bool     alwaysOnTop      = false;
    std::string alwaysOnTopHotkey = "ctrl+alt+t";
    // dxgi.alwaysOnTopFocus: on top and in the foreground, with the focus.
    bool     alwaysOnTopFocus = false;
    // dxgi.disableWinKey / dxgi.disableAltTab: a low-level keyboard hook of
    // DXUP swallows these keys while the game has the foreground.
    bool     disableWinKey    = false;
    bool     disableAltTab    = false;
    // dxgi.reflex, with an NVIDIA GPU.
    ReflexMode reflex        = ReflexMode::Off;
    // dxgi.hdr: SDR pictures as HDR10 while the monitor runs in HDR; its
    // white and peak in nits, 0 automatic.
    bool     hdr              = false;
    float    hdrPaperWhite    = 0.0f;
    float    hdrPeak          = 0.0f;
    // dxgi.startGuard: after two starts that crashed DXUP stays out.
    bool     startGuard       = true;
    // dxgi.highPriority: CPU and GPU priority high (D3D12BackendDevice).
    bool     highPriority     = false;
    // dxgi.menu / dxgi.menuKey: DXUP's in-game menu and the key that opens
    // it while the game has the foreground (util_menu.h).
    bool     menu             = true;
    std::string menuKey       = "home";
    // The GPU DXUP renders on, whatever the application asks for: part of
    // its name in lower case ("intel", "uhd", "rtx 4070"), or "warp" for
    // Microsoft's software renderer (dxgi.adapter). Empty: the
    // application's choice, else the first GPU.
    std::string adapter;
    // The GPU the application sees (dxgi.spoofVendor, dxgi.customVendorId,
    // dxgi.customDeviceId, dxgi.customDeviceDesc); 0 and empty keep the
    // real one's. Games choose paths, settings and workarounds by the maker,
    // and some refuse to start on one.
    uint32_t    spoofVendorId = 0;
    uint32_t    spoofDeviceId = 0;
    std::wstring spoofDescription;
    // The user mode driver version DXGI reports (CheckInterfaceSupport):
    // games read the maker's version number out of it. 0 keeps the real one.
    int64_t     spoofDriverVersion = 0;

    static UserOverrides fromConfig(const Config& config);
    static const UserOverrides& get();
  };

}
