#pragma once

// Settings changed while the game runs (DXUP's in-game menu, util_menu.h).
// One block per process in shared memory: every DXUP DLL compiles its own
// copy of this code and its own UserOverrides (dxgi.dll presents, d3d11.dll
// upscales), and all of them see the same values. A value not set in the
// block is the configuration's.

#include <atomic>
#include <cstdint>
#include <cstring>

namespace dxup {

  enum class LiveSetting : uint32_t {
    Upscaler = 0,          // d3d11.upscaler: 0 off, 1 DLSS, 2 FSR, 3 XeSS
    UpscalerSharpness,     // d3d11.upscalerSharpness
    UpscalerQuality,       // d3d11.upscalerQuality (at the next start)
    FrameGeneration,       // dxgi.frameGeneration: 0 off, 1 fsr
    Sharpen,               // dxgi.sharpen
    MaxFrameRate,          // dxgi.maxFrameRate
    FpsOverlay,            // the frame rate display
    Anisotropy,            // d3d11.samplerAnisotropy (at the next start)
    Hdr,                   // dxgi.hdr
    HdrPaperWhite,         // dxgi.hdrPaperWhite (0 automatic)
    HdrPeak,               // dxgi.hdrPeak (0 automatic)
    Count
  };

  // The shared block's name, with the process id: a new one for every layout,
  // DLLs of another release keep their own.
  constexpr char kLiveBlockName[] = "Local\\DXUP.Live3.%lu";

  struct LiveBlock {
    std::atomic<uint32_t> version;     // counts every change (menu and values)
    std::atomic<uint32_t> setMask;     // the settings the menu set
    std::atomic<uint32_t> values[uint32_t(LiveSetting::Count)];   // int32 or float bits
    // The menu: shown, the line chosen, a note ("saved") until a tick.
    std::atomic<uint32_t> menuOpen;
    std::atomic<int32_t>  cursor;
    std::atomic<uint32_t> note;
    std::atomic<uint64_t> noteUntil;
    // Which thread of which DLL reads the keys (one per process).
    std::atomic<uint32_t> inputOwner;
    // What can change now: frame generation runs (a FidelityFX swap chain),
    // Present has a picture to sharpen (not the game's own buffer).
    std::atomic<uint32_t> frameGenerationLive;
    std::atomic<uint32_t> sharpenLive;
    // What the upscaler does now (d3d11.dll writes, the menu shows): the
    // UpscalerMode, and of the last upscaled frame the draws drawn again for
    // the motion of moving objects, the scene's draws, render and output
    // size (width << 16 | height).
    std::atomic<uint32_t> upscalerMode;
    std::atomic<uint32_t> upscalerReplayed;
    std::atomic<uint32_t> upscalerSceneDraws;
    std::atomic<uint32_t> upscalerRender;
    std::atomic<uint32_t> upscalerOutput;
    // What does not run for want of its maker's files (1 << the upscaler's
    // number as in LiveSetting::Upscaler, kFrameGenerationBit), and, 16 bits
    // up, for another reason (this GPU does not have it).
    std::atomic<uint32_t> unavailable;
    // dxgi.frameLimiter = auto: the limiter at the start of the game's frame
    // holds them (else the one before the real Present).
    std::atomic<uint32_t> limiterLatency;
    // From the start of a frame to the picture out: median of the last, in us.
    std::atomic<uint32_t> frameLatencyUs;
    // The scene's size follows LiveSetting::UpscalerQuality at once.
    std::atomic<uint32_t> sceneScaleLive;
    // The start guard: 0 nothing yet, 1 this start is counted, 2 it went well.
    std::atomic<uint32_t> startState;
  };

  constexpr uint32_t kFrameGenerationBit = 1u << 8;

  enum class UpscalerMode : uint32_t {
    Off = 0,
    GameTaa,           // the game's TAA pass replaced
    LookingForScene,   // DXUP's own: finding the scene
    MeasuringCamera,   // DXUP's own: measuring the camera
    Own,               // DXUP's own temporal anti-aliasing runs
    LookingForTaa,     // looking for a TAA pass of the game's
    GameTaaKept,       // the game's TAA runs (DXUP cannot replace it: no depth input, no jitter found)
  };

  // The process's block (zeroed by Windows: nothing set); null when shared
  // memory is not available.
  // The block, made (or opened) on first use (util_menu.cpp).
  LiveBlock* liveBlockOpen();
  // Read on every draw (upscalerNow): inline, the pointer once per module.
  inline LiveBlock* liveBlock() {
    static LiveBlock* const block = liveBlockOpen();
    return block;
  }

  inline bool liveIsSet(LiveSetting setting) {
    LiveBlock* block = liveBlock();
    return block && (block->setMask.load(std::memory_order_acquire) & (1u << uint32_t(setting)));
  }

  inline int32_t liveInt(LiveSetting setting, int32_t configured) {
    LiveBlock* block = liveBlock();
    if (!block || !(block->setMask.load(std::memory_order_acquire) & (1u << uint32_t(setting))))
      return configured;
    return int32_t(block->values[uint32_t(setting)].load(std::memory_order_relaxed));
  }

  inline float liveFloat(LiveSetting setting, float configured) {
    LiveBlock* block = liveBlock();
    if (!block || !(block->setMask.load(std::memory_order_acquire) & (1u << uint32_t(setting))))
      return configured;
    const uint32_t bits = block->values[uint32_t(setting)].load(std::memory_order_relaxed);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  void liveSetInt(LiveSetting setting, int32_t value);
  void liveSetFloat(LiveSetting setting, float value);
  // Back to the configuration's values.
  void liveReset();

  // What Present can change now (see LiveBlock).
  inline void liveNoteFrameGeneration(bool running) {
    if (LiveBlock* block = liveBlock())
      block->frameGenerationLive.store(running ? 1u : 0u, std::memory_order_relaxed);
  }
  inline void liveNoteSharpen(bool possible) {
    if (LiveBlock* block = liveBlock())
      block->sharpenLive.store(possible ? 1u : 0u, std::memory_order_relaxed);
  }
  // An upscaler (bit: 1 << its number) or frame generation runs, or why not.
  inline void liveNoteAvailable(uint32_t bit, bool available, bool filesMissing) {
    if (LiveBlock* block = liveBlock()) {
      block->unavailable.fetch_and(~(bit | (bit << 16)), std::memory_order_relaxed);
      if (!available)
        block->unavailable.fetch_or(filesMissing ? bit : bit << 16, std::memory_order_relaxed);
    }
  }
  inline void liveNoteUpscalerMode(UpscalerMode mode) {
    if (LiveBlock* block = liveBlock())
      block->upscalerMode.store(uint32_t(mode), std::memory_order_relaxed);
  }
  inline void liveNoteUpscaledFrame(uint32_t replayed, uint32_t sceneDraws, uint32_t renderWidth, uint32_t renderHeight,
                                    uint32_t outputWidth, uint32_t outputHeight) {
    if (LiveBlock* block = liveBlock()) {
      block->upscalerReplayed.store(replayed, std::memory_order_relaxed);
      block->upscalerSceneDraws.store(sceneDraws, std::memory_order_relaxed);
      block->upscalerRender.store((renderWidth << 16) | (renderHeight & 0xffff), std::memory_order_relaxed);
      block->upscalerOutput.store((outputWidth << 16) | (outputHeight & 0xffff), std::memory_order_relaxed);
    }
  }

}
