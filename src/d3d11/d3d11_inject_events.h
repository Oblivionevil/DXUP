#pragma once

// What a deferred context's draws and dispatches looked like to DXUP's
// upscaler (d3d11.upscaler): the immediate context runs its scene detection
// over them when the command list runs (ExecuteCommandList), as if they were
// its own, and decides then what each gets (jitter, capture, DXUP's passes).
// Each event has a marker in the list's backend commands at its place
// (D3D12BackendContext::deferredInjectMarker).

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace dxup {

  struct RecordedTextureUse {
    ID3D11Resource* resource = nullptr;
    DXGI_FORMAT     viewFormat = DXGI_FORMAT_UNKNOWN;
    UINT            width = 0, height = 0;
    UINT            slot = 0;
    bool            depth = false;
  };

  struct RecordedInjectEvent {
    enum class Kind : uint8_t { Draw, Dispatch, ClearDepth };
    Kind            kind = Kind::Draw;
    bool            depthEnable = false;
    bool            depthWrite = false;
    bool            blend = false;          // render target 0 blends
    bool            swapChainTarget = false;
    D3D11_COMPARISON_FUNC depthFunc = D3D11_COMPARISON_LESS;
    float           clearDepth = 0.0f;
    uint32_t        vertexCount = 0;        // draws: vertices or indices per instance
    uint64_t        hash = 0;               // pixel (else vertex) or compute shader
    ID3D11Resource* depth = nullptr;        // the depth target, the cleared depth
    ID3D11Resource* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11Resource* uav0 = nullptr;         // dispatches
    std::vector<ID3D11Resource*>    reads;  // pixel or compute shader resources
    // Full-screen draws and dispatches, for the search for a game's TAA.
    std::vector<RecordedTextureUse> srvUses, targetUses;
    // Vertex shader constants of the list's first scene-like draw binding
    // each slot (slot, bytes).
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> cameras;
  };

  struct RecordedInjectEvents {
    uint64_t                         serial = 0;
    std::vector<RecordedInjectEvent> events;
  };

}
