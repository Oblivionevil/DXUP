#pragma once

// Minimal DXBC container access: shader signatures, rebuilding a container
// with a replaced chunk, and the container checksum the runtime verifies.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace dxup::d3d12::dxbc {

  constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
  }

  constexpr uint32_t kISGN = fourcc('I', 'S', 'G', 'N');
  constexpr uint32_t kISG1 = fourcc('I', 'S', 'G', '1');
  constexpr uint32_t kOSGN = fourcc('O', 'S', 'G', 'N');
  constexpr uint32_t kOSG1 = fourcc('O', 'S', 'G', '1');
  constexpr uint32_t kOSG5 = fourcc('O', 'S', 'G', '5');

  struct SignatureElement {
    std::string name;
    uint32_t    semanticIndex = 0;
    uint32_t    systemValue   = 0;
    uint32_t    componentType = 0;
    uint32_t    reg           = 0;
    uint8_t     mask          = 0;
    uint8_t     rwMask        = 0;
    uint32_t    stream        = 0;
    uint32_t    minPrecision  = 0;
  };

  struct Signature {
    uint32_t                      chunk = 0;
    std::vector<SignatureElement> elements;
  };

  inline uint32_t readU32(const uint8_t* p) {
    uint32_t value;
    std::memcpy(&value, p, 4);
    return value;
  }

  inline void writeU32(uint8_t* p, uint32_t value) {
    std::memcpy(p, &value, 4);
  }

  // Hash of bytecode, eight bytes a step (a byte-wise FNV costs about four
  // cycles a byte, and shaders are kilobytes).
  inline uint64_t wordHash(const void* code, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    uint64_t hash = 0x9e3779b97f4a7c15ull ^ (uint64_t(size) * 0xff51afd7ed558ccdull);
    size_t at = 0;
    for (; at + 8 <= size; at += 8) {
      uint64_t word;
      std::memcpy(&word, bytes + at, 8);
      hash = (hash ^ word) * 0x100000001b3ull;
      hash ^= hash >> 29;
    }
    uint64_t tail = 0;
    if (at < size)
      std::memcpy(&tail, bytes + at, size - at);
    hash = (hash ^ tail) * 0xc4ceb9fe1a85ec53ull;
    return hash ^ (hash >> 32);
  }

  // What identifies a container's contents: its checksum (bytes 4-19, the
  // MD5 the runtime verifies and DXUP's rewrites set again) with its size,
  // read instead of hashing kilobytes; containers without a checksum and
  // other bytecode are hashed.
  inline uint64_t contentHash(const void* code, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    if (bytes && size >= 32 && readU32(bytes) == fourcc('D', 'X', 'B', 'C')) {
      uint64_t digest[2];
      std::memcpy(digest, bytes + 4, 16);
      if (digest[0] | digest[1]) {
        const uint64_t hash = (digest[0] ^ (digest[1] * 0x9e3779b97f4a7c15ull)) ^ (uint64_t(size) * 0xff51afd7ed558ccdull);
        return hash ? hash : 1;
      }
    }
    const uint64_t hash = bytes && size ? wordHash(code, size) : 0;
    return hash ? hash : 1;
  }

  // Chunk data of the first chunk of one of the given types.
  inline bool findChunk(const void* code, size_t size, const uint32_t* types, size_t typeCount,
                        uint32_t& type, const uint8_t*& data, uint32_t& dataSize) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    if (!bytes || size < 32 || readU32(bytes) != fourcc('D', 'X', 'B', 'C'))
      return false;
    const uint32_t count = readU32(bytes + 28);
    if (32 + uint64_t(count) * 4 > size)
      return false;
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t offset = readU32(bytes + 32 + i * 4);
      if (uint64_t(offset) + 8 > size)
        return false;
      const uint32_t chunkType = readU32(bytes + offset);
      const uint32_t chunkSize = readU32(bytes + offset + 4);
      if (uint64_t(offset) + 8 + chunkSize > size)
        return false;
      for (size_t t = 0; t < typeCount; t++) {
        if (chunkType == types[t]) {
          type = chunkType;
          data = bytes + offset + 8;
          dataSize = chunkSize;
          return true;
        }
      }
    }
    return false;
  }

  // The program type of DXBC code (0 pixel, 1 vertex, 2 geometry, 3 hull,
  // 4 domain, 5 compute); -1 without readable code.
  inline int programType(const void* code, size_t size) {
    const uint32_t types[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t type = 0, dataSize = 0;
    const uint8_t* data = nullptr;
    if (!findChunk(code, size, types, 2, type, data, dataSize) || dataSize < 4)
      return -1;
    return int(readU32(data) >> 16);
  }

  inline uint32_t elementSize(uint32_t chunk) {
    return chunk == kISG1 || chunk == kOSG1 ? 32u : chunk == kOSG5 ? 28u : 24u;
  }

  // The input (vertex attributes, interpolants) or output signature.
  inline bool readSignature(const void* code, size_t size, bool output, Signature& signature) {
    const uint32_t inputs[] = { kISG1, kISGN };
    const uint32_t outputs[] = { kOSG1, kOSG5, kOSGN };
    uint32_t type = 0, dataSize = 0;
    const uint8_t* data = nullptr;
    if (!findChunk(code, size, output ? outputs : inputs, output ? 3 : 2, type, data, dataSize) || dataSize < 8)
      return false;
    const uint32_t count = readU32(data);
    const uint32_t first = readU32(data + 4);
    const uint32_t stride = elementSize(type);
    if (uint64_t(first) + uint64_t(count) * stride > dataSize)
      return false;
    signature.chunk = type;
    signature.elements.clear();
    for (uint32_t i = 0; i < count; i++) {
      const uint8_t* e = data + first + i * stride;
      const bool streamed = type != kISGN && type != kOSGN;
      SignatureElement element;
      const uint8_t* fields = streamed ? e + 4 : e;
      element.stream = streamed ? readU32(e) : 0;
      const uint32_t nameOffset = readU32(fields);
      element.semanticIndex = readU32(fields + 4);
      element.systemValue = readU32(fields + 8);
      element.componentType = readU32(fields + 12);
      element.reg = readU32(fields + 16);
      element.mask = fields[20];
      element.rwMask = fields[21];
      element.minPrecision = stride == 32 ? readU32(fields + 24) : 0;
      if (nameOffset >= dataSize)
        return false;
      const char* name = reinterpret_cast<const char*>(data + nameOffset);
      element.name.assign(name, strnlen(name, dataSize - nameOffset));
      signature.elements.push_back(std::move(element));
    }
    return true;
  }

  inline std::vector<uint8_t> writeSignature(const Signature& signature) {
    const uint32_t stride = elementSize(signature.chunk);
    const bool streamed = signature.chunk != kISGN && signature.chunk != kOSGN;
    const uint32_t count = uint32_t(signature.elements.size());
    std::vector<uint8_t> data(8 + size_t(count) * stride, 0);
    writeU32(data.data(), count);
    writeU32(data.data() + 4, 8);
    std::vector<std::pair<std::string, uint32_t>> names;
    for (uint32_t i = 0; i < count; i++) {
      const auto& element = signature.elements[i];
      uint32_t nameOffset = 0;
      for (const auto& entry : names) {
        if (entry.first == element.name)
          nameOffset = entry.second;
      }
      if (!nameOffset) {
        nameOffset = uint32_t(data.size());
        names.emplace_back(element.name, nameOffset);
        data.insert(data.end(), element.name.begin(), element.name.end());
        data.push_back(0);
      }
      uint8_t* e = data.data() + 8 + i * stride;
      uint8_t* fields = streamed ? e + 4 : e;
      if (streamed)
        writeU32(e, element.stream);
      writeU32(fields, nameOffset);
      writeU32(fields + 4, element.semanticIndex);
      writeU32(fields + 8, element.systemValue);
      writeU32(fields + 12, element.componentType);
      writeU32(fields + 16, element.reg);
      fields[20] = element.mask;
      fields[21] = element.rwMask;
      if (stride == 32)
        writeU32(fields + 24, element.minPrecision);
    }
    while (data.size() & 3)
      data.push_back(0xab);
    return data;
  }

  // The container checksum: MD5 over everything after the digest, with the
  // DXBC way of padding (bit count first in the last block).
  inline void computeChecksum(const uint8_t* data, uint32_t size, uint32_t digest[4]) {
    static const uint32_t K[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const uint32_t R[64] = {
      7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
      5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
      4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
      6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t state[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    auto transform = [&](const uint32_t* x) {
      uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
      for (uint32_t i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        const uint32_t sum = a + f + K[i] + x[g];
        a = d; d = c; c = b;
        b = b + ((sum << R[i]) | (sum >> (32 - R[i])));
      }
      state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    };
    uint32_t block[16];
    uint32_t offset = 0;
    for (; offset + 64 <= size; offset += 64) {
      std::memcpy(block, data + offset, 64);
      transform(block);
    }
    const uint32_t left = size - offset;
    uint8_t tail[128] = {};
    if (left < 56) {
      // Bit count, the rest of the data, 0x80, zeros, and (size << 1) | 1.
      writeU32(tail, size << 3);
      std::memcpy(tail + 4, data + offset, left);
      tail[4 + left] = 0x80;
      writeU32(tail + 60, (size << 1) | 1);
      std::memcpy(block, tail, 64);
      transform(block);
    } else {
      std::memcpy(tail, data + offset, left);
      tail[left] = 0x80;
      std::memcpy(block, tail, 64);
      transform(block);
      std::memset(tail, 0, sizeof(tail));
      writeU32(tail, size << 3);
      writeU32(tail + 60, (size << 1) | 1);
      std::memcpy(block, tail, 64);
      transform(block);
    }
    std::memcpy(digest, state, 16);
  }

  inline bool checksumMatches(const void* code, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    if (size < 32)
      return false;
    uint32_t digest[4];
    computeChecksum(bytes + 20, uint32_t(size - 20), digest);
    return std::memcmp(digest, bytes + 4, 16) == 0;
  }

  // Size and checksum of a container whose chunks are in place.
  inline void finishContainer(std::vector<uint8_t>& blob) {
    writeU32(blob.data() + 24, uint32_t(blob.size()));
    uint32_t digest[4];
    computeChecksum(blob.data() + 20, uint32_t(blob.size() - 20), digest);
    std::memcpy(blob.data() + 4, digest, 16);
  }

  struct ContainerChunk {
    uint32_t       type;
    const uint8_t* data;
    size_t         size;
  };

  // A container of the chunks, in their order.
  inline std::vector<uint8_t> writeContainer(const ContainerChunk* chunks, uint32_t count) {
    std::vector<uint8_t> blob(32 + size_t(count) * 4, 0);
    writeU32(blob.data(), fourcc('D', 'X', 'B', 'C'));
    writeU32(blob.data() + 20, 1);
    writeU32(blob.data() + 28, count);
    for (uint32_t i = 0; i < count; i++) {
      writeU32(blob.data() + 32 + i * 4, uint32_t(blob.size()));
      uint8_t header[8];
      writeU32(header, chunks[i].type);
      writeU32(header + 4, uint32_t(chunks[i].size));
      blob.insert(blob.end(), header, header + 8);
      blob.insert(blob.end(), chunks[i].data, chunks[i].data + chunks[i].size);
    }
    finishContainer(blob);
    return blob;
  }

  // Tokens of the instruction at `at` (custom data gives its length in the
  // next token); 0 when malformed or past the end.
  inline uint32_t instructionLength(const std::vector<uint32_t>& tokens, size_t at) {
    uint32_t length = (tokens[at] >> 24) & 0x7f;
    if ((tokens[at] & 0x7ff) == 0x35)
      length = at + 1 < tokens.size() ? tokens[at + 1] : 0;
    return length <= tokens.size() - at ? length : 0;
  }

  inline bool isDeclaration(uint32_t opcode) {
    // dcl_resource .. dcl_global_flags, the D3D11 declarations, and
    // dcl_gs_instance_count; custom data holds immediate constant buffers.
    return (opcode >= 0x58 && opcode <= 0x6a) || (opcode >= 0x8f && opcode <= 0xa2) || opcode == 0xce || opcode == 0x35;
  }

  // hs_decls and the hull shader phase markers: a hull shader's global
  // declarations (resources among them) follow hs_decls.
  inline bool isHullShaderSection(uint32_t opcode) {
    return opcode >= 0x71 && opcode <= 0x74;
  }

  // Code chunk tokens with outputs added that the shader sets to (0, 0, 0, 1)
  // before anything else: declarations after the existing ones, moves first.
  inline bool addConstantOutputCode(const uint8_t* data, uint32_t size, const std::vector<SignatureElement>& outputs,
                                    std::vector<uint8_t>& out) {
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    if (tokens[1] != tokens.size())
      return false;
    size_t insert = 2;
    while (insert < tokens.size()) {
      const uint32_t opcode = tokens[insert] & 0x7ff;
      const uint32_t length = instructionLength(tokens, insert);
      if (!length)
        return false;
      if (!isDeclaration(opcode))
        break;
      insert += length;
    }
    std::vector<uint32_t> added;
    for (const auto& output : outputs) {
      const uint32_t operand = 2u | (uint32_t(output.mask & 0xf) << 4) | (2u << 12) | (1u << 20);
      added.insert(added.end(), { 0x65u | (3u << 24), operand, output.reg });
    }
    for (const auto& output : outputs) {
      const uint32_t operand = 2u | (uint32_t(output.mask & 0xf) << 4) | (2u << 12) | (1u << 20);
      const uint32_t one = output.componentType == 3 ? 0x3f800000u : 1u;
      added.insert(added.end(), { 0x36u | (8u << 24), operand, output.reg, 2u | (4u << 12), 0u, 0u, 0u, one });
    }
    tokens.insert(tokens.begin() + insert, added.begin(), added.end());
    tokens[1] = uint32_t(tokens.size());
    out.resize(tokens.size() * 4);
    std::memcpy(out.data(), tokens.data(), out.size());
    return true;
  }

  // Code chunk tokens of a pixel shader that interpolates its inputs at each
  // sample instead of the pixel center or centroid, which makes it run once
  // per sample. False when nothing is interpolated: such a shader computes
  // the same for every sample of a pixel.
  inline bool sampleFrequencyCode(const uint8_t* data, uint32_t size, std::vector<uint8_t>& out) {
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t version = tokens[0];
    const uint32_t programType = version >> 16;
    const uint32_t major = (version >> 4) & 0xf;
    const uint32_t minor = version & 0xf;
    if (tokens[1] != tokens.size() || programType != 0 || major < 4)
      return false;
    bool changed = false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (!isDeclaration(opcode))
        break;
      // dcl_input_ps and dcl_input_ps_siv hold the interpolation mode in
      // bits 11-14: linear and centroid become sample, with or without
      // perspective.
      if (opcode == 0x62 || opcode == 0x64) {
        const uint32_t mode = (tokens[at] >> 11) & 0xf;
        uint32_t sampleMode = mode;
        if (mode == 2 || mode == 3)
          sampleMode = 6;
        else if (mode == 4 || mode == 5)
          sampleMode = 7;
        if (sampleMode != mode) {
          tokens[at] = (tokens[at] & ~(0xfu << 11)) | (sampleMode << 11);
          changed = true;
        }
      }
      at += length;
    }
    if (!changed)
      return false;
    // Sample interpolation came with shader model 4.1.
    if (major == 4 && minor == 0)
      tokens[0] = (version & ~0xfu) | 1u;
    out.resize(tokens.size() * 4);
    std::memcpy(out.data(), tokens.data(), out.size());
    return true;
  }

  // The container with the first chunk of the given type replaced.
  inline bool replaceChunk(const void* code, size_t size, uint32_t type, const std::vector<uint8_t>& chunkData,
                           std::vector<uint8_t>& out) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    if (!bytes || size < 32 || readU32(bytes) != fourcc('D', 'X', 'B', 'C'))
      return false;
    const uint32_t count = readU32(bytes + 28);
    if (32 + uint64_t(count) * 4 > size)
      return false;
    out.assign(bytes, bytes + 32 + size_t(count) * 4);
    bool replaced = false;
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t offset = readU32(bytes + 32 + i * 4);
      if (uint64_t(offset) + 8 > size)
        return false;
      const uint32_t chunkType = readU32(bytes + offset);
      const uint32_t chunkSize = readU32(bytes + offset + 4);
      if (uint64_t(offset) + 8 + chunkSize > size)
        return false;
      writeU32(out.data() + 32 + i * 4, uint32_t(out.size()));
      if (chunkType == type && !replaced) {
        uint8_t header[8];
        writeU32(header, chunkType);
        writeU32(header + 4, uint32_t(chunkData.size()));
        out.insert(out.end(), header, header + 8);
        out.insert(out.end(), chunkData.begin(), chunkData.end());
        replaced = true;
      } else {
        out.insert(out.end(), bytes + offset, bytes + offset + 8 + chunkSize);
      }
    }
    if (!replaced)
      return false;
    finishContainer(out);
    return true;
  }

  // What a pixel shader's code does (PixelShaderTraits bits): whether it
  // interpolates inputs other than the pixel position, discards pixels,
  // writes unordered access views or reads the coverage mask.
  inline uint32_t pixelShaderTraitsCode(const uint8_t* data, uint32_t size) {
    if (size < 8 || (size & 3))
      return 0;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    if (tokens[1] != tokens.size() || (tokens[0] >> 16) != 0)
      return 0;
    uint32_t traits = 0;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return traits;
      const uint32_t mode = (tokens[at] >> 11) & 0xf;
      const bool interpolated = mode >= 2 && mode <= 5;
      // dcl_input_ps; dcl_input_ps_siv names its system value last, 1 is
      // the position.
      if ((opcode == 0x62 && interpolated) || (opcode == 0x64 && interpolated && tokens[at + length - 1] != 1))
        traits |= 1u;
      else if (opcode == 0x0d)
        traits |= 2u;
      else if (opcode >= 0x9c && opcode <= 0x9e)
        traits |= 4u;
      // dcl_input of the input coverage mask (operand type 0x23).
      else if (opcode == 0x5f && length > 1 && ((tokens[at + 1] >> 12) & 0xff) == 0x23)
        traits |= 8u;
      at += length;
    }
    return traits;
  }

  // The shader resource registers (t#) a shader declares, as a bit mask of
  // 128 slots. False when the code cannot tell (shader model 5.1 ranges).
  inline bool shaderResourceSlotsCode(const uint8_t* data, uint32_t size, uint64_t mask[2]) {
    mask[0] = mask[1] = 0;
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    if (tokens[1] != tokens.size())
      return false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (!isDeclaration(opcode) && !isHullShaderSection(opcode))
        break;
      // dcl_resource, dcl_resource_raw, dcl_resource_structured: a resource
      // operand with a one-dimensional immediate index.
      if (opcode == 0x58 || opcode == 0xa1 || opcode == 0xa2) {
        if (length < 3)
          return false;
        const uint32_t operand = tokens[at + 1];
        const uint32_t indexDimension = (operand >> 20) & 3;
        const uint32_t indexRepresentation = (operand >> 22) & 7;
        if (indexDimension != 1 || indexRepresentation != 0)
          return false;
        const uint32_t slot = tokens[at + 2];
        if (slot >= 128)
          return false;
        mask[slot >> 6] |= 1ull << (slot & 63);
      }
      at += length;
    }
    return true;
  }

  // The resource dimension (D3D10_SB_RESOURCE_DIMENSION: 1 buffer .. 10 cube
  // array, 11 raw, 12 structured) each shader resource (t#) and unordered
  // access view (u#) register is declared with; 0 where none is declared.
  inline bool resourceDimensionsCode(const uint8_t* data, uint32_t size, uint8_t srv[128], uint8_t uav[64]) {
    std::memset(srv, 0, 128);
    std::memset(uav, 0, 64);
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    if (tokens[1] != tokens.size())
      return false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (!isDeclaration(opcode) && !isHullShaderSection(opcode))
        break;
      // dcl_resource(_raw, _structured), dcl_uav_typed(_raw, _structured):
      // a register operand with a one-dimensional immediate index.
      const bool isSrv = opcode == 0x58 || opcode == 0xa1 || opcode == 0xa2;
      const bool isUav = opcode >= 0x9c && opcode <= 0x9e;
      if ((isSrv || isUav) && length >= 3) {
        const uint32_t operand = tokens[at + 1];
        if (((operand >> 20) & 3) == 1 && ((operand >> 22) & 7) == 0) {
          const uint32_t slot = tokens[at + 2];
          const uint8_t dimension = opcode == 0xa1 || opcode == 0x9d ? 11
                                  : opcode == 0xa2 || opcode == 0x9e ? 12
                                  : uint8_t((tokens[at] >> 11) & 0x1f);
          if (isSrv && slot < 128)
            srv[slot] = dimension;
          else if (isUav && slot < 64)
            uav[slot] = dimension;
        }
      }
      at += length;
    }
    return true;
  }

  // How a shader accesses each unordered access view register (u#), as
  // UavAccess bits: loads, stores, and atomic operations without a return
  // value by kind. Draws or dispatches whose accesses to a view all use the
  // same one of those atomic operations give the same result in any order.
  enum UavAccess : uint16_t {
    kUavRead = 1u << 0,
    kUavWrite = 1u << 1,
    kUavAtomicAnd = 1u << 2,
    kUavAtomicOr = 1u << 3,
    kUavAtomicXor = 1u << 4,
    kUavAtomicAdd = 1u << 5,
    kUavAtomicIMax = 1u << 6,
    kUavAtomicIMin = 1u << 7,
    kUavAtomicUMax = 1u << 8,
    kUavAtomicUMin = 1u << 9,
    kUavReadWrite = kUavRead | kUavWrite,
  };

  // The tokens one operand takes, or 0 when they run past the end.
  inline uint32_t operandLength(const uint32_t* tokens, uint32_t available) {
    if (!available)
      return 0;
    const uint32_t operand = tokens[0];
    uint32_t at = 1;
    // Extended operand tokens (modifiers, minimum precision) chain.
    bool extended = (operand >> 31) != 0;
    while (extended) {
      if (at >= available)
        return 0;
      extended = (tokens[at++] >> 31) != 0;
    }
    const uint32_t type = (operand >> 12) & 0xff;
    const uint32_t components = operand & 3;
    if (type == 4 || type == 5) {
      // Immediate values: one, or four 32-bit (two 64-bit) components.
      uint32_t count = components == 1 ? (type == 5 ? 2u : 1u) : components == 2 ? 4u : 0u;
      at += count;
      return at <= available ? at : 0;
    }
    const uint32_t indexDimension = (operand >> 20) & 3;
    for (uint32_t index = 0; index < indexDimension; index++) {
      const uint32_t representation = (operand >> (22 + 3 * index)) & 7;
      if (representation == 0 || representation == 3)
        at += 1;
      else if (representation == 1 || representation == 4)
        at += 2;
      else if (representation != 2)
        return 0;
      if (representation >= 2 && representation <= 4) {
        if (at >= available)
          return 0;
        const uint32_t relative = operandLength(tokens + at, available - at);
        if (!relative)
          return 0;
        at += relative;
      }
      if (at > available)
        return 0;
    }
    return at;
  }

  inline uint16_t uavAccessOfOpcode(uint32_t opcode) {
    switch (opcode) {
      case 0x3d: // resinfo
      case 0x79: // bufinfo
        return 0;
      case 0xa3: // ld_uav_typed
      case 0xa5: // ld_raw
      case 0xa7: // ld_structured
        return kUavRead;
      case 0xa4: // store_uav_typed
      case 0xa6: // store_raw
      case 0xa8: // store_structured
        return kUavWrite;
      case 0xa9: return kUavAtomicAnd;
      case 0xaa: return kUavAtomicOr;
      case 0xab: return kUavAtomicXor;
      case 0xad: return kUavAtomicAdd;
      case 0xae: return kUavAtomicIMax;
      case 0xaf: return kUavAtomicIMin;
      case 0xb0: return kUavAtomicUMax;
      case 0xb1: return kUavAtomicUMin;
      default:
        // atomic_cmp_store, the atomics returning values, counters and
        // anything else depend on the order.
        return kUavReadWrite;
    }
  }

  // False when the code cannot tell (shader model 5.1 ranges, unknown
  // encodings): callers then assume every declared view is read and written.
  inline bool uavAccessCode(const uint8_t* data, uint32_t size, uint16_t access[64]) {
    std::memset(access, 0, 64 * sizeof(uint16_t));
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || major > 5 || (major == 5 && minor > 0))
      return false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      // fcall carries a function table index before its operand.
      if (opcode == 0x78)
        return false;
      if (!isDeclaration(opcode)) {
        // Extended opcode tokens chain; the operands follow.
        uint32_t operandAt = uint32_t(at) + 1;
        bool extended = (tokens[at] >> 31) != 0;
        while (extended && operandAt < at + length)
          extended = (tokens[operandAt++] >> 31) != 0;
        const uint32_t end = uint32_t(at + length);
        while (operandAt < end) {
          const uint32_t operandSize = operandLength(&tokens[operandAt], end - operandAt);
          if (!operandSize)
            return false;
          const uint32_t operand = tokens[operandAt];
          if (((operand >> 12) & 0xff) == 0x1e) {
            // u# with a one-dimensional immediate index.
            uint32_t tokenAt = operandAt + 1;
            bool extendedOperand = (operand >> 31) != 0;
            while (extendedOperand && tokenAt < end)
              extendedOperand = (tokens[tokenAt++] >> 31) != 0;
            if (((operand >> 20) & 3) != 1 || ((operand >> 22) & 7) != 0 || tokenAt >= end || tokens[tokenAt] >= 64)
              return false;
            access[tokens[tokenAt]] |= uavAccessOfOpcode(opcode);
          }
          operandAt += operandSize;
        }
      }
      at += length;
    }
    return true;
  }

  inline bool uavAccess(const void* code, size_t size, uint16_t access[64]) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && uavAccessCode(codeData, codeSize, access);
  }

  // One past the highest constant buffer (cb#), shader resource (t#),
  // sampler (s#) and unordered access view (u#) register the code declares,
  // for code whose reflection data was stripped (Unreal Engine 4 ships its
  // shaders so). False for shader model 5.1 ranges and unknown encodings.
  inline bool declaredSlotCountsCode(const uint8_t* data, uint32_t size, uint32_t& cbv, uint32_t& srv,
                                     uint32_t& sampler, uint32_t& uav) {
    cbv = srv = sampler = uav = 0;
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || major > 5 || (major == 5 && minor > 0))
      return false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      // dcl_resource(_raw, _structured), dcl_constantbuffer, dcl_sampler,
      // dcl_uav_typed(_raw, _structured): the register's slot is the first
      // immediate index of the operand (constant buffers add their size).
      uint32_t* count = opcode == 0x58 || opcode == 0xa1 || opcode == 0xa2 ? &srv
                      : opcode == 0x59 ? &cbv
                      : opcode == 0x5a ? &sampler
                      : opcode >= 0x9c && opcode <= 0x9e ? &uav : nullptr;
      if (count) {
        if (length < 3)
          return false;
        const uint32_t operand = tokens[at + 1];
        const uint32_t dimension = (operand >> 20) & 3;
        if ((operand >> 31) || dimension != (opcode == 0x59 ? 2u : 1u) || ((operand >> 22) & 7) != 0)
          return false;
        const uint32_t slot = tokens[at + 2];
        if (slot >= 128)
          return false;
        *count = (std::max)(*count, slot + 1);
      }
      at += length;
    }
    return true;
  }

  inline bool declaredSlotCounts(const void* code, size_t size, uint32_t& cbv, uint32_t& srv,
                                 uint32_t& sampler, uint32_t& uav) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && declaredSlotCountsCode(codeData, codeSize, cbv, srv, sampler, uav);
  }

  inline bool resourceDimensions(const void* code, size_t size, uint8_t srv[128], uint8_t uav[64]) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && resourceDimensionsCode(codeData, codeSize, srv, uav);
  }

  inline bool shaderResourceSlots(const void* code, size_t size, uint64_t mask[2]) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && shaderResourceSlotsCode(codeData, codeSize, mask);
  }

  inline uint32_t pixelShaderTraits(const void* code, size_t size) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
      ? pixelShaderTraitsCode(codeData, codeSize) : 0u;
  }

  // A pixel shader that runs once per sample (see sampleFrequencyCode).
  inline bool makeSampleFrequency(const void* code, size_t size, std::vector<uint8_t>& out) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && sampleFrequencyCode(codeData, codeSize, newCode)
        && replaceChunk(code, size, codeType, newCode, out);
  }

  // ---- Shader outputs nothing takes ----

  // Code chunk tokens of a pixel or vertex shader whose writes to o#
  // keep only the components in masks[register] (registers from maskCount
  // on stay whole); an instruction left writing nothing becomes nops.
  // Direct3D 11 drivers compile a shader for what the pipeline uses and drop
  // the work behind the rest: a float4 into an R8 target (the texture reads
  // behind green, blue and alpha), a color without a target, vertex outputs
  // the pixel shader does not read. NVIDIA's Direct3D 12 compiler keeps it.
  // False when nothing changes or the code is not understood.
  inline bool maskOutputWritesCode(const uint8_t* data, uint32_t size, const uint8_t* masks, uint32_t maskCount,
                                   std::vector<uint8_t>& out) {
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t programType = tokens[0] >> 16, major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || programType > 1 || major < 4 || major > 5 || (major == 5 && minor > 0))
      return false;
    bool changed = false;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      // fcall carries a function table index before its operand.
      if (opcode == 0x78)
        return false;
      if (!isDeclaration(opcode)) {
        uint32_t operandAt = uint32_t(at) + 1;
        bool extended = (tokens[at] >> 31) != 0;
        while (extended && operandAt < at + length)
          extended = (tokens[operandAt++] >> 31) != 0;
        const uint32_t end = uint32_t(at + length);
        // imul, udiv, sincos, umul, uaddc, usubb and swapc have two
        // destinations; the immediate atomics write a UAV besides theirs.
        // Double precision operations map components in pairs (a mask of
        // their own changes what goes where) and the *_FEEDBACK loads and
        // samples write a status besides: they stay whole.
        const bool keepWhole = (opcode >= 0xbf && opcode <= 0xca) || (opcode >= 0xd2 && opcode <= 0xd9)
          || (opcode >= 0xdb && opcode <= 0xec);
        const bool keepInstruction = keepWhole || opcode == 0x26 || opcode == 0x4d || opcode == 0x4e || opcode == 0x51
          || opcode == 0x84 || opcode == 0x85 || opcode == 0x8e || (opcode >= 0xb2 && opcode <= 0xbd);
        bool writesNothing = false;
        while (operandAt < end) {
          const uint32_t operandSize = operandLength(&tokens[operandAt], end - operandAt);
          if (!operandSize)
            return false;
          uint32_t& operand = tokens[operandAt];
          // o# (pixel and vertex shaders read no output: every one is a
          // destination).
          if (((operand >> 12) & 0xff) == 2) {
            uint32_t indexAt = operandAt + 1;
            bool extendedOperand = (operand >> 31) != 0;
            while (extendedOperand && indexAt < end)
              extendedOperand = (tokens[indexAt++] >> 31) != 0;
            // One immediate index, four components selected by a mask.
            if (((operand >> 20) & 3) != 1 || ((operand >> 22) & 7) != 0 || indexAt >= end
             || (operand & 3) != 2 || ((operand >> 2) & 3) != 0)
              return false;
            const uint32_t reg = tokens[indexAt];
            const uint32_t mask = (operand >> 4) & 0xf;
            const uint32_t kept = reg < maskCount && !keepWhole ? mask & masks[reg] : mask;
            if (kept != mask) {
              if (kept) {
                operand = (operand & ~(0xfu << 4)) | (kept << 4);
                changed = true;
              } else if (!keepInstruction) {
                writesNothing = true;
              }
            }
          }
          operandAt += operandSize;
        }
        if (writesNothing) {
          for (size_t i = at; i < at + length; i++)
            tokens[i] = 0x3au | (1u << 24);
          changed = true;
        }
      }
      at += length;
    }
    if (!changed)
      return false;
    out.resize(tokens.size() * 4);
    std::memcpy(out.data(), tokens.data(), out.size());
    return true;
  }

  inline bool maskOutputWrites(const void* code, size_t size, const uint8_t* masks, uint32_t maskCount,
                               std::vector<uint8_t>& out) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && maskOutputWritesCode(codeData, codeSize, masks, maskCount, newCode)
        && replaceChunk(code, size, codeType, newCode, out);
  }

  // The components of a vertex shader's output registers (32) the next
  // stage takes: system values (position, clip and cull distances, render
  // target and viewport index) and the elements the pixel shader reads by
  // semantic (none without one). Registers outside the signature stay whole.
  // False when every output is taken or a signature cannot be read.
  inline bool vertexOutputMasks(const void* vs, size_t vsSize, const void* ps, size_t psSize, uint8_t masks[32]) {
    Signature outputs, inputs;
    if (!readSignature(vs, vsSize, true, outputs) || (ps && !readSignature(ps, psSize, false, inputs)))
      return false;
    for (uint32_t i = 0; i < 32; i++)
      masks[i] = 0xf;
    for (const auto& element : outputs.elements) {
      if (element.reg < 32)
        masks[element.reg] = 0;
    }
    bool dropped = false;
    for (const auto& element : outputs.elements) {
      if (element.reg >= 32 || element.stream)
        continue;
      bool taken = element.systemValue != 0;
      for (size_t i = 0; i < inputs.elements.size() && !taken; i++) {
        const auto& input = inputs.elements[i];
        taken = input.rwMask && input.semanticIndex == element.semanticIndex
          && _stricmp(input.name.c_str(), element.name.c_str()) == 0;
      }
      if (taken)
        masks[element.reg] |= element.mask;
      else
        dropped = true;
    }
    return dropped;
  }

  // A vertex shader that also writes (0, 0, 0, 1) to the given outputs, as
  // D3D11 gives a pixel shader for registers nothing writes.
  inline bool addConstantOutputs(const void* code, size_t size, const std::vector<SignatureElement>& outputs,
                                 std::vector<uint8_t>& out) {
    Signature signature;
    if (outputs.empty() || !readSignature(code, size, true, signature))
      return false;
    for (const auto& output : outputs) {
      size_t at = 0;
      while (at < signature.elements.size() && signature.elements[at].reg <= output.reg)
        at++;
      signature.elements.insert(signature.elements.begin() + at, output);
    }
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode, withSignature;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && addConstantOutputCode(codeData, codeSize, outputs, newCode)
        && replaceChunk(code, size, signature.chunk, writeSignature(signature), withSignature)
        && replaceChunk(withSignature.data(), withSignature.size(), codeType, newCode, out);
  }

  // ---- Indexable temporaries indexed only by constants ----

  struct TempArray {
    uint32_t size = 0;
    uint32_t base = 0;
    bool     declared = false;
    bool     dynamic = false;
    bool     promote = false;
  };

  // Marks the arrays (x#) an operand indexes by registers; the operand's
  // token count, 0 when it cannot tell.
  inline uint32_t scanTempArrays(const uint32_t* t, uint32_t available, std::vector<TempArray>& arrays) {
    const uint32_t length = operandLength(t, available);
    if (!length)
      return 0;
    const uint32_t operand = t[0];
    const uint32_t type = (operand >> 12) & 0xff;
    if (type == 4 || type == 5)
      return length;
    uint32_t at = 1;
    bool extended = (operand >> 31) != 0;
    while (extended)
      extended = (t[at++] >> 31) != 0;
    const uint32_t dimensions = (operand >> 20) & 3;
    uint32_t reg = 0;
    for (uint32_t i = 0; i < dimensions; i++) {
      const uint32_t representation = (operand >> (22 + 3 * i)) & 7;
      if (type == 3 && i == 0) {
        // The array register is always given by a constant.
        if (representation != 0)
          return 0;
        reg = t[at];
      }
      if (type == 3 && i == 1 && representation != 0) {
        if (reg >= 4096)
          return 0;
        if (reg >= arrays.size())
          arrays.resize(reg + 1);
        arrays[reg].dynamic = true;
      }
      if (representation == 0 || representation == 3)
        at += 1;
      else if (representation == 1 || representation == 4)
        at += 2;
      if (representation >= 2 && representation <= 4) {
        const uint32_t relative = scanTempArrays(t + at, length - at, arrays);
        if (!relative)
          return 0;
        at += relative;
      }
    }
    return length;
  }

  // Copies an operand, the promoted arrays' elements as ordinary temporaries.
  inline uint32_t rewriteTempArrays(const uint32_t* t, uint32_t available, const std::vector<TempArray>& arrays,
                                    std::vector<uint32_t>& out) {
    const uint32_t length = operandLength(t, available);
    if (!length)
      return 0;
    const uint32_t operand = t[0];
    const uint32_t type = (operand >> 12) & 0xff;
    uint32_t at = 1;
    bool extended = (operand >> 31) != 0;
    while (extended)
      extended = (t[at++] >> 31) != 0;
    if (type == 3 && ((operand >> 20) & 3) == 2 && ((operand >> 22) & 0x3f) == 0) {
      const uint32_t reg = t[at], element = t[at + 1];
      if (reg < arrays.size() && arrays[reg].promote) {
        // r# with a one-dimensional constant index.
        out.push_back((operand & ~((0xffu << 12) | (3u << 20) | (0x1ffu << 22))) | (1u << 20));
        out.insert(out.end(), t + 1, t + at);
        out.push_back(arrays[reg].base + element);
        return length;
      }
    }
    if (type == 4 || type == 5) {
      out.insert(out.end(), t, t + length);
      return length;
    }
    out.insert(out.end(), t, t + at);
    const uint32_t dimensions = (operand >> 20) & 3;
    for (uint32_t i = 0; i < dimensions; i++) {
      const uint32_t representation = (operand >> (22 + 3 * i)) & 7;
      if (representation == 0 || representation == 3) {
        out.push_back(t[at++]);
      } else if (representation == 1 || representation == 4) {
        out.insert(out.end(), t + at, t + at + 2);
        at += 2;
      }
      if (representation >= 2 && representation <= 4) {
        const uint32_t relative = rewriteTempArrays(t + at, length - at, arrays, out);
        if (!relative)
          return 0;
        at += relative;
      }
    }
    return length;
  }

  // Indexable temporaries (x#[n]) that only constants index become ordinary
  // temporaries. fxc keeps arrays it indexes by constants in them (unrolled
  // loops over arrays); NVIDIA's Direct3D 11 compiler gives them registers,
  // through Direct3D 12 (DXIL) they stay in local memory: a full-screen pass
  // of such a shader took 1.6x as long.
  inline bool promoteIndexableTempsCode(const uint8_t* data, uint32_t size, std::vector<uint8_t>& out) {
    constexpr uint32_t kMaxPromotedElements = 64;
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t programType = tokens[0] >> 16, major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    // Hull shaders declare temporaries per phase; shader model 5.1 encodes
    // registers otherwise.
    if (tokens[1] != tokens.size() || major < 4 || major > 5 || (major == 5 && minor > 0) || programType == 3)
      return false;
    std::vector<TempArray> arrays;
    uint32_t tempCount = 0, tempDeclarations = 0;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (opcode == 0x78)   // fcall: interfaces
        return false;
      if (opcode == 0x68 && length >= 2) {
        tempCount = tokens[at + 1];
        tempDeclarations++;
      } else if (opcode == 0x69 && length >= 4) {
        const uint32_t reg = tokens[at + 1];
        if (reg >= 4096)
          return false;
        if (reg >= arrays.size())
          arrays.resize(reg + 1);
        arrays[reg].size = tokens[at + 2];
        arrays[reg].declared = true;
      } else if (!isDeclaration(opcode)) {
        uint32_t operandAt = uint32_t(at) + 1;
        bool extended = (tokens[at] >> 31) != 0;
        while (extended && operandAt < at + length)
          extended = (tokens[operandAt++] >> 31) != 0;
        const uint32_t end = uint32_t(at + length);
        while (operandAt < end) {
          const uint32_t operandSize = scanTempArrays(&tokens[operandAt], end - operandAt, arrays);
          if (!operandSize)
            return false;
          operandAt += operandSize;
        }
      }
      at += length;
    }
    if (tempDeclarations > 1)
      return false;
    uint32_t newCount = tempCount;
    bool any = false;
    for (auto& array : arrays) {
      if (!array.declared || array.dynamic || !array.size || array.size > kMaxPromotedElements)
        continue;
      array.promote = true;
      array.base = newCount;
      newCount += array.size;
      any = true;
    }
    if (!any || newCount > 4096)
      return false;

    std::vector<uint32_t> rewritten;
    rewritten.reserve(tokens.size() + 4);
    rewritten.push_back(tokens[0]);
    rewritten.push_back(0);
    bool tempsDeclared = false;
    at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (opcode == 0x68) {
        rewritten.push_back(tokens[at]);
        rewritten.push_back(newCount);
        tempsDeclared = true;
      } else if (opcode == 0x69 && length >= 4 && tokens[at + 1] < arrays.size() && arrays[tokens[at + 1]].promote) {
        // Its elements are temporaries now.
      } else if (isDeclaration(opcode)) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
      } else {
        if (!tempsDeclared) {
          rewritten.push_back(0x68u | (2u << 24));
          rewritten.push_back(newCount);
          tempsDeclared = true;
        }
        const size_t start = rewritten.size();
        uint32_t operandAt = uint32_t(at) + 1;
        bool extended = (tokens[at] >> 31) != 0;
        while (extended && operandAt < at + length)
          extended = (tokens[operandAt++] >> 31) != 0;
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + operandAt);
        const uint32_t end = uint32_t(at + length);
        while (operandAt < end) {
          const uint32_t operandSize = rewriteTempArrays(&tokens[operandAt], end - operandAt, arrays, rewritten);
          if (!operandSize)
            return false;
          operandAt += operandSize;
        }
        const uint32_t newLength = uint32_t(rewritten.size() - start);
        if (newLength > 0x7f)
          return false;
        rewritten[start] = (rewritten[start] & ~(0x7fu << 24)) | (newLength << 24);
      }
      at += length;
    }
    rewritten[1] = uint32_t(rewritten.size());
    out.resize(rewritten.size() * 4);
    std::memcpy(out.data(), rewritten.data(), out.size());
    return true;
  }

  inline bool promoteIndexableTemps(const void* code, size_t size, std::vector<uint8_t>& out) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && promoteIndexableTempsCode(codeData, codeSize, newCode)
        && replaceChunk(code, size, codeType, newCode, out);
  }

  // ---- Immediate constant buffers as constant buffers ----

  // Copies an operand with immediate constant buffer reads (icb[...]) as
  // reads of constant buffer slot `slot`.
  inline uint32_t rewriteIcbOperand(const uint32_t* t, uint32_t available, uint32_t slot, std::vector<uint32_t>& out) {
    const uint32_t length = operandLength(t, available);
    if (!length)
      return 0;
    const uint32_t operand = t[0];
    const uint32_t type = (operand >> 12) & 0xff;
    if (type == 4 || type == 5) {
      out.insert(out.end(), t, t + length);
      return length;
    }
    uint32_t at = 1;
    bool extended = (operand >> 31) != 0;
    while (extended)
      extended = (t[at++] >> 31) != 0;
    const uint32_t dimensions = (operand >> 20) & 3;
    if (type == 9) {
      if (dimensions != 1)
        return 0;
      // cb<slot>[index]: two dimensions, the slot a constant, the index as
      // it was.
      const uint32_t representation = (operand >> 22) & 7;
      out.push_back((operand & ~((0xffu << 12) | (3u << 20) | (0x1ffu << 22))) | (8u << 12) | (2u << 20)
                    | (representation << 25));
      out.insert(out.end(), t + 1, t + at);
      out.push_back(slot);
    } else {
      out.insert(out.end(), t, t + at);
    }
    for (uint32_t i = 0; i < dimensions; i++) {
      const uint32_t representation = (operand >> (22 + 3 * i)) & 7;
      if (representation == 0 || representation == 3) {
        out.push_back(t[at++]);
      } else if (representation == 1 || representation == 4) {
        out.insert(out.end(), t + at, t + at + 2);
        at += 2;
      }
      if (representation >= 2 && representation <= 4) {
        const uint32_t relative = rewriteIcbOperand(t + at, length - at, slot, out);
        if (!relative)
          return 0;
        at += relative;
      }
    }
    return length;
  }

  // The immediate constant buffer of a shader becomes constant buffer slot
  // `slot` (the first after the declared ones): `data` gets its contents,
  // which the caller binds there. Read through DXIL, an immediate constant
  // buffer the shader indexes by registers took 1.5x as long as the same
  // values in a constant buffer.
  inline bool icbToConstantBufferCode(const uint8_t* code, uint32_t size, std::vector<uint8_t>& out, uint32_t& slot,
                                      std::vector<uint32_t>& data) {
    constexpr uint32_t kConstantBufferSlots = 14;
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), code, size);
    const uint32_t major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || major < 4 || major > 5 || (major == 5 && minor > 0))
      return false;
    size_t icbAt = 0;
    uint32_t icbLength = 0, usedSlots = 0;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (opcode == 0x78)   // fcall: interfaces
        return false;
      if (opcode == 0x35 && (tokens[at] >> 11) == 3) {
        if (icbAt)
          return false;
        icbAt = at;
        icbLength = length;
      } else if (opcode == 0x59 && length >= 3) {
        // dcl_constantbuffer cb<slot>[size]
        const uint32_t declared = tokens[at + 2];
        if (declared < 32)
          usedSlots |= 1u << declared;
      }
      at += length;
    }
    if (!icbAt || icbLength < 2 || ((icbLength - 2) & 3))
      return false;
    slot = 0;
    while (slot < kConstantBufferSlots && (usedSlots >> slot))
      slot++;
    if (slot >= kConstantBufferSlots)
      return false;
    data.assign(tokens.begin() + icbAt + 2, tokens.begin() + icbAt + icbLength);
    const uint32_t vectors = uint32_t(data.size() / 4);

    std::vector<uint32_t> rewritten;
    rewritten.reserve(tokens.size());
    rewritten.push_back(tokens[0]);
    rewritten.push_back(0);
    at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (at == icbAt) {
        // dcl_constantbuffer cb<slot>[vectors], dynamicIndexed
        rewritten.insert(rewritten.end(), { 0x59u | (1u << 11) | (4u << 24), 0x208e46u, slot, vectors });
      } else if (isDeclaration(opcode)) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
      } else {
        const size_t start = rewritten.size();
        uint32_t operandAt = uint32_t(at) + 1;
        bool extended = (tokens[at] >> 31) != 0;
        while (extended && operandAt < at + length)
          extended = (tokens[operandAt++] >> 31) != 0;
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + operandAt);
        const uint32_t end = uint32_t(at + length);
        while (operandAt < end) {
          const uint32_t operandSize = rewriteIcbOperand(&tokens[operandAt], end - operandAt, slot, rewritten);
          if (!operandSize)
            return false;
          operandAt += operandSize;
        }
        const uint32_t newLength = uint32_t(rewritten.size() - start);
        if (newLength > 0x7f)
          return false;
        rewritten[start] = (rewritten[start] & ~(0x7fu << 24)) | (newLength << 24);
      }
      at += length;
    }
    rewritten[1] = uint32_t(rewritten.size());
    out.resize(rewritten.size() * 4);
    std::memcpy(out.data(), rewritten.data(), out.size());
    return true;
  }

  inline bool icbToConstantBuffer(const void* code, size_t size, std::vector<uint8_t>& out, uint32_t& slot,
                                  std::vector<uint32_t>& data) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    std::vector<uint8_t> newCode;
    return findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize)
        && icbToConstantBufferCode(codeData, codeSize, newCode, slot, data)
        && replaceChunk(code, size, codeType, newCode, out);
  }


  // ---- Motion vectors: a vertex shader run with last frame's constants ----

  // The result of buildMotionVertexShader: the vertex shader with its body
  // run twice, first with the constant buffers of slot remap[s] in place of
  // slot s, the shader resources of slot t + srvOffset in place of t and the
  // vertex inputs of register v + inputOffset in place of v (DXUP binds last
  // frame's there; the inputs are "DXUP_PREVIN" elements, semantic index
  // the input's place in the signature) and its outputs kept in
  // temporaries, then as it was; the first run's position goes to output
  // register previousRegister. positionRegister is the shader's SV_Position.
  struct MotionVertexShader {
    std::vector<uint8_t> code;
    uint32_t positionRegister = 0;
    uint32_t previousRegister = 0;
    uint32_t usedSlots = 0;            // constant buffer slots the shader declares
    uint8_t  remap[14] = {};           // slot -> the slot its last frame's contents are bound to
    uint32_t srvSlots = 0;             // shader resource slots (below 16) the shader declares
    uint32_t srvOffset = 0;            // last frame's resources: slot + srvOffset
    uint32_t inputMask = 0;            // vertex input registers read from last frame's vertices
    uint32_t inputOffset = 0;          // their registers: v + inputOffset
    bool     usesResources = false;    // samplers or UAVs declared (not drawn again)
  };

  // Copies an operand for the first run: temporaries moved up by `temps`,
  // indexable temporaries by `arrays`, outputs into temporaries from
  // `outputBase` on, constant buffers into their remapped slots.
  inline uint32_t rewriteMotionOperand(const uint32_t* t, uint32_t available, uint32_t temps, uint32_t arrays,
                                       uint32_t outputBase, const uint8_t* remap, uint32_t srvOffset,
                                       uint32_t inputMask, uint32_t inputOffset, std::vector<uint32_t>& out) {
    const uint32_t length = operandLength(t, available);
    if (!length)
      return 0;
    const uint32_t operand = t[0];
    const uint32_t type = (operand >> 12) & 0xff;
    if (type == 4 || type == 5) {
      out.insert(out.end(), t, t + length);
      return length;
    }
    uint32_t at = 1;
    bool extended = (operand >> 31) != 0;
    while (extended)
      extended = (t[at++] >> 31) != 0;
    const uint32_t dimensions = (operand >> 20) & 3;
    uint32_t newOperand = operand;
    if (type == 2) {
      // o# with a constant index: r(outputBase + #).
      if (dimensions != 1 || ((operand >> 22) & 7) != 0)
        return 0;
      newOperand = operand & ~(0xffu << 12);
    }
    out.push_back(newOperand);
    out.insert(out.end(), t + 1, t + at);
    for (uint32_t i = 0; i < dimensions; i++) {
      const uint32_t representation = (operand >> (22 + 3 * i)) & 7;
      if (representation == 0 || representation == 3) {
        uint32_t value = t[at++];
        if (i == 0) {
          if (type == 0)
            value += temps;
          else if (type == 2)
            value += outputBase;
          else if (type == 3)
            value += arrays;
          else if (type == 8) {
            if (value >= 14)
              return 0;
            value = remap[value];
          } else if (type == 7) {
            value += srvOffset;
          } else if (type == 1 && value < 32 && (inputMask & (1u << value))) {
            value += inputOffset;
          }
        }
        out.push_back(value);
      } else if (representation == 1 || representation == 4) {
        if (i == 0 && (type == 0 || type == 1 || type == 2 || type == 3 || type == 7 || type == 8))
          return 0;
        out.insert(out.end(), t + at, t + at + 2);
        at += 2;
      } else if (i == 0 && (type == 0 || type == 1 || type == 2 || type == 3 || type == 7 || type == 8)) {
        // A register picked by a register: not supported.
        return 0;
      }
      if (representation >= 2 && representation <= 4) {
        const uint32_t relative = rewriteMotionOperand(t + at, length - at, temps, arrays, outputBase, remap, srvOffset,
          inputMask, inputOffset, out);
        if (!relative)
          return 0;
        at += relative;
      }
    }
    return length;
  }

  inline bool buildMotionVertexShaderCode(const uint8_t* data, uint32_t size, uint32_t positionRegister,
                                          uint32_t outputRegisters, uint32_t inputMask, uint32_t inputOffset,
                                          MotionVertexShader& result, std::vector<uint8_t>& out) {
    if (size < 8 || (size & 3))
      return false;
    std::vector<uint32_t> tokens(size / 4);
    std::memcpy(tokens.data(), data, size);
    const uint32_t programType = tokens[0] >> 16, major = (tokens[0] >> 4) & 0xf, minor = tokens[0] & 0xf;
    if (tokens[1] != tokens.size() || programType != 1 || major < 4 || major > 5 || (major == 5 && minor > 0))
      return false;
    // First pass: declarations, the code's extent, what may not be repeated.
    uint32_t temps = 0, arrays = 0, usedSlots = 0, srvSlots = 0;
    size_t codeStart = 0, lastRet = 0;
    uint32_t returns = 0;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if (isDeclaration(opcode)) {
        if (codeStart)
          return false;   // declarations amid the code
        if (opcode == 0x68 && length >= 2)
          temps = tokens[at + 1];
        else if (opcode == 0x69 && length >= 4)
          arrays = (std::max)(arrays, tokens[at + 1] + 1);
        else if (opcode == 0x59 && length >= 3 && tokens[at + 2] < 14)
          usedSlots |= 1u << tokens[at + 2];
        else if (opcode == 0x59)
          return false;
        else if (opcode == 0x58 || opcode == 0xa1 || opcode == 0xa2) {
          if (length < 3 || tokens[at + 2] >= 16)
            return false;
          srvSlots |= 1u << tokens[at + 2];
        } else if (opcode == 0x5a || (opcode >= 0x9c && opcode <= 0x9e))
          result.usesResources = true;
      } else {
        if (!codeStart)
          codeStart = at;
        // call, callc, label, fcall, interfaces: not repeated.
        if (opcode == 0x04 || opcode == 0x05 || opcode == 0x2c || opcode == 0x78)
          return false;
        if (opcode == 0x3e) {        // ret
          returns++;
          lastRet = at;
        } else if (opcode == 0x3f) { // retc
          return false;
        }
      }
      at += length;
    }
    if (!codeStart)
      return false;
    // Only a ret at the very end (the code runs on after the first run).
    if (returns > 1 || (returns == 1 && lastRet + instructionLength(tokens, lastRet) != tokens.size()))
      return false;
    const size_t codeEnd = returns ? lastRet : tokens.size();
    // Last frame's constant buffers in free slots.
    uint8_t remap[14] = {};
    uint32_t taken = usedSlots;
    for (uint32_t slot = 0; slot < 14; slot++) {
      if (!(usedSlots & (1u << slot)))
        continue;
      uint32_t free = 0;
      while (free < 14 && (taken & (1u << free)))
        free++;
      if (free >= 14)
        return false;
      remap[slot] = uint8_t(free);
      taken |= 1u << free;
    }
    // Last frame's shader resources after the shader's.
    uint32_t srvOffset = 0;
    for (uint32_t slot = 0; slot < 16; slot++) {
      if (srvSlots & (1u << slot))
        srvOffset = slot + 1;
    }
    const uint32_t outputBase = temps * 2;
    const uint32_t newTemps = outputBase + outputRegisters;
    if (newTemps > 4096)
      return false;

    std::vector<uint32_t> rewritten;
    rewritten.reserve(tokens.size() * 2 + 32);
    rewritten.push_back(tokens[0]);
    rewritten.push_back(0);
    bool tempsDeclared = false;
    at = 2;
    while (at < codeStart) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (opcode == 0x68) {
        rewritten.insert(rewritten.end(), { tokens[at], newTemps });
        tempsDeclared = true;
      } else {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
        if (opcode == 0x69)
          rewritten.insert(rewritten.end(), { tokens[at], tokens[at + 1] + arrays, tokens[at + 2], tokens[at + 3] });
        else if (opcode == 0x59)
          rewritten.insert(rewritten.end(), { tokens[at], tokens[at + 1], uint32_t(remap[tokens[at + 2]]), tokens[at + 3] });
        else if (opcode == 0x58 || opcode == 0xa1 || opcode == 0xa2) {
          const size_t copy = rewritten.size();
          rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
          rewritten[copy + 2] += srvOffset;
        } else if (opcode == 0x5f && length == 3 && ((tokens[at + 1] >> 12) & 0xff) == 1 && tokens[at + 2] < 32
                && (inputMask & (1u << tokens[at + 2]))) {
          // dcl_input v#: the same for last frame's v# + inputOffset.
          rewritten.insert(rewritten.end(), { tokens[at], tokens[at + 1], tokens[at + 2] + inputOffset });
        }
      }
      at += length;
    }
    if (!tempsDeclared)
      rewritten.insert(rewritten.end(), { 0x68u | (2u << 24), newTemps });
    // dcl_output o<previous>.xyzw
    const uint32_t outputOperand = 2u | (0xfu << 4) | (2u << 12) | (1u << 20);
    rewritten.insert(rewritten.end(), { 0x65u | (3u << 24), outputOperand, result.previousRegister });
    // The first run, on last frame's constants, into temporaries.
    at = codeStart;
    while (at < codeEnd) {
      const uint32_t length = instructionLength(tokens, at);
      const uint32_t opcode = tokens[at] & 0x7ff;
      if (opcode == 0x35) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
        at += length;
        continue;
      }
      const size_t start = rewritten.size();
      uint32_t operandAt = uint32_t(at) + 1;
      bool extended = (tokens[at] >> 31) != 0;
      while (extended && operandAt < at + length)
        extended = (tokens[operandAt++] >> 31) != 0;
      rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + operandAt);
      const uint32_t end = uint32_t(at + length);
      while (operandAt < end) {
        const uint32_t operandSize = rewriteMotionOperand(&tokens[operandAt], end - operandAt, temps, arrays,
          outputBase, remap, srvOffset, inputMask, inputOffset, rewritten);
        if (!operandSize)
          return false;
        operandAt += operandSize;
      }
      if (rewritten.size() - start != length)
        return false;
      at += length;
    }
    // The shader as it was.
    rewritten.insert(rewritten.end(), tokens.begin() + codeStart, tokens.begin() + codeEnd);
    // mov o<previous>.xyzw, r<outputBase + position>.xyzw
    rewritten.insert(rewritten.end(), { 0x36u | (5u << 24), outputOperand, result.previousRegister,
                                        2u | (1u << 2) | (0xe4u << 4) | (1u << 20), outputBase + positionRegister });
    rewritten.push_back(0x3eu | (1u << 24));
    rewritten[1] = uint32_t(rewritten.size());
    out.resize(rewritten.size() * 4);
    std::memcpy(out.data(), rewritten.data(), out.size());
    result.usedSlots = usedSlots;
    std::memcpy(result.remap, remap, sizeof(remap));
    result.srvSlots = srvSlots;
    result.srvOffset = srvOffset;
    result.inputMask = inputMask;
    result.inputOffset = inputOffset;
    return true;
  }

  // The constant buffer slots a shader declares (a bit per slot below 32);
  // 0 when the code cannot be read.
  inline uint32_t constantBufferSlotMask(const void* code, size_t size) {
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    if (!findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize) || codeSize < 8 || (codeSize & 3))
      return 0;
    std::vector<uint32_t> tokens(codeSize / 4);
    std::memcpy(tokens.data(), codeData, codeSize);
    if (tokens[1] != tokens.size())
      return 0;
    uint32_t mask = 0;
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t opcode = tokens[at] & 0x7ff;
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return 0;
      if (opcode == 0x59 && length >= 3 && tokens[at + 2] < 32)
        mask |= 1u << tokens[at + 2];
      else if (!isDeclaration(opcode))
        break;
      at += length;
    }
    return mask;
  }

  // The vertex shader's motion copy (see MotionVertexShader); false for
  // shaders it cannot make: no SV_Position, more than 7 constant buffers,
  // shader resources in slots from 16, shader model 5.1, early returns,
  // subroutines, outputs or resources picked by registers.
  inline bool buildMotionVertexShader(const void* code, size_t size, MotionVertexShader& result) {
    Signature signature;
    if (!readSignature(code, size, true, signature))
      return false;
    bool havePosition = false;
    uint32_t highest = 0;
    for (const auto& element : signature.elements) {
      if (element.systemValue == 1 && !havePosition) {
        result.positionRegister = element.reg;
        havePosition = true;
      }
      highest = (std::max)(highest, element.reg);
    }
    // Shader model 4 has 16 output registers, 5 has 32.
    const int type = programType(code, size);
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    if (!havePosition || type != 1 || !findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize) || codeSize < 4)
      return false;
    const uint32_t limit = ((readU32(codeData) >> 4) & 0xf) >= 5 ? 32u : 16u;
    if (signature.elements.empty() || highest + 1 >= limit)
      return false;
    result.previousRegister = highest + 1;
    // Last frame's vertex inputs: every input but system values, after the
    // highest input register.
    Signature inputs;
    if (!readSignature(code, size, false, inputs))
      return false;
    uint32_t inputMask = 0, inputHighest = 0;
    for (const auto& element : inputs.elements) {
      inputHighest = (std::max)(inputHighest, element.reg);
      if (element.systemValue == 0 && element.reg < 32)
        inputMask |= 1u << element.reg;
    }
    const uint32_t inputOffset = inputs.elements.empty() ? 0 : inputHighest + 1;
    for (uint32_t reg = 0; reg < 32; reg++) {
      if ((inputMask & (1u << reg)) && reg + inputOffset >= 32)
        return false;
    }
    const size_t inputCount = inputs.elements.size();
    for (size_t k = 0; k < inputCount; k++) {
      if (inputs.elements[k].systemValue != 0)
        continue;
      SignatureElement copy = inputs.elements[k];
      copy.name = "DXUP_PREVIN";
      copy.semanticIndex = uint32_t(k);
      copy.reg += inputOffset;
      inputs.elements.push_back(copy);
    }
    SignatureElement previous;
    previous.name = "DXUP_PREVPOS";
    previous.componentType = 3;
    previous.reg = result.previousRegister;
    previous.mask = 0xf;
    previous.rwMask = 0;
    signature.elements.push_back(previous);
    std::vector<uint8_t> newCode, withSignature, withInputs;
    return buildMotionVertexShaderCode(codeData, codeSize, result.positionRegister, highest + 1, inputMask, inputOffset,
             result, newCode)
        && replaceChunk(code, size, signature.chunk, writeSignature(signature), withSignature)
        && (!inputMask || replaceChunk(withSignature.data(), withSignature.size(), inputs.chunk, writeSignature(inputs), withInputs))
        && replaceChunk(inputMask ? withInputs.data() : withSignature.data(), inputMask ? withInputs.size() : withSignature.size(),
             codeType, newCode, result.code);
  }

  // A pixel shader whose inputs read other registers: input register i of
  // the code (and its signature) becomes map[i]. For DXUP's own pixel
  // shaders, linked by register to a game's vertex shader.
  inline uint32_t remapInputOperand(const uint32_t* t, uint32_t available, const uint32_t* map, std::vector<uint32_t>& out) {
    const uint32_t length = operandLength(t, available);
    if (!length)
      return 0;
    const uint32_t operand = t[0];
    const uint32_t type = (operand >> 12) & 0xff;
    if (type == 4 || type == 5) {
      out.insert(out.end(), t, t + length);
      return length;
    }
    uint32_t at = 1;
    bool extended = (operand >> 31) != 0;
    while (extended)
      extended = (t[at++] >> 31) != 0;
    out.insert(out.end(), t, t + at);
    const uint32_t dimensions = (operand >> 20) & 3;
    for (uint32_t i = 0; i < dimensions; i++) {
      const uint32_t representation = (operand >> (22 + 3 * i)) & 7;
      if (representation == 0 || representation == 3) {
        const uint32_t value = t[at++];
        out.push_back(type == 1 && i == 0 && value < 32 ? map[value] : value);
      } else if (representation == 1 || representation == 4) {
        out.insert(out.end(), t + at, t + at + 2);
        at += 2;
      }
      if (representation >= 2 && representation <= 4) {
        const uint32_t relative = remapInputOperand(t + at, length - at, map, out);
        if (!relative)
          return 0;
        at += relative;
      }
    }
    return length;
  }

  inline bool remapPixelInputs(const void* code, size_t size, const uint32_t map[32], std::vector<uint8_t>& out) {
    Signature signature;
    if (!readSignature(code, size, false, signature))
      return false;
    for (auto& element : signature.elements) {
      if (element.reg < 32)
        element.reg = map[element.reg];
    }
    const uint32_t codeTypes[] = { fourcc('S', 'H', 'E', 'X'), fourcc('S', 'H', 'D', 'R') };
    uint32_t codeType = 0, codeSize = 0;
    const uint8_t* codeData = nullptr;
    if (!findChunk(code, size, codeTypes, 2, codeType, codeData, codeSize) || codeSize < 8 || (codeSize & 3))
      return false;
    std::vector<uint32_t> tokens(codeSize / 4);
    std::memcpy(tokens.data(), codeData, codeSize);
    std::vector<uint32_t> rewritten = { tokens[0], 0 };
    size_t at = 2;
    while (at < tokens.size()) {
      const uint32_t length = instructionLength(tokens, at);
      if (!length)
        return false;
      if ((tokens[at] & 0x7ff) == 0x35) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
        at += length;
        continue;
      }
      const uint32_t opcode = tokens[at] & 0x7ff;
      // Declarations other than of pixel shader inputs as they are; the
      // input declarations' first operand remapped (a system value may follow).
      const bool inputDeclaration = opcode == 0x62 || opcode == 0x63 || opcode == 0x64;
      if (isDeclaration(opcode) && !inputDeclaration) {
        rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + at + length);
        at += length;
        continue;
      }
      uint32_t operandAt = uint32_t(at) + 1;
      bool extended = (tokens[at] >> 31) != 0;
      while (extended && operandAt < at + length)
        extended = (tokens[operandAt++] >> 31) != 0;
      rewritten.insert(rewritten.end(), tokens.begin() + at, tokens.begin() + operandAt);
      const uint32_t end = uint32_t(at + length);
      while (operandAt < end) {
        const uint32_t operandSize = remapInputOperand(&tokens[operandAt], end - operandAt, map, rewritten);
        if (!operandSize)
          return false;
        operandAt += operandSize;
        if (inputDeclaration) {
          rewritten.insert(rewritten.end(), tokens.begin() + operandAt, tokens.begin() + end);
          operandAt = end;
        }
      }
      at += length;
    }
    rewritten[1] = uint32_t(rewritten.size());
    std::vector<uint8_t> newCode(rewritten.size() * 4), withSignature;
    std::memcpy(newCode.data(), rewritten.data(), newCode.size());
    return replaceChunk(code, size, signature.chunk, writeSignature(signature), withSignature)
        && replaceChunk(withSignature.data(), withSignature.size(), codeType, newCode, out);
  }

}
