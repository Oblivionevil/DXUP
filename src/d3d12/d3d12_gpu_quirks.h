#pragma once

// What a GPU's Direct3D 12 driver gets wrong, by vendor and device id.

#include <cstdint>

namespace dxup::d3d12 {

  // Whether 2D textures may lie in heaps with others (D3D12PlacedAllocator).
  struct TexturePlacement {
    bool textures2D = true;
    bool arrays2D = true;
  };

  // Intel's driver for Gen 9.5 (Kaby Lake to Comet Lake, Gemini Lake) and
  // Gen 11 (Ice Lake, Jasper Lake) leaves the color compression's state of
  // what lay in the heap's memory before: a texture placed there and filled by
  // copies shows wrong blocks of 128 bytes, 8x4 texels of 32 bits (red areas
  // behind Skyrim's dialogs, whose background is a 32x32 gradient). Chrome
  // gives its textures memory of their own there too (crbug.com/1237175), and
  // 2D arrays more than they ask for on Gen 12 (Tiger Lake to Raptor Lake),
  // whose older drivers name too small a size (crbug.com/dawn/949).
  inline TexturePlacement texturePlacement(uint32_t vendorId, uint32_t deviceId) {
    TexturePlacement placement;
    if (vendorId != 0x8086)
      return placement;
    switch (deviceId & 0xff00) {
      case 0x3100: case 0x3e00: case 0x5900: case 0x5a00: case 0x8700: case 0x9b00:   // Gen 9.5
      case 0x4500: case 0x4e00: case 0x8a00: case 0x9800:                             // Gen 11
        placement.textures2D = placement.arrays2D = false;
        break;
      case 0x4600: case 0x4900: case 0x4c00: case 0x9a00: case 0xa700:                // Gen 12
        placement.arrays2D = false;
        break;
      default:
        break;
    }
    return placement;
  }

}
