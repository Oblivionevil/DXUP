#pragma once

#include "d3d12_dxbc.h"

#include <cmath>

// Shaders of a scene drawn smaller than the application thinks
// (d3d11.upscalerQuality): the contents of its screen-sized targets fill only
// the top left, `scale` of their width and height. The shader stays in the
// application's full size - pixel positions, texture coordinates, thread ids,
// what it works out from them - and only where it meets a texture with such
// contents the coordinate is brought down to the part that holds them.
//
// That part is whole pixels (scaledExtent), and a texture's share of a side is
// what they are of it: for 135 rows at half the scale 67 of 135. So every edge
// lies between pixels: what a card makes of a viewport that ends within one
// (Windows' own rasterizer leaves it out) does not matter.
namespace dxup::d3d12::dxbc {

  struct ScaledTexture {
    uint32_t slot = 0;
    uint32_t width = 0, height = 0;      // its whole size
  };

  struct ScaledSpace {
    float scale = 1.0f;
    // A pixel shader drawn scaled: SV_Position is brought up to the full size,
    // that of its targets.
    bool  position = false;
    uint32_t targetWidth = 1, targetHeight = 1;
    // The sampler slots that read a border color beyond a texture's width and
    // height.
    uint32_t borderSamplers[2] = {};
    std::vector<ScaledTexture> reads;    // shader resources
    std::vector<ScaledTexture> stores;   // typed unordered access views
  };

  // How many pixels of a scaled texture's side hold its contents.
  inline uint32_t scaledExtent(uint32_t size, float scale) {
    const float scaled = std::ceil(float(size) * scale - 0.5f);
    return scaled > 1.0f ? uint32_t(scaled) : 1u;
  }

  // The same as a share of the side.
  inline float scaledShare(uint32_t size, float scale) {
    return float(scaledExtent(size, scale)) / float(size);
  }

  // Where an edge at `place` of the full size lies (viewports, scissors): one
  // between pixels stays one, and neighbours go on meeting there. What it lies
  // off the nearest one (a jitter to either side, Direct3D 9's half) is kept
  // in proportion.
  inline float scaledEdge(float place, uint32_t size, float scale) {
    const float share = scaledShare(size, scale), nearest = std::ceil(place - 0.5f);
    return std::ceil(nearest * share - 0.5f) + (place - nearest) * share;
  }

  // The constants of DXUP's passes that bring a texture's contents to the
  // whole of it (up) or into the part: what a pixel's place is multiplied by,
  // and the last texel to read.
  inline void scaledPassConstants(uint32_t width, uint32_t height, float scale, bool up, uint32_t out[4]) {
    const float factor[2] = { up ? scaledShare(width, scale) : 1.0f / scaledShare(width, scale),
                              up ? scaledShare(height, scale) : 1.0f / scaledShare(height, scale) };
    std::memcpy(out, factor, sizeof(factor));
    out[2] = (up ? scaledExtent(width, scale) : width) - 1;
    out[3] = (up ? scaledExtent(height, scale) : height) - 1;
  }

  namespace scale_detail {

    constexpr uint32_t kTemp = 0u, kInput = 1u, kSampler = 6u, kResource = 7u, kUav = 30u;

    inline uint32_t operandType(uint32_t token) { return (token >> 12) & 0xff; }

    // Copies an operand with reads of the position input as the temporary.
    inline uint32_t copyOperand(const uint32_t* t, uint32_t available, int32_t positionInput, uint32_t positionTemp,
                                std::vector<uint32_t>& out) {
      const uint32_t length = operandLength(t, available);
      if (!length)
        return 0;
      const uint32_t type = operandType(t[0]);
      if (type == 4 || type == 5) {
        out.insert(out.end(), t, t + length);
        return length;
      }
      uint32_t at = 1;
      bool extended = (t[0] >> 31) != 0;
      while (extended)
        extended = (t[at++] >> 31) != 0;
      const size_t first = out.size();
      out.insert(out.end(), t, t + at);
      const uint32_t dimensions = (t[0] >> 20) & 3;
      for (uint32_t i = 0; i < dimensions; i++) {
        const uint32_t representation = (t[0] >> (22 + 3 * i)) & 7;
        if (type == kInput && positionInput >= 0) {
          // Inputs indexed by a value may be the position.
          if (representation != 0 || dimensions != 1)
            return 0;
          if (t[at] == uint32_t(positionInput)) {
            out[first] &= ~(0xffu << 12);
            out.push_back(positionTemp);
            at++;
            continue;
          }
        }
        if (representation == 0 || representation == 3) {
          out.push_back(t[at++]);
        } else if (representation == 1 || representation == 4) {
          out.insert(out.end(), t + at, t + at + 2);
          at += 2;
        }
        if (representation >= 2 && representation <= 4) {
          const uint32_t relative = copyOperand(t + at, length - at, positionInput, positionTemp, out);
          if (!relative)
            return 0;
          at += relative;
        }
      }
      return length;
    }

    // Instructions on temporaries and immediate values.
    struct Emitter {
      std::vector<uint32_t>& out;
      size_t start = 0;

      void begin(uint32_t opcode) { start = out.size(); out.push_back(opcode); }
      void end() { out[start] |= uint32_t(out.size() - start) << 24; }
      void dst(uint32_t reg, uint32_t mask) { out.push_back(0x00100002u | (mask << 4)); out.push_back(reg); }
      // swizzle: two bits a component, x first.
      void src(uint32_t reg, uint32_t swizzle) { out.push_back(0x00100006u | (swizzle << 4)); out.push_back(reg); }
      void imm(float x, float y, float z = 0.0f, float w = 0.0f) {
        const float values[4] = { x, y, z, w };
        out.push_back(0x00004002u);
        for (float value : values) {
          uint32_t bits;
          std::memcpy(&bits, &value, 4);
          out.push_back(bits);
        }
      }
      void immInt(int32_t x, int32_t y, int32_t z = 0, int32_t w = 0) {
        out.push_back(0x00004002u);
        for (int32_t value : { x, y, z, w })
          out.push_back(uint32_t(value));
      }
    };

    constexpr uint32_t swizzle(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { return x | (y << 2) | (z << 4) | (w << 6); }
    constexpr uint32_t kXyzw = swizzle(0, 1, 2, 3), kXyxx = swizzle(0, 1, 0, 0), kXxxy = swizzle(0, 0, 0, 1),
                       kZzzw = swizzle(2, 2, 2, 3), kZzzz = swizzle(2, 2, 2, 2), kWwww = swizzle(3, 3, 3, 3);
  }

  // The code chunk with the space applied; false where it cannot be: another
  // kind of access to such a texture (atomics, multisampled or tiled reads),
  // hull shaders, shader model 5.1, interfaces.
  inline bool scaledSpaceCode(const uint8_t* data, uint32_t size, const ScaledSpace& space, std::vector<uint8_t>& out) {
    using namespace scale_detail;
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t programType = tokens[0] >> 16, major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || major < 4 || major > 5 || (major == 5 && minor > 0) || programType == 3)
      return false;

    // The declarations: temporaries, the position.
    uint32_t tempCount = 0, tempDeclarations = 0, positionMask = 0;
    int32_t positionInput = -1;
    for (size_t at = 2; at < tokens.size();) {
      const uint32_t opcode = tokens[at] & 0x7ff, length = instructionLength(tokens, at);
      if (!length || opcode == 0x78)
        return false;
      if (opcode == 0x68 && length >= 2) {
        tempCount = tokens[at + 1];
        tempDeclarations++;
      } else if (opcode == 0x64 && space.position && programType == 0 && length >= 4 && tokens[at + length - 1] == 1) {
        // dcl_input_ps_siv v#.mask, position
        if (((tokens[at + 1] >> 20) & 3) != 1 || ((tokens[at + 1] >> 22) & 7) != 0)
          return false;
        positionInput = int32_t(tokens[at + 2]);
        positionMask = (tokens[at + 1] >> 4) & 0xf;
      }
      at += length;
    }
    if (tempDeclarations > 1 || tempCount + 5 > 4096)
      return false;
    const uint32_t kCoord = tempCount, kWork = tempCount + 1, kMore = tempCount + 2, kPosition = tempCount + 3, kBeyond = tempCount + 4;
    const auto find = [](const std::vector<ScaledTexture>& list, uint32_t slot) -> const ScaledTexture* {
      for (const ScaledTexture& texture : list) {
        if (texture.slot == slot)
          return &texture;
      }
      return nullptr;
    };

    const float s = space.scale;
    std::vector<uint32_t> rewritten = { tokens[0], 0 };
    rewritten.reserve(tokens.size() + 256);
    Emitter e{ rewritten };
    bool tempsDeclared = false, started = false, changed = false;
    for (size_t at = 2; at < tokens.size();) {
      const uint32_t opcode = tokens[at] & 0x7ff, length = instructionLength(tokens, at);
      if (opcode == 0x68) {
        rewritten.push_back(tokens[at]);
        rewritten.push_back(tempCount + 5);
        tempsDeclared = true;
        at += length;
        continue;
      }
      if (isDeclaration(opcode)) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
        at += length;
        continue;
      }
      if (!tempsDeclared) {
        rewritten.push_back(0x68u | (2u << 24));
        rewritten.push_back(tempCount + 5);
        tempsDeclared = true;
      }
      if (!started) {
        started = true;
        if (positionInput >= 0 && positionMask) {
          // (Components the shader does not declare are not read.)
          uint32_t first = 0;
          while (!(positionMask & (1u << first)))
            first++;
          uint32_t components = 0;
          for (uint32_t c = 0; c < 4; c++)
            components |= ((positionMask & (1u << c)) ? c : first) << (2 * c);
          e.begin(0x38);   // mul
          e.dst(kPosition, positionMask);
          rewritten.push_back(0x00101006u | (components << 4));
          rewritten.push_back(uint32_t(positionInput));
          e.imm(1.0f / scaledShare(space.targetWidth, s), 1.0f / scaledShare(space.targetHeight, s), 1.0f, 1.0f);
          e.end();
        }
      }

      // The operands.
      uint32_t operandAt = uint32_t(at) + 1;
      bool extended = (tokens[at] >> 31) != 0;
      while (extended && operandAt < at + length)
        extended = (tokens[operandAt++] >> 31) != 0;
      const uint32_t end = uint32_t(at + length);
      uint32_t operands[16] = {}, sizes[16] = {}, count = 0;
      for (uint32_t i = operandAt; i < end;) {
        const uint32_t operandSize = operandLength(&tokens[i], end - i);
        if (!operandSize || count == 16)
          return false;
        operands[count] = i;
        sizes[count++] = operandSize;
        i += operandSize;
      }

      // What of them is a texture with scaled contents, and its coordinate.
      const ScaledTexture* texture = nullptr;
      uint32_t coordinate = ~0u, derivatives = ~0u, offsets = ~0u, sampler = ~0u;
      bool integer = false, store = false;
      const auto resourceAt = [&](uint32_t operand, uint32_t type, const std::vector<ScaledTexture>& list) -> const ScaledTexture* {
        if (operand >= count || operandType(tokens[operands[operand]]) != type || ((tokens[operands[operand]] >> 20) & 3) != 1
         || ((tokens[operands[operand]] >> 22) & 7) != 0)
          return nullptr;
        return find(list, tokens[operands[operand] + sizes[operand] - 1]);
      };
      switch (opcode) {
        case 0x45: case 0x46: case 0x47: case 0x48: case 0x4a:   // sample, sample_c, sample_c_lz, sample_l, sample_b
        case 0x6c: case 0x6d: case 0x7e:                         // lod, gather4, gather4_c
          texture = resourceAt(2, kResource, space.reads);
          coordinate = 1;
          sampler = 3;
          break;
        case 0x49:                                               // sample_d
          texture = resourceAt(2, kResource, space.reads);
          coordinate = 1;
          derivatives = 4;
          sampler = 3;
          break;
        case 0x7f: case 0x80:                                    // gather4_po, gather4_po_c
          texture = resourceAt(3, kResource, space.reads);
          coordinate = 1;
          offsets = 2;
          sampler = 4;
          break;
        case 0x2d:                                               // ld
          texture = resourceAt(2, kResource, space.reads);
          coordinate = 1;
          integer = true;
          break;
        case 0x3d:                                               // resinfo: the whole size
          break;
        case 0xa3:                                               // ld_uav_typed
          texture = resourceAt(2, kUav, space.stores);
          coordinate = 1;
          integer = true;
          break;
        case 0xa4:                                               // store_uav_typed
          texture = resourceAt(0, kUav, space.stores);
          coordinate = 1;
          integer = store = true;
          break;
        default:
          for (uint32_t i = 0; i < count; i++) {
            if (resourceAt(i, kResource, space.reads) || resourceAt(i, kUav, space.stores))
              return false;
          }
          break;
      }

      // A sampler that reads a border color beyond the texture (one indexed
      // by a value counts as such when any does).
      uint32_t border = 0;   // mask: x, y
      if (texture && sampler < count && operandType(tokens[operands[sampler]]) == kSampler) {
        const uint32_t token = tokens[operands[sampler]];
        const uint32_t slot = ((token >> 20) & 3) == 1 && ((token >> 22) & 7) == 0 ? tokens[operands[sampler] + sizes[sampler] - 1] : ~0u;
        for (uint32_t axis = 0; axis < 2; axis++) {
          if (slot < 32 ? ((space.borderSamplers[axis] >> slot) & 1) != 0 : space.borderSamplers[axis] != 0)
            border |= 1u << axis;
        }
      }

      // Offsets in the instruction (sample controls) are texels of the full
      // size: they go into the coordinate.
      uint32_t controls = 0;
      float offset[2] = {};
      for (uint32_t i = uint32_t(at) + 1; texture && i < operandAt; i++) {
        if ((tokens[i] & 0x3f) == 1) {
          controls = i;
          offset[0] = float(int32_t(tokens[i] << 19) >> 28);
          offset[1] = float(int32_t(tokens[i] << 15) >> 28);
        }
      }

      if (texture) {
        changed = true;
        const uint32_t width = scaledExtent(texture->width, s), height = scaledExtent(texture->height, s);
        const float shareX = scaledShare(texture->width, s), shareY = scaledShare(texture->height, s);
        constexpr float kLast = 0.5f + 1.0f / 128.0f;
        const auto copyOf = [&](uint32_t operand) {
          return copyOperand(&tokens[operands[operand]], sizes[operand], positionInput, kPosition, rewritten) != 0;
        };
        if (!integer) {
          // Up to just before the last texel's middle: filtering and gathering
          // take it and the one before it, none beyond.
          e.begin(0x32);   // mad
          e.dst(kCoord, 0xf);
          if (!copyOf(coordinate))
            return false;
          e.imm(shareX, shareY, 1.0f, 1.0f);
          e.imm(offset[0] * shareX / float(texture->width), offset[1] * shareY / float(texture->height));
          e.end();
          if (offsets != ~0u) {
            e.begin(0x2b); // itof
            e.dst(kWork, 0xf);
            if (!copyOf(offsets))
              return false;
            e.end();
            e.begin(0x32);
            e.dst(kCoord, 0x3);
            e.src(kWork, kXyxx);
            e.imm(shareX / float(texture->width), shareY / float(texture->height));
            e.src(kCoord, kXyxx);
            e.end();
            e.begin(0x36); // mov
            e.dst(kWork, 0xf);
            e.immInt(0, 0);
            e.end();
          }
          if (border) {
            e.begin(0x31); // lt
            e.dst(kBeyond, 0x3);
            e.imm(shareX, shareY);
            e.src(kCoord, kXyxx);
            e.end();
          }
          e.begin(0x33);   // min
          e.dst(kCoord, 0x3);
          e.src(kCoord, kXyxx);
          e.imm((float(width) - kLast) / float(texture->width), (float(height) - kLast) / float(texture->height));
          e.end();
          if (border) {
            e.begin(0x37); // movc: out of the texture, as it is before the first texel
            e.dst(kCoord, border);
            e.src(kBeyond, kXyxx);
            e.imm(2.0f, 2.0f);
            e.src(kCoord, kXyxx);
            e.end();
          }
          for (uint32_t i = 0; derivatives != ~0u && i < 2; i++) {
            e.begin(0x38);
            e.dst(i ? kMore : kWork, 0xf);
            if (!copyOf(derivatives + i))
              return false;
            e.imm(shareX, shareY, 1.0f, 1.0f);
            e.end();
          }
        } else {
          e.begin(0x36);   // mov
          e.dst(kCoord, 0xf);
          if (!copyOf(coordinate))
            return false;
          e.end();
          e.begin(0x2b);   // itof
          e.dst(kWork, 0x3);
          e.src(kCoord, kXyxx);
          e.end();
          e.begin(0x32);   // mad
          e.dst(kWork, 0x3);
          e.src(kWork, kXyxx);
          e.imm(shareX, shareY);
          e.imm((0.5f + offset[0]) * shareX, (0.5f + offset[1]) * shareY);
          e.end();
          e.begin(0x41);   // round_ni
          e.dst(kWork, 0x3);
          e.src(kWork, kXyxx);
          e.end();
          if (store) {
            // Of the full size's pixels that come to the same one only the one
            // it stands for (floor((x + 0.5) / share)) writes; the others
            // outside the texture, where writes are dropped, and so do those
            // beyond the full size (they stand for no texel of the part).
            e.begin(0x33);   // min
            e.dst(kWork, 0x3);
            e.src(kWork, kXyxx);
            e.imm(float(width - 1), float(height - 1));
            e.end();
            e.begin(0x32);
            e.dst(kWork, 0xc);
            e.src(kWork, kXxxy);
            e.imm(0.0f, 0.0f, 1.0f / shareX, 1.0f / shareY);
            e.imm(0.0f, 0.0f, 0.5f / shareX, 0.5f / shareY);
            e.end();
            e.begin(0x41);
            e.dst(kWork, 0xc);
            e.src(kWork, kZzzw);
            e.end();
            e.begin(0x2b);
            e.dst(kMore, 0x3);
            e.src(kCoord, kXyxx);
            e.end();
            e.begin(0x18);   // eq
            e.dst(kMore, 0x3);
            e.src(kMore, kXyxx);
            e.src(kWork, swizzle(2, 3, 2, 2));
            e.end();
            e.begin(0x01);   // and
            e.dst(kMore, 0x1);
            e.src(kMore, swizzle(0, 0, 0, 0));
            e.src(kMore, swizzle(1, 1, 1, 1));
            e.end();
          }
          e.begin(0x1b);   // ftoi
          e.dst(kCoord, 0x3);
          e.src(kWork, kXyxx);
          e.end();
          if (store) {
            e.begin(0x37);   // movc
            e.dst(kCoord, 0x3);
            e.src(kMore, swizzle(0, 0, 0, 0));
            e.src(kCoord, kXyxx);
            e.immInt(-1, -1);
            e.end();
          } else {
            e.begin(0x25);   // imin
            e.dst(kCoord, 0x3);
            e.src(kCoord, kXyxx);
            e.immInt(int32_t(width) - 1, int32_t(height) - 1);
            e.end();
          }
        }
      }

      const size_t start = rewritten.size();
      rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + operandAt);
      if (controls)
        rewritten[start + (controls - at)] &= ~(0xffu << 9);
      for (uint32_t i = 0; i < count; i++) {
        if (texture && i == coordinate)
          e.src(kCoord, kXyzw);
        else if (texture && i == offsets)
          e.src(kWork, kXyzw);
        else if (texture && derivatives != ~0u && (i == derivatives || i == derivatives + 1))
          e.src(i == derivatives ? kWork : kMore, kXyzw);
        else if (!copyOperand(&tokens[operands[i]], sizes[i], positionInput, kPosition, rewritten))
          return false;
      }
      const uint32_t newLength = uint32_t(rewritten.size() - start);
      if (newLength > 0x7f)
        return false;
      rewritten[start] = (rewritten[start] & ~(0x7fu << 24)) | (newLength << 24);
      at += length;
    }
    // Nothing to change: no code.
    if (!changed && !(positionInput >= 0 && positionMask)) {
      out.clear();
      return true;
    }
    rewritten[1] = uint32_t(rewritten.size());
    out.resize(rewritten.size() * 4);
    std::memcpy(out.data(), rewritten.data(), out.size());
    return true;
  }

  // True with an empty `out`: nothing in the shader needs to change.
  inline bool scaledSpace(const void* code, size_t size, const ScaledSpace& space, std::vector<uint8_t>& out) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode;
    out.clear();
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && scaledSpaceCode(codeData, codeSize, space, newCode)
        && (newCode.empty() || replaceChunk(code, size, codeType, newCode, out));
  }

}
