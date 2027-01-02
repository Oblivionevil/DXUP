#pragma once

// d3d11.upscalerQuality in games that size their rendering themselves: DXUP
// draws the scene into the top left part of the game's own targets, up to the
// place in the frame where the upscaler takes it (the game's TAA pass or the
// one DXUP found for its own), and the upscaler writes the whole picture.
//
// The game notices nothing. Its viewports and scissors are scaled, and its
// shaders go on in the full size, with what they read and write of such
// textures brought to the part that holds the contents (d3d12_dxbc_scale.h).
// Every texture knows whether its contents fill it or that part only
// (SceneContents). What has such contents spreads from the scene's depth: a
// draw with it bound, one that reads a scaled texture or goes on in one is
// drawn scaled when all its targets have the screen's shape (half its size
// too; never a swap chain's buffer). Shadow maps, look-up tables, smaller
// effect textures and interfaces drawn on their own stay as they are, and so
// do the smaller mips of a texture (pyramids of depths, of brightness). What cannot
// follow - a shader of a kind the rewriting does not know, a copy to the CPU,
// a part of a copy - gets the texture brought to its whole size first.

#include "d3d11_device.h"
#include "../d3d12/d3d12_dxbc_scale.h"

#include <array>
#include <map>
#include <memory>
#include <vector>

namespace dxup {

  class SceneScale {
  public:
    explicit SceneScale(float factor) : m_factor(factor) { }

    float factor() const { return m_factor; }
    // The frame is before the upscaler's place, and the scene known.
    bool drawing() const { return m_drawing; }
    // What the upscaler is made for: the scene's share of each side (0: all).
    float hint() const { return m_stopped || m_factor >= 1.0f ? 0.0f : m_factor; }
    // Another share (the in-game menu): drawn at once the upscaler is ready for it.
    void setFactor(float factor) {
      if (factor == m_factor)
        return;
      m_factor = factor;
      m_ran = m_told = false;
    }
    ID3D11Resource* depth() const { return m_depth; }

    // A texture of the scene's shape: its size or half of it, whose rounded
    // sides may be a pixel off. Smaller ones (bloom, exposure, depth of field)
    // cost little and stay whole: drawn smaller still they would blur.
    bool fits(const D3D11_TEXTURE2D_DESC& desc) const {
      if (!m_width || desc.SampleDesc.Count > 1 || desc.ArraySize > 1 || desc.Width > m_width || desc.Height > m_height
       || desc.Width < 16 || desc.Height < 16 || desc.Width * 3 < m_width)
        return false;
      const uint64_t a = uint64_t(desc.Width) * m_height, b = uint64_t(desc.Height) * m_width;
      return (a > b ? a - b : b - a) <= uint64_t(2) * (std::max)(m_width, m_height);
    }

    // Depth-tested draws: the depth buffer with most of them is the scene's.
    void noteDepth(ID3D11Resource* depth) {
      for (Used& used : m_used) {
        if (used.depth == depth || !used.depth) {
          used.depth = depth;
          used.draws++;
          return;
        }
      }
    }

    // The upscaler's place, its picture width x height; ready: it ran, on the
    // whole of it, in the last frames.
    void upscalerRan(UINT width, UINT height, bool ready) {
      m_ranWidth = width;
      m_ranHeight = height;
      m_ran = ready;
      m_drawing = false;
    }

    void stop(const char* why) {
      if (m_stopped)
        return;
      m_stopped = true;
      m_drawing = false;
      logMessage(LogLevel::Warn, "d3d11.upscalerQuality: the scene keeps its size (%s)", why);
    }

    void endFrame() {
      if (m_ran) {
        m_width = m_ranWidth;
        m_height = m_ranHeight;
        const Used* most = nullptr;
        for (const Used& used : m_used) {
          if (used.depth && (!most || used.draws > most->draws))
            most = &used;
        }
        m_depth = most ? most->depth : nullptr;
      }
      // (A depth buffer of another size than the picture's, or none.)
      m_withoutDepth = m_ran && !m_depth ? m_withoutDepth + 1 : 0;
      if (m_withoutDepth == 120)
        stop("no depth buffer of its size");
      const bool on = m_ran && !m_stopped && m_depth && m_factor < 1.0f;
      if (on && !m_told) {
        m_told = true;
        logMessage(LogLevel::Warn, "d3d11.upscalerQuality: the scene (%ux%u) drawn at %ux%u inside its targets", m_width, m_height,
          d3d12::dxbc::scaledExtent(m_width, m_factor), d3d12::dxbc::scaledExtent(m_height, m_factor));
      }
      m_drawing = on;
      m_ran = false;
      m_used = {};
    }

  private:
    struct Used {
      ID3D11Resource* depth = nullptr;   // compared only
      uint32_t        draws = 0;
    };

    float              m_factor;
    bool               m_drawing = false, m_stopped = false, m_ran = false, m_told = false;
    uint32_t           m_withoutDepth = 0;
    UINT               m_width = 0, m_height = 0, m_ranWidth = 0, m_ranHeight = 0;
    ID3D11Resource*    m_depth = nullptr;
    std::array<Used, 8> m_used = {};
  };

  // A shader rewritten for textures with scaled contents.
  struct ScaledShader {
    Rc<IBackendShader> shader;            // null: nothing to rewrite, or not possible
    ShaderIdentity     identity;
    Rc<IBackendPipeline> compute;
    bool               possible = true;
  };

  class ScaledShaderCache {
  public:
    const ScaledShader& find(D3D11Device* device, const IBackendShader& original, const d3d12::dxbc::ScaledSpace& space) {
      std::vector<uint32_t> key = { uint32_t(original.getBytecodeHash()), uint32_t(original.getBytecodeHash() >> 32),
        uint32_t(original.getBytecodeSize()), 0u, 0u };
      // (Most targets have the same share of both sides, whatever their size.)
      if (space.position) {
        const float shares[2] = { d3d12::dxbc::scaledShare(space.targetWidth, space.scale), d3d12::dxbc::scaledShare(space.targetHeight, space.scale) };
        std::memcpy(&key[3], shares, sizeof(shares));
      }
      for (const auto& read : space.reads)
        key.insert(key.end(), { read.slot, read.width, read.height });
      key.insert(key.end(), { ~0u, space.reads.empty() ? 0u : space.borderSamplers[0], space.reads.empty() ? 0u : space.borderSamplers[1] });
      for (const auto& store : space.stores)
        key.insert(key.end(), { store.slot, store.width, store.height });
      const auto known = m_shaders.find(key);
      if (known != m_shaders.end())
        return known->second;
      ScaledShader made;
      std::vector<uint8_t> code;
      if (!d3d12::dxbc::scaledSpace(original.getBytecode(), original.getBytecodeSize(), space, code)) {
        made.possible = false;
      } else if (!code.empty()) {
        ShaderDesc desc;
        desc.stage = original.getStage();
        desc.bytecode = code.data();
        desc.bytecodeSize = code.size();
        desc.rewrittenFrom = &original;
        made.shader = device->GetBackend()->createShader(desc);
        made.possible = made.shader != nullptr;
        made.identity = ShaderIdentity(made.shader.get());
        if (made.shader && desc.stage == ShaderStage::Compute) {
          ComputePipelineDesc pipeline = {};
          pipeline.csBytecode = made.shader->getBytecode();
          pipeline.csBytecodeSize = made.shader->getBytecodeSize();
          pipeline.csBytecodeHash = made.shader->getBytecodeHash();
          made.compute = device->GetBackend()->createComputePipeline(pipeline);
          made.possible = made.compute != nullptr;
        }
      }
      if (!made.possible) {
        static uint32_t told = 0;
        if (told++ < 16)
          logMessage(LogLevel::Warn, "d3d11.upscalerQuality: shader %016llx cannot be rewritten, its textures get their whole size",
            static_cast<unsigned long long>(original.getBytecodeHash()));
      }
      return m_shaders.emplace(std::move(key), std::move(made)).first->second;
    }

    // A compute shader's unordered access: which slots are typed 2D textures.
    uint64_t typedStores(const IBackendShader& shader) {
      const auto known = m_stores.find(shader.getBytecodeHash());
      if (known != m_stores.end())
        return known->second;
      uint8_t srv[128] = {}, uav[64] = {};
      uint16_t access[64] = {};
      uint64_t slots = 0;
      if (d3d12::dxbc::resourceDimensions(shader.getBytecode(), shader.getBytecodeSize(), srv, uav)
       && d3d12::dxbc::uavAccess(shader.getBytecode(), shader.getBytecodeSize(), access)) {
        for (uint32_t i = 0; i < 64; i++) {
          if (uav[i] == kTexture2D && access[i])
            slots |= 1ull << i;
        }
      }
      m_stores.emplace(shader.getBytecodeHash(), slots);
      return slots;
    }

  private:
    static constexpr uint8_t kTexture2D = 3;   // D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D

    std::map<std::vector<uint32_t>, ScaledShader> m_shaders;
    std::unordered_map<uint64_t, uint64_t>        m_stores;
  };

}
